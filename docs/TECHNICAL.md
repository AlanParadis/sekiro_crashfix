# Technical notes

This document explains the crash, how its cause was found, and how `sekiro_crashfix` works. All addresses are for `sekiro.exe` 1.6.0.0 (Steam), which loads at `0x140000000`. Offsets are written as `sekiro+RVA` or `+RVA`.

The game's code is encrypted on disk by an anti-tamper layer and decrypted in memory shortly after start-up. The code analysed here comes from full memory dumps of the running game (WER crash dumps and a Task Manager dump), which contain the whole decrypted `.text` section. Class names come from the game's RTTI. Runtime results come from the DLL's own logs on the test PC.

## Summary

1. The game saves on a background thread. A save job (`SLSaveSession`) holds the data being saved (`SLSaveContent`, 0x258 bytes), whose last field counts the jobs using it.
2. When another program has the save file open, the game's exclusive open fails (Windows error 32) and the job raises a save error (`SLSaveErrorOperation`, status `0x10`).
3. The main thread's poller acknowledges that error and, in the same step, frees the content, although the job is still alive (§4).
4. A frame later the job ends and its destructor decrements the counter of the freed object. In the heap, those bytes are the "previous block" pointer of the next block, which becomes misaligned, and a later free corrupts the heap (§1, §2).
5. The DLL makes the poller wait for the job to end before cleaning up, as it already does for saves that succeed, and keeps two safety nets in place (§6).

## 1. The game's allocator

The crashes all happen inside one of the game's own heap allocators.

| Function | Address | Role |
|---|---|---|
| alloc | `+1A3FAD0` (aligned variants `+1A3FF20`, `+1A40910`) | allocate a block |
| free | `+1A40DA0` | free a block, merging it with free neighbours |
| locked wrappers | `+1159E80` (alloc), `+1158840` (free), `+115A010` (realloc) | take the heap lock and call the above |
| tree erase / insert | `+1AA5610` / `+1AA54D0` | red-black tree of large free blocks |

The heap object that gets corrupted is at `+3B182D8`. Its fields used here:

- `+0x18`: the small-bin array. Free blocks up to 0x1F8 bytes go into doubly linked lists.
- `+0x20`: the root of a red-black tree holding the larger free blocks.
- `+0x28` / `+0x30`: the lowest and highest valid user pointers.
- `+0x38`: the lock object. Its `CRITICAL_SECTION` is at `+0x40`.

Each block `B` starts with a 16-byte header, a boundary-tag layout:

```
[B+0x00]  previous block address      only meaningful while the PREVIOUS block is free
[B+0x08]  next block address | flags  bit0 = this block in use, bit1 = previous block in use
[B+0x10]  user data (or free-list / tree node while free)
```

The user data of a block extends up to `next+8`, so **the last 8 bytes of an object overlap the `[next+0]` field of the following block**. While the object is alive, those bytes belong to it. Once it is freed, the allocator writes "previous block = this block" there (`mov [rdi], rbx` at `+1A40EC1`), and that value is used when the following block is freed.

The allocator handles the flag bits with arithmetic rather than masks (`nh - 2`, `h - 2`) and uses `[B+0]` exactly as stored when merging with a free previous block. A single wrong bit or a slightly wrong pointer therefore turns into a misaligned block address, which then spreads.

The free function also checks that the block is marked in use and that the pointer is inside the heap (assertions at source lines `0x793` and `0x79A`). In the retail build the assertion routine (`+19DC8A0`) does nothing, and the function carries on freeing anyway.

## 2. What the crash dumps show

Every crash comes down to a block address that is **16-byte aligned minus one**:

- `+1AA564F`, `+1AA566D`, `+1AA573B` (tree erase): the node to remove, or a node reached from it, has an odd address, so every pointer read through it is shifted by one byte. That gives values like `0x007ff4a91052b000` and access violations at `0xffffffffffffffff`.
- In the free function: the "previous block" pointer `[B+0]` of the block being freed is `P - 1`, where `P` is a valid free block. In every dump the true block `P` is exactly 0x260 bytes long (0x258 bytes of user data).
- `ntdll!RtlpWaitOnCriticalSection`, called from `+19FBF90`: the game enters a critical section whose address is odd. In one dump the lock object was at `…EB48` but the game passed `…EB4F`, that is `(…EB48 - 1) + 8`: a pointer to that lock had been decremented by one, because the freed block had already been reused by another object.

A validation hook on the free function (§6.4) confirmed this at runtime: over 2 hours on the test PC, 22 frees found `[B+0] == P - 1`, always with `P` a free 0x260-byte block.

## 3. The victim object and its counter

The 0x258-byte object is a `SaveLoad2::SLSaveContent` (vtable `+2E4F2A0`): the data of one save. Its last field, at `+0x250`, is a 32-bit counter of the save jobs using it:

| Address | Code | Role |
|---|---|---|
| `+1CBD2F0` | `mov dword ptr [rsi+250h], 0` | constructor |
| `+1CBD7B0` | `inc dword ptr [rcx+250h] ; ret` | AddRef, only caller `+1CC2AAB` |
| `+1CBD7C0` | `dec dword ptr [rcx+250h] ; ret` | Release, only caller `+1CC2B03` |
| `+1CBD55C`, `+1CBD6FF` | `cmp dword ptr [rcx+250h], 0` | the class refuses some operations while the counter is above 0 |

The only code that adds to the counter is the constructor of a save job, `SaveLoad2::SLSaveSession` (0x490 bytes, vtable `+2E4FFD0`, base class `SLSession`), which keeps a raw pointer to the content at `+0xE0`. The only code that subtracts from it is that job's destructor `+1CC2AE0`, whose first action is `content->Release()`.

Decrementing the low 32 bits of the allocator's `[next+0] = P` gives exactly `P - 1`, the corruption of §2.

(Hardware watchpoints used during the investigation reported `+1CBD2F6` and `+1CBD7B6`: data breakpoints stop after the writing instruction, so those are the addresses that follow `+1CBD2F0` and `+1CBD7B0`.)

## 4. Root cause: the save-error path frees the content too early

### 4.1 How a save runs

| Step | Thread | Code |
|---|---|---|
| Start a save: allocate the `SLSaveSession`, AddRef the content | main | `+1CC1620` |
| Queue the job in the `SaveLoad2::SLSessionManager` under its lock (`+0x50`), then `SetEvent` | main | `+1CBEFD0` |
| Worker loop: wait for the event, then run the queued jobs one at a time | save thread | `+1CC19E0` |
| Per job: (1) peek at the front job under the lock; (2) call its `Run()` (vtable slot 2, `+1CC2CA0`) without the lock; (3) under the lock, destroy the job (which Releases the content), free it and pop it | save thread | `+1CBF480` |
| Poll the job every frame: look it up by ID under the queue lock and read its status | main | `+97CBA0` → `+1CBD170` |
| Owner cleanup: destroy and free the content (`[owner+0x18]`), then drop the job handle (`[owner+0x28]`) | main | `+97D950` |

### 4.2 The poller's decisions

The poller acts on the status through a jump table at `+97CE0C`:

| Status | Poller action |
|---|---|
| `0`–`2`, `0x15`, `0x16` (running) | poll again (`+97CD8F`, return 1) |
| `4`–`0xA`, `0xB` | answer the job, poll again |
| `0xC` | ask the job to cancel (`+1CC0390`, which only sets flags), then clean up |
| `0xD` | answer the job, then clean up |
| **`0xE`–`0x13`** | **answer the job with 0 (`+1CBD1D0` at `+97CCD6`), then jump to the cleanup (`jmp` at `+97CCDB`)** |
| `0x14` (job no longer in the queue) | read the job's result, then clean up |
| `3`, `0x19` and above | clean up |

The `0x14` branch is safe: the save thread destroys a job under the same lock the lookup takes, so when the job can no longer be found its destructor has already run.

### 4.3 Statuses `0xE`–`0x13` are error dialogs

Each status is the constant returned by slot 1 of an "operation" class of the save system:

| Status | Class | Status | Class |
|---|---|---|---|
| `4` | `SLLoadedNotifyOperation` | `0xB` | `SLNoStorageConfirmOperation` |
| `5` | `SLSavedNotifyOperation` | `0xC` | `SLInvalidStorageConfirmOperation` |
| `6` | `SLDeletedNotifyOperation` | `0xD` | `SLNoSpaceConfirmOperation` |
| `7` | `SLLoadConfirmOperation` | `0xF` | `SLLoadErrorOperation` |
| `8` | `SLSaveConfirmOperation` | **`0x10`** | **`SLSaveErrorOperation`** |
| `9` | `SLOverwriteConfirmOperation` | `0x11` | `SLDeleteErrorOperation` |
| `0xA` | `SLDeleteConfirmOperation` | `0x12` | `SLNoFileErrorOperation` |
| | | `0x13` | `SLBrokenFileErrorOperation` |

An `SLSaveSession` holds five operations (constructed in `+1CC2980`): `SLNoSpaceConfirmOperation` at `+0x1B8`, `SLSaveConfirmOperation` at `+0x200`, `SLOverwriteConfirmOperation` at `+0x240`, `SLSaveErrorOperation` at `+0x288` and `SLSavedNotifyOperation` at `+0x448`. The only one in the `0xE`–`0x13` range is `SLSaveErrorOperation`.

`Run()` raises it after a failed write step: it sets the job's result to 8, sets the status to `0x10` and waits for the answer in `+1CC9BD0`, checking its answer field (`+0x3C`, 3 = no answer yet) once per frame (`0x411A` µs). Answering (`+1CC0A30`) also sets the job's status back to `0x16`. Then, in `Run()`:

```
+1CC32F7  call +1CC7700        ; save-error step (waits in +1CC9BD0)
+1CC32FC  test eax, eax
+1CC32FE  jne  +1CC36CE        ; answer other than 2: end the job
+1CC3317  call +1CC0810        ; answer 2: read the step result
+1CC331C  cmp  eax, 6
+1CC331F  je   +1CC2FD0        ; step result 6: write again
```

The poller always answers 0, so the job gives up: the save fails with result 8 and is not retried. (The confirm dialogs wait in a different function, `+1CC9040`, where answer 0 means "go on".)

### 4.4 The bug

In the `0xE`–`0x13` branch the poller **acknowledges the error and frees the job's content in the same step**. The job wakes up within a frame, gives up, and is destroyed on the save thread; its destructor's `Release()` decrements the counter of the freed object, which corrupts the heap as described in §3. If the memory has already been given to a new object, a field of that object is decremented instead.

Nothing ties the content's lifetime to the job's except the counter, and the cleanup never checks it. The game's own safe path (`0x14`) shows the intended order: wait until the job is gone, then clean up.

The cleanup returns to a different address for each branch: `+97CC9F` (`0xC`), `+97CCC6` (`0xD`), `+97CDA9` (`0x14`), `+97CDE6` (`0xE`–`0x13`, `3`, `0x19+`). The DLL uses these to log which branch freed each content object.

## 5. Why the saves fail

The save-file trace of verbose mode (§6.5) shows each failure:

```
03:04:26.756 FILE ERROR: CreateFileW …\AppData\Roaming\Sekiro\<steamid>\S0000.sl2 arg=0x00000400 error=32
03:04:26.770 SAVE FAILED status=0x10 (SLSaveErrorOperation…) result=8 … step_result=6 mode=1 … counter=1
```

The write step opens `S0000.sl2` with disposition `OPEN_ALWAYS` (4) and share mode 0, which means exclusive access. Error 32 is `ERROR_SHARING_VIOLATION`: another process had the file open. On the test PC that process was the Synology Drive Client, which opens the save file to sync it right after each change. The game saves in quick groups of two or three jobs a few milliseconds apart, so a save often starts while the sync client is still reading the previous one.

| Synology Drive Client | Exclusive opens of `S0000.sl2` | Failed (error 32) |
|---|---|---|
| running (03:04–03:05) | 8 | 3 |
| stopped (03:06–03:08) | 23 | 0 |

After a successful write the game deletes `S0000.sl2.bak` and copies `S0000.sl2` over it.

So the crash needs a program that opens files in `%AppData%\Sekiro` right after they change: cloud sync, backup and possibly scanning tools. That explains why only some PCs crash. The investigation first suspected the number of CPU cores (the game crashed sooner with 16 logical CPUs than with 8); that is at most a timing side effect.

A failed save costs little: each save writes the whole state (the file is always 11.9 MB), and the next one comes a few seconds later.

## 6. The DLL

`sekiro_crashfix` is a `dinput8.dll` proxy: every DirectInput export is forwarded to the system `dinput8.dll`. When it loads, the DLL starts a thread that waits until the game's code is decrypted (about a second after start-up), then redirects these locations, each only if it contains exactly the expected bytes:

| Location | Original | Redirected to |
|---|---|---|
| `+97CCD0`, 16 bytes | the poller's `0xE`–`0x13` branch: `xor edx,edx / mov rcx,[rdi+28h] / call +1CBD1D0 / jmp +97CDDE` | `question_hook`, reached with `jmp [rip]` since `eax` still holds the status: logs the failed save, gives the game's answer, then polls again (§6.1) |
| `+97D950`, 12 bytes | entry of the owner cleanup: `mov [rsp+18h],rbx / push rbp / sub rsp,20h / xor ebp,ebp` | `cleanup_hook`: reads the job status for the log, replays those instructions and continues at `+97D95C` |
| `+1A40DA0`, 14 bytes | entry of free: `test rdx,rdx / je / mov [rsp+20h],rsi` | `free_hook`: runs the quarantine and validation (§6.2, §6.3), replays those instructions and continues at `+1A40DAE` |
| `+1A40DD6`, 27 bytes | "block not in use" assertion call | `err_stub_a`: log, restore registers, return without freeing |
| `+1A40DFD`, 27 bytes | "pointer outside heap" assertion call | `err_stub_b`: same |
| `+1CBD7C0`, 16 bytes, verbose only | `SLSaveContent::Release` plus padding | `release_hook`: performs the same decrement (atomically) and logs it |
| kernel32 import slots, verbose only | `CreateFileW`, `WriteFile`, `FlushFileBuffers`, `SetEndOfFile`, `CloseHandle`, `MoveFileExW`, `MoveFileW`, `CopyFileW`, `DeleteFileW` | wrappers that call the real function and log save-folder operations |

A watchdog checks every 5 seconds that the redirections are still in place and puts them back if they aren't. If the bytes at a location don't match, that redirection alone is skipped and logged.

### 6.1 The fix

`question_hook` changes the one wrong decision: after giving the job the game's answer (0), it jumps to the poller's "poll again" exit (`+97CD8F`) instead of the cleanup. On the next frames the poller sees `0x16` (running), then `0x14` once the save thread has destroyed the job, and frees the content through the safe branch. Everything else is unchanged: the save still fails with result 8, the job is not retried, and the poller's caller still receives 9 for that save (the `0x14` branch maps result 8 to 9), one or two frames later than before.

As a precaution, a job that raises more than 3 save errors is handled the game's way, so the poller can never wait on one job forever. This has not been observed: answer 0 ends the job after its first error (§4.3).

### 6.2 Quarantine (safety net)

When the main heap frees a block of exactly 0x260 bytes, `validate_free` keeps it instead and returns as if it had been freed. The object's destructor has already run, but the allocator writes nothing into the block and no new object can be placed there, so a late decrement only changes the dead object's own counter.

- **`SLSaveContent` objects**, recognised by their vtable, which is still in place after the destructor, are released once their counter at `+0x250` is back to 0, with a minimum hold of 2 s and a 1 s margin after the counter reaches 0. An object still in use after 10 minutes is logged once and kept (leaked).
- **Other 0x260-byte blocks** are released after 10 s.

The table has 1024 slots and is scanned at most every 50 ms, on main-heap frees. Long sessions with version 1.0 held at most 145 blocks at once (about 88 KB). If the table were ever full, the block would be freed normally, through the validation, and a warning logged.

With the fix active, content objects reach the quarantine with a counter of 0; the quarantine only matters if the fix could not be applied.

### 6.3 Validation (safety net)

Before any free reaches the game's code, `validate_free` checks:

- the pointer is aligned and inside the heap;
- the block is marked in use, otherwise it is a double free and the free is skipped;
- the next block is aligned, after the block, and knows that its previous block is in use, otherwise the free is skipped;
- if the next block is free, its own next block is aligned and points back to it, otherwise the free is skipped;
- if the previous block is free, `[B+0]` points to a free block whose next is `B`.

If that last pointer is wrong, the aligned addresses within ±32 bytes are tested. If exactly that property holds for one of them, the pointer is repaired; otherwise the free is skipped. Skipping a free leaks the block, which is always safe for the allocator. All memory reads stay within the heap bounds.

### 6.4 Log

The log (`sekiro_crashfix.log` next to `sekiro.exe`, capped at 16 MB) records:

- each failed save (`SAVE FAILED status=0x10 …`, with the job's step result `+0x9C`, its result code, its mode `+0xE8` and the content's counter, read through the game's own lookup `+1CBF1C0` / `+1CBF580` under the same locks as the poller), and the moment its job has ended and the content is cleaned up (`save job ended, cleaning up now (fixed order)`);
- each content object freed while its counter is above 0 (`CONTENT FREED WHILE IN USE`, with the branch that freed it), and when its counter later reaches 0 in quarantine (`LATE DECREMENT observed`); with the fix active, these should not appear;
- every repair or skip of the validation, with the return addresses found on the stack, and the first 3 damaged blocks as hex dumps;
- a status line every 10 minutes (every minute in verbose mode), ending with `failed_saves=`, `fixed=` and `gave_up=`;
- a crash report from a first-chance exception handler for access violations and heap corruption: registers, the memory around them (read only after `VirtualQuery` says it is readable), the call stack and the last 32 frees. The handler always lets the exception continue.

In these lines, `tid=` is the thread that performed the action, and `seen_by=` the thread that noticed it while scanning the quarantine. The `after=` value of a `LATE DECREMENT observed` line is the time until the scan noticed the counter at 0, not the time of the decrement itself.

### 6.5 Verbose mode

Enabled by an empty file `sekiro_crashfix_verbose.txt` next to `sekiro.exe`. It adds:

- the Release hook: each Release on a quarantined object is logged as `LATE RELEASE CAUGHT` with the exact delay, the thread and the callers (`+1CC2B08` in the `SLSaveSession` destructor, `+1CC2C04` in its deleting destructor, `+1CC1A32` in the worker loop); a Release on an object without the content vtable is logged with a hex dump;
- the save-file trace: every operation on a path containing `\AppData\Roaming\Sekiro\` is logged as `file: …`, and every failure as `FILE ERROR: … error=N` with the Windows error code (for example 5 = access denied, 32 = file in use by another process, 112 = disk full). Writes are tracked by handle for files opened for writing. The Windows last error is restored after logging, so the game sees exactly the same results;
- a log line for every content free, release and quarantine release.

### 6.6 Compatibility with SekiroFPSUnlockAndMoreNative and SekiroTSR (compat build)

**Symptom.** With [SekiroFPSUnlockAndMoreNative](https://github.com/rootBrz/SekiroFPSUnlockAndMoreNative) 1.9.4 (installed as `d3dcompiler_43.dll` in the game folder) and SekiroTSR 1.2.0 (a ReShade add-on, DLSS on), the menus and HUD are drawn but the 3D picture is black, whatever the settings of either mod.

**How it was found.**

1. Memory dumps with and without SekiroTSR were compared against the clean decrypted image. The FPS mod makes 39 patches in `sekiro.exe` (20 hooked functions, 6 code caves, 13 byte patches) and SekiroTSR 8 hooks (including the game's `Present` wrapper `+1B63170` and `GetDesc` wrapper `+1B62950`). No function is hooked by both.
2. The FPS mod's hooks outside the game: ReShade's `IDXGISwapChain::Present` (`dxgi.dll+17F910`, slot 8 of its swap-chain proxy) and `user32!ChangeDisplaySettingsExW`, `GetClientRect`, `MoveWindow`, `SetWindowPos`.
3. A diagnostic list (below) undid all 44 at runtime, 10 ms after the FPS mod wrote them. The frame rate dropped to 60, which shows they were undone, and the picture stayed black, so none of them is the cause.
4. Every log with both mods shows SekiroTSR initialising its renderer twice. The second time comes 30 ms after a second `D3D11CreateDeviceAndSwapChain` call, which the FPS mod makes (it contains the strings `d3d11.dll` and `D3D11CreateDeviceAndSwapChain` and resolves the function with `GetProcAddress`) to read DXGI function addresses. That throwaway device (`Width 0`, `R8G8B8A8`, 1 buffer) is destroyed 0.25 s later.

**Cause.** ReShade reports the throwaway device to its add-ons. SekiroTSR re-initialises its renderer and DLSS on it and keeps using it after it has been destroyed, so the scene it outputs is black, while the UI, drawn by the game, is unaffected.

**Fix.** At start-up, if a `d3dcompiler_43.dll` outside System32 is loaded, the DLL redirects that module's `GetProcAddress` import (`fps_compat_install`). A request for `D3D11CreateDeviceAndSwapChain` gets `fps_no_dummy_device`, which returns `E_FAIL` with null outputs; every other request is passed through. SekiroTSR then sees only the game's device. The FPS mod's game-code patches (frame rate and the rest) work as before; only its `Present` hook, which needs the throwaway device and sets the refresh rate in exclusive fullscreen, is not installed. Result on the test PC: locked 120 fps with DLSS (DLAA, preset M), no black screen.

**Diagnostic list.** An optional file `sekiro_crashfix_unpatch.txt` lists code ranges, one per line, as `[module.dll!]RVA length`. Their original bytes are saved once the game's code is decrypted, before the other mods patch, and a thread restores them whenever they change (every 10 ms for 3 minutes, then every second). It was used for step 3 and is not needed for normal play.

## 7. Results on the test PC

| Build | Session | Result |
|---|---|---|
| validation only | 2 h | 22 corruptions repaired, no crash |
| 1.0 (quarantine with a fixed 10 s, validation) | several sessions of more than 2 h | no corruption left to repair, no crash |
| 1.1 without the fix, normal mode | about 6 min | 10 content objects freed while in use, all from `+97CDE6` |
| 1.1 without the fix, verbose mode | about 4 min | 32 content frees, 10 while in use, all from `+97CDE6` with the status already back to `0x16` (only the `0xE`–`0x13` branch does that); each followed by `LATE RELEASE CAUGHT` on the save thread 0 to 16 ms later; the other 22 from the safe `0x14` branch |
| 1.1 with the fix, verbose mode | about 5 min | 3 failed saves (error 32 while Synology Drive was running, none after it was stopped); all 3 cleaned up after their job ended (`waited=16ms`), result 8 as before; `in_use_at_free=0`, no stuck save, no crash |

The sessions with the fix are short so far; longer sessions and reports from other machines will confirm it.

## 8. Limitations

- Only Sekiro 1.6.0.0 on Steam is supported. On any other executable the redirections are never applied.
- The fix changes the order of the game's cleanup after a failed save, not the save itself: the failed save is still lost, as in the original game, and the next save writes the full state again.
- Other 0x260-byte objects are still kept 10 s by the quarantine; nothing indicates they are affected.
- Crashes with other causes are not addressed.

## 9. Building and testing

See the README. The DLL is built with LLVM only (no Windows SDK, no C runtime). Builds are reproducible (`/Brepro`): the same source and the same LLVM version give a byte-identical DLL; version 1.1.0 was built with clang 22.1.2.

`tests/test_heap.c` runs the same source against a simulated heap using the layout of §1. It covers the repair of `P - 1`, the skips (garbage pointer, double free, inconsistent flags), the 10 s delay for other blocks, the counter-based release of content objects (counter 0, late decrement, stuck object), the Release and cleanup hooks, the failed-save handler with and without the fix (including the fallback after 3 errors) and the path matching of the file trace. It runs on Linux, WSL and macOS (`tests/run_tests.sh`) and on Windows with LLVM (`tests\run_tests.bat`).
