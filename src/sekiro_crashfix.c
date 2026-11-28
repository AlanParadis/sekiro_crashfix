/*
 * sekiro_crashfix - fixes the random "every few minutes" crash of
 * Sekiro: Shadows Die Twice 1.6.0.0 (Steam) on some PCs.
 *
 * Built as dinput8.dll and dropped next to sekiro.exe. The game loads it
 * like the real DirectInput DLL; every DirectInput call is forwarded to the
 * system's dinput8.dll. See docs/TECHNICAL.md for the full analysis.
 *
 * The bug in one paragraph
 * ------------------------
 * The game saves on a background thread. A save job (SaveLoad2::SLSaveSession)
 * holds a pointer to the data being saved (SaveLoad2::SLSaveContent, 0x258
 * bytes), whose last field counts the jobs using it. When a write fails
 * (typically because another program, such as a cloud-sync client, has the
 * save file open), the job raises SLSaveErrorOperation (status 0x10). The
 * main thread's poller acknowledges it and, in the same step, destroys and
 * frees the content, although the job is still alive. When the job ends a
 * frame later, its destructor decrements the counter of the freed object.
 * In the game's heap those bytes have become the "previous block" pointer
 * of the next block, which ends up one byte too low; the next free of that
 * block corrupts the heap and the game crashes later at a random place
 * (sekiro.exe+1AA564F / +1AA566D / +1AA573B, or inside ntdll's
 * critical-section code).
 *
 * What this DLL does
 * ------------------
 *  1. The fix: after acknowledging a save error, the poller waits for the
 *     job to end before cleaning up, the way it already does for jobs that
 *     end normally (one jump at +97CCDB redirected to "poll again").
 *  2. Quarantine (safety net): freed SLSaveContent objects are kept,
 *     destroyed but untouched, until their job counter is back to 0, so a
 *     late decrement can never reach the allocator. Other blocks of the
 *     same size are kept 10 s.
 *  3. Validation (safety net): every free in the game's allocator is
 *     checked first. A neighbour pointer that is off by a few bytes but
 *     whose aligned neighbour is a consistent free block is repaired;
 *     anything else that would corrupt the heap makes that one free be
 *     skipped (the block leaks).
 *  4. The game's own "block already free" / "pointer outside heap"
 *     checks, which log nothing and carry on in the retail build, now
 *     leave the free function cleanly instead.
 *  5. Diagnostics: each failed save and each early free is logged. With
 *     the file sekiro_crashfix_verbose.txt next to sekiro.exe, the game's
 *     Release function and its save-file operations are traced as well.
 *  6. Compatibility (this "compat" build): makes SekiroFPSUnlockAndMoreNative
 *     work together with SekiroTSR (DLSS) by refusing the throwaway D3D11
 *     device the FPS mod creates, on which SekiroTSR would otherwise
 *     re-initialise DLSS (black 3D picture). A diagnostic list file,
 *     sekiro_crashfix_unpatch.txt, can also undo other mods' patches.
 *
 * No byte of sekiro.exe on disk is modified. In memory, a few code
 * locations are redirected, each only after checking that it contains
 * exactly the expected bytes; on any other version of the game the DLL
 * does nothing but forward DirectInput calls.
 *
 * Built without the C runtime (see build/). License: MIT.
 */

#define SCF_VERSION "1.1.0-compat"

/* Top of the current thread's stack (TEB->StackBase). Overridable so the
 * heap logic can be unit-tested on another OS (see tests/). */
#ifndef STACK_BASE
static unsigned long long STACK_BASE(void) {
    unsigned long long t; __asm__ volatile("movq %%gs:8, %0" : "=r"(t)); return t;
}
#endif

typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef long               LONG;
typedef int                BOOL;
typedef void              *HANDLE;
typedef u16                WCHAR;
#define WINAPI __stdcall

typedef struct { u16 y, mo, dow, d, h, mi, s, ms; } SYSTEMTIME;

__declspec(dllimport) u32    WINAPI GetSystemDirectoryW(WCHAR *, u32);
__declspec(dllimport) void * WINAPI LoadLibraryW(const WCHAR *);
__declspec(dllimport) void * WINAPI GetProcAddress(void *, const char *);
__declspec(dllimport) void * WINAPI GetModuleHandleW(const WCHAR *);
__declspec(dllimport) u32    WINAPI GetModuleFileNameW(void *, WCHAR *, u32);
__declspec(dllimport) HANDLE WINAPI CreateFileW(const WCHAR *, u32, u32, void *, u32, u32, HANDLE);
__declspec(dllimport) BOOL   WINAPI WriteFile(HANDLE, const void *, u32, u32 *, void *);
__declspec(dllimport) BOOL   WINAPI ReadFile(HANDLE, void *, u32, u32 *, void *);
__declspec(dllimport) BOOL   WINAPI CloseHandle(HANDLE);
__declspec(dllimport) void   WINAPI GetLocalTime(SYSTEMTIME *);
__declspec(dllimport) BOOL   WINAPI DisableThreadLibraryCalls(void *);
__declspec(dllimport) BOOL   WINAPI VirtualProtect(void *, u64, u32, u32 *);
__declspec(dllimport) BOOL   WINAPI FlushInstructionCache(HANDLE, const void *, u64);
__declspec(dllimport) HANDLE WINAPI GetCurrentProcess(void);
__declspec(dllimport) u32    WINAPI GetCurrentThreadId(void);
__declspec(dllimport) HANDLE WINAPI CreateThread(void *, u64, u32 (WINAPI *)(void *), void *, u32, u32 *);
__declspec(dllimport) void   WINAPI Sleep(u32);
__declspec(dllimport) u64    WINAPI GetTickCount64(void);
__declspec(dllimport) u64    WINAPI VirtualQuery(const void *, void *, u64);
__declspec(dllimport) void * WINAPI AddVectoredExceptionHandler(u32, LONG (WINAPI *)(void *));
__declspec(dllimport) u32    WINAPI GetFileAttributesW(const WCHAR *);
__declspec(dllimport) u32    WINAPI GetLastError(void);
__declspec(dllimport) void   WINAPI SetLastError(u32);

/* ------------------------------------------------------------------ */
/* Addresses (sekiro.exe 1.6.0.0)                                     */
/* ------------------------------------------------------------------ */
#define RVA_FREE       0x1A40DA0u   /* free(heap, ptr)                      */
#define RVA_FREE_CONT  0x1A40DAEu   /* first instruction after our hook     */
#define RVA_SITE_A     0x1A40DD6u   /* game's "block not in use" error path */
#define RVA_SITE_B     0x1A40DFDu   /* game's "pointer outside heap" path   */
#define RVA_RELEASE    0x1CBD7C0u   /* SLSaveContent::Release: dec dword [rcx+250h]; ret */
#define RVA_CLEANUP    0x97D950u    /* owner cleanup: frees the content at [owner+18h]  */
#define RVA_CLEANUP_CONT 0x97D95Cu  /* first instruction after our hook                 */
#define RVA_JOB_STATUS 0x1CBD170u   /* u32 status(handle): the poller's own status read */
/* Save-job poller (+97CBA0), branch for statuses 0xE-0x13 (error dialogs):
 *   +97CCD0  xor edx,edx ; mov rcx,[rdi+28h] ; call +1CBD1D0 (answer 0) ; jmp +97CDDE (cleanup)
 * eax still holds the status read through the jump table, rdi = owner. */
#define RVA_Q_BRANCH   0x97CCD0u
#define RVA_Q_CLEANUP  0x97CDDEu    /* mov rcx,rdi ; call cleanup ; mov eax,9         */
#define RVA_Q_KEEP     0x97CD8Fu    /* mov eax,1 : "job still running, poll again"    */
#define RVA_ANSWER     0x1CBD1D0u   /* answer(handle, value)                           */
#define RVA_JOB_LOOKUP 0x1CBF1C0u   /* session = lookup(manager, id), locks           */
#define RVA_JOB_UNLOCK 0x1CBF580u   /* unlock(manager, id)                             */
#define RVA_SAVE_SESSION_VT 0x2E4FFD0u   /* vtable of SaveLoad2::SLSaveSession         */

static const u8 ORIG_FREE[14] = {0x48,0x85,0xD2, 0x0F,0x84,0xC1,0x01,0x00,0x00,
                                 0x48,0x89,0x74,0x24,0x20};
static const u8 ORIG_FREE_TAIL[5] = {0x57, 0x48,0x83,0xEC,0x20};  /* at +14, never patched */
static const u8 ORIG_A[27] = {
    0x4C,0x8B,0xCA, 0x4C,0x8D,0x05,0xC0,0x3F,0x39,0x01, 0xBA,0x93,0x07,0x00,0x00,
    0x48,0x8D,0x0D,0x04,0x40,0x39,0x01, 0xE8,0xAF,0xBA,0xF9,0xFF};
static const u8 ORIG_B[27] = {
    0x4C,0x8B,0xCF, 0x4C,0x8D,0x05,0x09,0x40,0x39,0x01, 0xBA,0x9A,0x07,0x00,0x00,
    0x48,0x8D,0x0D,0x35,0x40,0x39,0x01, 0xE8,0x88,0xBA,0xF9,0xFF};
/* dec dword ptr [rcx+250h] ; ret ; 9 x int3 (padding up to the next function) */
static const u8 ORIG_REL[16] = {0xFF,0x89,0x50,0x02,0x00,0x00, 0xC3,
                                0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC};
/* mov [rsp+18h],rbx ; push rbp ; sub rsp,20h ; xor ebp,ebp  (+ tail check: mov rbx,rcx) */
static const u8 ORIG_CLEANUP[12] = {0x48,0x89,0x5C,0x24,0x18, 0x55, 0x48,0x83,0xEC,0x20, 0x33,0xED};
static const u8 ORIG_CLEANUP_TAIL[3] = {0x48,0x8B,0xD9};
static const u8 ORIG_QBRANCH[16] = {0x33,0xD2, 0x48,0x8B,0x4F,0x28, 0xE8,0xF5,0x04,0x34,0x01,
                                    0xE9,0xFE,0x00,0x00,0x00};

/* ------------------------------------------------------------------ */
/* Assembly stubs                                                     */
/* ------------------------------------------------------------------ */
void free_hook(void);
void free_hook_nq(u64 heap, u64 ptr);   /* real free, callable from C */
void err_stub_a(void);
void err_stub_b(void);
void release_hook(void);
void cleanup_hook(void);
void question_hook(void);
u64  g_free_cont;            /* absolute address of RVA_FREE_CONT */
u64  g_cleanup_cont;         /* absolute address of RVA_CLEANUP_CONT */
u64  g_answer_fn, g_q_cleanup, g_q_keep;   /* absolute addresses used by question_hook */
u8   g_q_defer;              /* set by on_question: 1 = logic fix, poll again instead of cleaning up */

__asm__(
    ".intel_syntax noprefix\n"
    ".text\n"
    /* Replaces: test rdx,rdx / je ret / mov [rsp+20h],rsi
     * Entry: rcx = heap, rdx = ptr, rsp = 8 mod 16 */
    ".globl free_hook\n"
    "free_hook:\n"
    "    test rdx, rdx\n"
    "    jz 1f\n"
    "    mov r8, rsp\n"
    "    push rcx\n"
    "    push rdx\n"
    "    sub rsp, 0x28\n"
    "    call validate_free\n"
    "    add rsp, 0x28\n"
    "    pop rdx\n"
    "    pop rcx\n"
    "    test eax, eax\n"
    "    jz 1f\n"
    "    mov qword ptr [rsp+0x20], rsi\n"
    "    jmp qword ptr [rip + g_free_cont]\n"
    "1:\n"
    "    ret\n"

    /* Same as free_hook but without quarantine; also used as a plain
     * function call from C to really free a quarantined block. */
    ".globl free_hook_nq\n"
    "free_hook_nq:\n"
    "    test rdx, rdx\n"
    "    jz 3f\n"
    "    mov r8, rsp\n"
    "    push rcx\n"
    "    push rdx\n"
    "    sub rsp, 0x28\n"
    "    call validate_free_nq\n"
    "    add rsp, 0x28\n"
    "    pop rdx\n"
    "    pop rcx\n"
    "    test eax, eax\n"
    "    jz 3f\n"
    "    mov qword ptr [rsp+0x20], rsi\n"
    "    jmp qword ptr [rip + g_free_cont]\n"
    "3:\n"
    "    ret\n"

    /* Game's own error branches inside free. State there:
     * rdi = ptr, rsi = heap, rbx/rbp clobbered; saved rbx [rsp+30h],
     * rbp [rsp+38h], rsi [rsp+48h]; then pushed rdi; then return address.
     * Nothing in the heap has been modified yet: just leave the function. */
    ".globl err_stub_a\n"
    "err_stub_a:\n"
    "    mov edx, 1\n"
    "    jmp 2f\n"
    ".globl err_stub_b\n"
    "err_stub_b:\n"
    "    mov edx, 2\n"
    "2:\n"
    "    mov rbp, qword ptr [rsp+0x38]\n"
    "    mov rcx, rdi\n"
    "    mov r8, rsp\n"
    "    mov r9, rsi\n"
    "    sub rsp, 0x20\n"
    "    call on_game_error\n"
    "    add rsp, 0x20\n"
    "    mov rbx, qword ptr [rsp+0x30]\n"
    "    mov rsi, qword ptr [rsp+0x48]\n"
    "    add rsp, 0x20\n"
    "    pop rdi\n"
    "    ret\n"

    /* Verbose mode only. Replaces SLSaveContent::Release (+1CBD7C0),
     * called from the SLSaveSession destructor. Entry: rcx = content
     * object, rsp = 8 mod 16. on_release performs the game's decrement. */
    ".globl release_hook\n"
    "release_hook:\n"
    "    mov rdx, rsp\n"
    "    sub rsp, 0x28\n"
    "    call on_release\n"
    "    add rsp, 0x28\n"
    "    ret\n"

    /* Verbose mode only. Replaces the first 12 bytes of the owner cleanup
     * (+97D950). Entry: rcx = owner, rsp = 8 mod 16, [rsp] = return
     * address (which tells the poller branch). on_cleanup only reads;
     * then the 4 replaced instructions are replayed and execution goes on
     * at +97D95C. */
    ".globl cleanup_hook\n"
    "cleanup_hook:\n"
    "    push rcx\n"
    "    mov rdx, qword ptr [rsp+8]\n"
    "    sub rsp, 0x20\n"
    "    call on_cleanup\n"
    "    add rsp, 0x20\n"
    "    pop rcx\n"
    "    mov qword ptr [rsp+0x18], rbx\n"
    "    push rbp\n"
    "    sub rsp, 0x20\n"
    "    xor ebp, ebp\n"
    "    jmp qword ptr [rip + g_cleanup_cont]\n"

    /* Verbose or logic-fix mode. Replaces the poller's 0xE-0x13 branch
     * (+97CCD0, 16 bytes). Entered by a jump from the poller's body, so
     * rsp = 0 mod 16 as at its call sites; eax = status, rdi = owner.
     * Logs the question, answers it exactly as the game does, then either
     * cleans up now (game behaviour) or polls again (logic fix). */
    ".globl question_hook\n"
    "question_hook:\n"
    "    mov ecx, eax\n"
    "    mov rdx, rdi\n"
    "    sub rsp, 0x20\n"
    "    call on_question\n"
    "    add rsp, 0x20\n"
    "    mov byte ptr [rip + g_q_defer], al\n"
    "    xor edx, edx\n"
    "    mov rcx, qword ptr [rdi+0x28]\n"
    "    sub rsp, 0x20\n"
    "    call qword ptr [rip + g_answer_fn]\n"
    "    add rsp, 0x20\n"
    "    cmp byte ptr [rip + g_q_defer], 0\n"
    "    jne 4f\n"
    "    jmp qword ptr [rip + g_q_cleanup]\n"
    "4:\n"
    "    jmp qword ptr [rip + g_q_keep]\n"
    ".att_syntax\n");


/* ------------------------------------------------------------------ */
/* Globals                                                            */
/* ------------------------------------------------------------------ */
static u8   *g_base;
static u64   g_xlo[16], g_xhi[16];
static int   g_nx;
static WCHAR g_logpath[600];
static int   g_verbose;                  /* sekiro_crashfix_verbose.txt present */
static int   g_logicfix;                 /* the fix at +97CCD0 (always on; 0 only in tests) */
static volatile LONG g_n_fcalls, g_n_ffail;   /* save-file trace counters */
static volatile LONG g_loglock, g_lines, g_alines;
static volatile LONG g_n_repair, g_n_skip, g_n_game, g_n_crash;
static volatile long long g_n_frees, g_log_bytes;

/* Ring buffer of the last frees, dumped in crash reports */
typedef struct { u64 t, ptr, h, prev, nh, ret1, ret2; u32 tid, res; } FreeRec;
#define RING 64
static FreeRec g_ring[RING];
static volatile long long g_ring_i;

/* Heaps seen so far */
static volatile u64 g_heaps[16];


/* ------------------------------------------------------------------ */
/* Tiny log, no CRT                                                   */
/* ------------------------------------------------------------------ */
static int put_str(char *b, int p, const char *s) { while (*s) b[p++] = *s++; return p; }
static int put_dec(char *b, int p, u64 v, int w) {
    char t[24]; int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n < w) t[n++] = '0';
    while (n) b[p++] = t[--n];
    return p;
}
static int put_hex(char *b, int p, u64 v, int digits) {
    static const char H[] = "0123456789ABCDEF";
    int i; for (i = (digits - 1) * 4; i >= 0; i -= 4) b[p++] = H[(v >> i) & 0xF];
    return p;
}
static int put_time(char *b, int p) {
    SYSTEMTIME t; GetLocalTime(&t);
    p = put_dec(b, p, t.h, 2); b[p++] = ':';
    p = put_dec(b, p, t.mi, 2); b[p++] = ':';
    p = put_dec(b, p, t.s, 2); b[p++] = '.';
    p = put_dec(b, p, t.ms, 3); b[p++] = ' ';
    return p;
}
static void write_log(const char *buf, int len) {
    u32 w; HANDLE h; long i; int got = 0;
    if (__sync_add_and_fetch(&g_log_bytes, len) > 16ll * 1024 * 1024) return;   /* 16 MB cap */
    /* bounded spin: a crash report must never deadlock on our own lock */
    for (i = 0; i < 50000000; i++) if (!__sync_lock_test_and_set(&g_loglock, 1)) { got = 1; break; }
    h = CreateFileW(g_logpath, 0x4 /*FILE_APPEND_DATA*/, 0x3, 0, 4 /*OPEN_ALWAYS*/, 0x80, 0);
    if (h != (HANDLE)(long long)-1) { WriteFile(h, buf, (u32)len, &w, 0); CloseHandle(h); }
    if (got) __sync_lock_release(&g_loglock);
}
static void log_msg(const char *msg) {
    char buf[200]; int p = put_time(buf, 0);
    p = put_str(buf, p, msg); buf[p++] = '\r'; buf[p++] = '\n';
    write_log(buf, p);
}
static void log_bytes(const char *msg, const u8 *q, int n) {
    char buf[200]; int p = put_time(buf, 0), i;
    p = put_str(buf, p, msg);
    for (i = 0; i < n; i++) { buf[p++] = ' '; p = put_hex(buf, p, q[i], 2); }
    buf[p++] = '\r'; buf[p++] = '\n';
    write_log(buf, p);
}
static int log_budget(void) { return __sync_add_and_fetch(&g_lines, 1) <= 2000; }
/* separate budget for the runtime-analysis lines, so they never starve the
 * repair/skip/crash lines */
static int alog_budget(void) {
    return __sync_add_and_fetch(&g_alines, 1) <= (g_verbose ? 100000 : 2000);
}

/* Readable memory check (VirtualQuery), so diagnostics never fault */
static int readable(u64 a, u64 len) {
    u8 mbi[48]; u64 base, size; u32 state, prot;
    if (a < 0x10000 || a >= 0x7FFFFFFF0000ull) return 0;
    if (!VirtualQuery((const void *)a, mbi, sizeof mbi)) return 0;
    base = *(u64 *)(mbi + 0); size = *(u64 *)(mbi + 0x18);
    state = *(u32 *)(mbi + 0x20); prot = *(u32 *)(mbi + 0x24);
    if (state != 0x1000 || (prot & 0x101) || !(prot & 0xEE)) return 0;
    return a + len <= base + size;
}

/* Hex dump, 32 bytes per line */
static void log_hexdump(const char *title, u64 a, u64 len) {
    char buf[300]; int p; u64 off;
    if (!log_budget()) return;
    p = put_str(buf, 0, "    "); p = put_str(buf, p, title);
    p = put_str(buf, p, " @"); p = put_hex(buf, p, a, 12);
    if (!readable(a, len)) { p = put_str(buf, p, " (unreadable)\r\n"); write_log(buf, p); return; }
    buf[p++] = '\r'; buf[p++] = '\n'; write_log(buf, p);
    for (off = 0; off < len; off += 32) {
        u64 k;
        p = put_str(buf, 0, "      +"); p = put_hex(buf, p, off, 3); buf[p++] = ':';
        for (k = 0; k < 32 && off + k < len; k++) {
            if ((k & 7) == 0) buf[p++] = ' ';
            p = put_hex(buf, p, ((const u8 *)a)[off + k], 2);
        }
        buf[p++] = '\r'; buf[p++] = '\n'; write_log(buf, p);
    }
}

/* Scan the stack for values that look like return addresses into sekiro.exe */
static int looks_like_ret(u64 v) {
    const u8 *c; int i, ok = 0;
    for (i = 0; i < g_nx; i++) if (v >= g_xlo[i] + 8 && v < g_xhi[i]) { ok = 1; break; }
    if (!ok) return 0;
    c = (const u8 *)v;
    if (c[-5] == 0xE8) return 1;
    if (c[-6] == 0xFF && c[-5] == 0x15) return 1;
    if (c[-2] == 0xFF && (c[-1] & 0xF8) == 0xD0) return 1;
    if (c[-3] == 0xFF && (c[-2] & 0x38) == 0x10) return 1;
    if (c[-6] == 0xFF && (c[-5] & 0x38) == 0x10) return 1;
    return 0;
}
static int put_callers(char *buf, int p, u64 *sp) {
    u64 top, *q; int n = 0;
    top = STACK_BASE();   /* TEB->StackBase */
    p = put_str(buf, p, "\r\n    callers:");
    for (q = sp; (u64)(q + 1) <= top && q < sp + 200 && n < 10; q++)
        if (looks_like_ret(*q)) {
            p = put_str(buf, p, " +"); p = put_hex(buf, p, *q - (u64)g_base, 7); n++;
        }
    return p;
}

/* ------------------------------------------------------------------ */
/* Heap validation                                                    */
/* ------------------------------------------------------------------ */
#define HEAP_LO(h) (*(u64 *)((h) + 0x28))   /* lowest valid user pointer  */
#define HEAP_HI(h) (*(u64 *)((h) + 0x30))   /* highest valid user pointer */

/* Is blk a 16-byte aligned block header inside this heap? (lo/hi are the
 * heap's user-pointer bounds; passed explicitly because several heaps,
 * each with its own lock, can be freeing at the same time.) */
static int in_heap(u64 blk, u64 lo, u64 hi) {
    return (blk & 0xF) == 0 && blk + 0x10 >= lo && blk <= hi + 0x10 && blk >= 0x10000;
}
static u64 rd(u64 a) { return *(volatile u64 *)a; }

/* Is F a free block whose next pointer is exactly B? */
static int is_free_before(u64 F, u64 B, u64 lo, u64 hi) {
    u64 fh;
    if (!in_heap(F, lo, hi) || F >= B) return 0;
    fh = rd(F + 8);
    return (fh & 1) == 0 && (fh & ~3ull) == B;
}

static void log_event(const char *what, u64 ptr, u64 a, u64 b, u64 *sp, int callers) {
    char buf[600]; int p;
    if (!log_budget()) return;
    p = put_time(buf, 0);
    p = put_str(buf, p, what);
    p = put_str(buf, p, " ptr="); p = put_hex(buf, p, ptr, 12);
    p = put_str(buf, p, " a=");   p = put_hex(buf, p, a, 16);
    p = put_str(buf, p, " b=");   p = put_hex(buf, p, b, 16);
    p = put_str(buf, p, " [repaired="); p = put_dec(buf, p, (u64)g_n_repair, 1);
    p = put_str(buf, p, " skipped=");   p = put_dec(buf, p, (u64)g_n_skip, 1);
    p = put_str(buf, p, "]");
    if (callers) p = put_callers(buf, p, sp);
    buf[p++] = '\r'; buf[p++] = '\n';
    write_log(buf, p);
}

/* Called from free_hook, under the heap lock. Return 1 to let the game
 * free the block, 0 to skip (leak) it. */
static void ring_add(u64 ptr, u64 h, u64 prev, u64 nh, u64 *ret_sp, u32 res) {
    long long i = __sync_fetch_and_add(&g_ring_i, 1);
    FreeRec *r = &g_ring[i & (RING - 1)];
    u64 *q; int k;
    r->t = GetTickCount64(); r->tid = GetCurrentThreadId(); r->res = res;
    r->ptr = ptr; r->h = h; r->prev = prev; r->nh = nh;
    r->ret1 = ret_sp[0]; r->ret2 = 0;
    for (q = ret_sp + 1, k = 0; k < 24; k++, q++) if (looks_like_ret(*q)) { r->ret2 = *q; break; }
}

static void note_heap(u64 heap, u64 lo, u64 hi) {
    int i;
    for (i = 0; i < 16; i++) {
        if (g_heaps[i] == heap) return;
        if (g_heaps[i] == 0 && __sync_bool_compare_and_swap(&g_heaps[i], 0, heap)) {
            char buf[160]; int p = put_time(buf, 0);
            p = put_str(buf, p, "heap seen: obj="); p = put_hex(buf, p, heap, 12);
            p = put_str(buf, p, " range="); p = put_hex(buf, p, lo, 12);
            p = put_str(buf, p, "-"); p = put_hex(buf, p, hi, 12);
            buf[p++] = '\r'; buf[p++] = '\n'; write_log(buf, p);
            return;
        }
    }
}



/* ================================================================== */
/* QUARANTINE (the fix for the root cause)                             */
/* ================================================================== */
/*
 * Blocks of 0x260 bytes (the 0x258-byte SLSaveContent plus header) freed in
 * the main heap are not given back to the allocator immediately: they are
 * kept, destroyed but untouched, in a table of slots.
 *
 *  - SLSaveContent objects (recognised by their vtable, still in place
 *    after the destructor) are released once their job counter at +0x250
 *    is back to 0, i.e. once every SLSaveSession that used them has been
 *    destroyed, plus a short margin. That is the last write the game ever
 *    makes to them. A late decrement therefore always lands in dead memory
 *    that still belongs to the dead object.
 *  - Any other 0x260-byte block is kept Q_MS, as in 1.0.
 *
 * Every content object freed while its counter was not 0 is the bug about
 * to happen: it is logged with the game code path that freed it.
 */
#define RVA_MAIN_HEAP   0x3B182D8u   /* heap object that gets corrupted                   */
#define RVA_CONTENT_VT  0x2E4F2A0u   /* vtable of SaveLoad2::SLSaveContent                 */
#define CNT_OFF         0x250u       /* SLSaveContent: number of save jobs using it (u32)  */
#define VICTIM_BLOCK    0x260u       /* heap block size of the 0x258-byte object           */
#define Q_MS            10000        /* other 0x260 blocks: fixed delay (as in 1.0)        */
#define Q_MIN_MS        2000         /* content: minimum hold, even with counter at 0      */
#define Q_SETTLE_MS     1000         /* content: hold this long after the counter hit 0    */
#define Q_STUCK_MS      600000       /* content still in use after 10 min: log it, keep it */
#define Q_SCAN_MS       50           /* how often the table is scanned                     */
#define Q_N             1024         /* quarantine capacity (peak seen in 1.0 logs: 145)   */

#define QF_CONTENT  1u   /* SLSaveContent object                  */
#define QF_INUSE    2u   /* counter was not 0 when it was freed   */
#define QF_STUCK    4u   /* stuck warning already logged          */
#define QF_RELSEEN  8u   /* verbose: late Release caught by hook  */

typedef struct { u64 ptr, t, t_zero, site; u32 cnt0, flags, status; } QSlot;
static QSlot g_q[Q_N];
static int   g_q_used;
static u64   g_q_last_scan;
static volatile long long g_q_in, g_q_out;
static volatile LONG g_q_lock, g_q_full_logged;
static volatile LONG g_n_content, g_n_inuse, g_n_late_seen, g_n_stuck;
static volatile LONG g_n_release, g_n_late_caught, g_n_rel_bad;
static volatile u64  g_max_late_ms;
static void (*g_free_direct)(u64, u64) = free_hook_nq;

static void q_lock(void)   { while (__sync_lock_test_and_set(&g_q_lock, 1)) { } }
static void q_unlock(void) { __sync_lock_release(&g_q_lock); }

static void note_max(u64 ms) {
    u64 old;
    do { old = g_max_late_ms; if (ms <= old) return; }
    while (!__sync_bool_compare_and_swap(&g_max_late_ms, old, ms));
}

/* Which status branch of the save-job poller (+97CBA0) freed the content.
 * These are the return addresses of its calls to the cleanup +97D950. */
static const char *site_name(u64 site) {
    switch (site ? (u32)(site - (u64)g_base) : 0) {
        case 0x97CC9F: return "status 0xC";
        case 0x97CCC6: return "status 0xD";
        case 0x97CDA9: return "status 0x14 (job already gone)";
        case 0x97CDE6: return "status 0xE-0x13/other";
        case 0:        return "unknown";
        default:       return "other";
    }
}
/* First return address on the stack inside the save-owner code
 * (+97C000..+97F000), skipping the cleanup routine itself (+97D9E1). */
static u64 find_site(u64 *sp) {
    u64 top = STACK_BASE(), *q;
    for (q = sp; (u64)(q + 1) <= top && q < sp + 128; q++) {
        u64 v = *q, r;
        if (!looks_like_ret(v)) continue;
        r = v - (u64)g_base;
        if (r >= 0x97C000 && r < 0x97F000 && r != 0x97D9E1) return v;
    }
    return 0;
}

/* Verbose mode: what the owner cleanup (+97D950) saw just before freeing a
 * content object. Filled by on_cleanup, read by q_push on the same free. */
#define ST_NONE 0xFFFFFFFFu
static volatile u64 g_cl_content, g_cl_owner, g_cl_site;
static volatile u32 g_cl_status = ST_NONE, g_cl_tid;
static u32 (*g_job_status)(u64 handle);   /* the game's +1CBD170, set when the hook is applied */

/* One analysis line: "<time> <what> ptr=… counter=… [status] [site] [after=N ms] <tidname>=…"
 * tidname is "tid" when the current thread is the one that acted, and
 * "seen_by" when it only noticed something another thread did. */
static void alog(const char *what, u64 ptr, u32 cnt, u32 status, u64 site, u64 ms, int with_ms,
                 const char *tidname, u64 *sp) {
    char buf[600]; int p;
    if (!alog_budget()) return;
    p = put_time(buf, 0);
    p = put_str(buf, p, what);
    p = put_str(buf, p, " ptr="); p = put_hex(buf, p, ptr, 12);
    p = put_str(buf, p, " counter="); p = put_dec(buf, p, cnt, 1);
    if (status != ST_NONE) { p = put_str(buf, p, " job_status=0x"); p = put_hex(buf, p, status, 2); }
    if (site) {
        p = put_str(buf, p, " freed_by=+"); p = put_hex(buf, p, site - (u64)g_base, 7);
        p = put_str(buf, p, " ("); p = put_str(buf, p, site_name(site)); p = put_str(buf, p, ")");
    }
    if (with_ms) { p = put_str(buf, p, " after="); p = put_dec(buf, p, ms, 1); p = put_str(buf, p, "ms"); }
    buf[p++] = ' '; p = put_str(buf, p, tidname); buf[p++] = '=';
    p = put_hex(buf, p, GetCurrentThreadId(), 4);
    if (sp) p = put_callers(buf, p, sp);
    buf[p++] = '\r'; buf[p++] = '\n';
    write_log(buf, p);
}

/* Verbose mode: replaces the entry of the owner cleanup (+97D950), called
 * on the main thread right after the poller decided to clean up. Reads the
 * job status the same way the poller does (+1CBD170 on the handle at
 * [owner+28h]) and remembers it for the content free that follows. Only
 * reads: the cleanup then runs unchanged. */
/* Logic fix: owners whose cleanup was deferred, so the end of their job can
 * be reported. Main thread only. */
static u64 g_deferred[16];
static u64 g_deferred_t[16];
static int g_deferred_asks[16];            /* questions from the same job (answer 0 ends a save error, */
#define MAX_ASKS 3                          /* so >1 is not expected); after 3, behave like the game      */
static volatile LONG g_n_question[8];       /* questions seen per status 0xE..0x13+ */
static volatile LONG g_n_deferred, g_n_deferred_done, g_n_gaveup;

static const char *question_name(u32 st) {
    switch (st) {
        case 0x0F: return "SLLoadErrorOperation";
        case 0x10: return "SLSaveErrorOperation: the save could not be written";
        case 0x11: return "SLDeleteErrorOperation";
        case 0x12: return "SLNoFileErrorOperation";
        case 0x13: return "SLBrokenFileErrorOperation";
        default:   return "unknown";
    }
}

static int put_result_line(char *buf, int p, u64 owner);

void on_cleanup(u64 owner, u64 ret) {
    u64 content = *(volatile u64 *)(owner + 0x18), handle = *(volatile u64 *)(owner + 0x28);
    u32 st = ST_NONE;
    int i;
    if (handle && g_job_status) st = g_job_status(handle);
    for (i = 0; i < 16; i++)
        if (g_deferred[i] == owner) {                    /* a job whose cleanup we deferred is done */
            char buf[400]; int p = put_time(buf, 0);
            u64 now = GetTickCount64();
            p = put_str(buf, p, "save job ended, cleaning up now (fixed order). owner=");
            p = put_hex(buf, p, owner, 12);
            p = put_str(buf, p, " job_status=0x"); p = put_hex(buf, p, st, 2);
            p = put_str(buf, p, " ("); p = put_str(buf, p, site_name(ret)); p = put_str(buf, p, ")");
            p = put_result_line(buf, p, owner);
            if (content) {
                p = put_str(buf, p, " counter="); p = put_dec(buf, p, *(volatile u32 *)(content + CNT_OFF), 1);
            }
            p = put_str(buf, p, " waited="); p = put_dec(buf, p, now - g_deferred_t[i], 1); p = put_str(buf, p, "ms");
            buf[p++] = '\r'; buf[p++] = '\n';
            if (alog_budget()) write_log(buf, p);
            g_deferred[i] = 0;
            __sync_add_and_fetch(&g_n_deferred_done, 1);
        }
    if (!content) return;                                /* nothing will be freed */
    g_cl_owner = owner; g_cl_site = ret; g_cl_status = st;
    g_cl_tid = GetCurrentThreadId();
    g_cl_content = content;                              /* written last: marks the record valid */
}

/* Job details through the game's own lookup (takes the queue and job locks,
 * like the poller's status read). Appends " job=… class step_result=…
 * result=… mode=…" to buf. */
static u64 (*g_job_lookup)(u64 mgr, int id);
static void (*g_job_unlock)(u64 mgr, int id);
static int put_result_line(char *buf, int p, u64 owner) {
    u64 h = *(volatile u64 *)(owner + 0x28), mgr, s, res;
    int id;
    if (!h || !g_job_lookup) return p;
    mgr = *(volatile u64 *)h; id = *(volatile int *)(h + 8); res = *(volatile u64 *)(h + 0x10);
    if (res) { p = put_str(buf, p, " result="); p = put_dec(buf, p, *(volatile u32 *)(res + 0x10), 1); }
    if (!mgr) return p;
    s = g_job_lookup(mgr, id);
    if (s) {
        u64 r2 = *(volatile u64 *)(s + 0xA0);
        p = put_str(buf, p, " job="); p = put_hex(buf, p, s, 12);
        p = put_str(buf, p, *(volatile u64 *)s == (u64)g_base + RVA_SAVE_SESSION_VT ? " (SLSaveSession)" : " (other session)");
        p = put_str(buf, p, " step_result="); p = put_dec(buf, p, *(volatile u32 *)(s + 0x9C), 1);
        p = put_str(buf, p, " mode="); p = put_dec(buf, p, *(volatile u32 *)(s + 0xE8), 1);
        if (r2 && r2 != res) { p = put_str(buf, p, " job_result="); p = put_dec(buf, p, *(volatile u32 *)(r2 + 0x10), 1); }
    } else {
        p = put_str(buf, p, " job=gone");
    }
    g_job_unlock(mgr, id);
    return p;
}

/* Called from question_hook: the poller is about to acknowledge an error
 * dialog of a save job (status 0xE-0x13) and, in the game's code, free the
 * job's content right away. Returns 1 to defer the cleanup (the fix). */
int on_question(u32 status, u64 owner) {
    char buf[600]; int p, i, defer = g_logicfix;
    u64 content = *(volatile u64 *)(owner + 0x18);
    __sync_add_and_fetch(&g_n_question[status >= 0xE && status <= 0x13 ? status - 0xE : 7], 1);
    if (defer) {
        for (i = 0; i < 16 && g_deferred[i] && g_deferred[i] != owner; i++) { }
        if (i == 16) defer = 0;                          /* table full: behave like the game */
        else if (g_deferred[i] != owner) {               /* first question from this job */
            __sync_add_and_fetch(&g_n_deferred, 1);
            g_deferred[i] = owner; g_deferred_t[i] = GetTickCount64(); g_deferred_asks[i] = 1;
        } else if (++g_deferred_asks[i] > MAX_ASKS) {    /* precaution: never wait on one job forever */
            defer = 0; g_deferred[i] = 0;
            __sync_add_and_fetch(&g_n_gaveup, 1);
        }
    }
    if (!alog_budget()) return defer;
    p = put_time(buf, 0);
    p = put_str(buf, p, "SAVE FAILED status=0x"); p = put_hex(buf, p, status, 2);
    p = put_str(buf, p, " ("); p = put_str(buf, p, question_name(status)); p = put_str(buf, p, ") owner=");
    p = put_hex(buf, p, owner, 12);
    p = put_result_line(buf, p, owner);
    if (content) {
        p = put_str(buf, p, " content="); p = put_hex(buf, p, content, 12);
        p = put_str(buf, p, " counter="); p = put_dec(buf, p, *(volatile u32 *)(content + CNT_OFF), 1);
    }
    p = put_str(buf, p, defer ? " -> acknowledged, cleanup waits for the job to end"
                    : g_logicfix ? " -> acknowledged, cleanup now (wait limit reached: game behaviour, quarantine protects)"
                                 : " -> acknowledged, cleanup now (game behaviour)");
    p = put_str(buf, p, " tid="); p = put_hex(buf, p, GetCurrentThreadId(), 4);
    buf[p++] = '\r'; buf[p++] = '\n';
    write_log(buf, p);
    return defer;
}

/* Scan the table and really free what is safe to free. Called on main-heap
 * frees, under the heap lock. */
static void q_drain(void) {
    u64 now = GetTickCount64(), rel[64];
    struct { u64 ptr, site, ms; u32 cnt, status; int kind; } ev[16];   /* logged after unlocking */
    int n = 0, ne = 0, i;
    if (now - g_q_last_scan < Q_SCAN_MS) return;
    g_q_last_scan = now;
    q_lock();
    for (i = 0; i < Q_N && n < 64 && g_q_used; i++) {
        QSlot *s = &g_q[i];
        int release = 0;
        if (!s->ptr) continue;
        if (s->flags & QF_CONTENT) {
            int c = (int)*(volatile u32 *)(s->ptr + CNT_OFF);
            if (c <= 0) {
                if (!s->t_zero) {
                    s->t_zero = now;
                    if (s->flags & QF_INUSE) {               /* the late decrement happened */
                        __sync_add_and_fetch(&g_n_late_seen, 1);
                        note_max(now - s->t);
                        if (ne < 16) { ev[ne].ptr = s->ptr; ev[ne].site = s->site; ev[ne].ms = now - s->t;
                                       ev[ne].cnt = (u32)c; ev[ne].status = s->status; ev[ne].kind = 1; ne++; }
                    }
                }
                release = now - s->t >= Q_MIN_MS && now - s->t_zero >= Q_SETTLE_MS;
            } else if (!(s->flags & QF_STUCK) && now - s->t >= Q_STUCK_MS) {
                s->flags |= QF_STUCK;                        /* keep holding it: leaking is safe */
                __sync_add_and_fetch(&g_n_stuck, 1);
                if (ne < 16) { ev[ne].ptr = s->ptr; ev[ne].site = s->site; ev[ne].ms = now - s->t;
                               ev[ne].cnt = (u32)c; ev[ne].status = s->status; ev[ne].kind = 2; ne++; }
            }
            if (release && g_verbose && ne < 16) {
                ev[ne].ptr = s->ptr; ev[ne].site = s->site; ev[ne].ms = now - s->t;
                ev[ne].cnt = (u32)c; ev[ne].status = s->status; ev[ne].kind = 3; ne++;
            }
        } else {
            release = now - s->t >= Q_MS;
        }
        if (release) { rel[n++] = s->ptr; s->ptr = 0; g_q_used--; }
    }
    q_unlock();
    for (i = 0; i < ne; i++)
        alog(ev[i].kind == 1 ? "LATE DECREMENT observed: counter of a freed content object reached 0"
           : ev[i].kind == 2 ? "WARNING: content object still in use, kept in quarantine"
                             : "content object released", ev[i].ptr, ev[i].cnt, ev[i].status, ev[i].site,
             ev[i].ms, 1, "seen_by", 0);
    for (i = 0; i < n; i++) {
        __sync_add_and_fetch(&g_q_out, 1);
        g_free_direct((u64)g_base + RVA_MAIN_HEAP, rel[i]);
    }
}

/* Keep a freed 0x260 block. Returns 0 if the table is full (the block is
 * then freed normally, through the validation). */
static int q_push(u64 ptr, u64 *ret_sp) {
    int i, content = *(volatile u64 *)ptr == (u64)g_base + RVA_CONTENT_VT;
    u32 cnt = content ? *(volatile u32 *)(ptr + CNT_OFF) : 0;
    u64 site = content ? find_site(ret_sp) : 0, now = GetTickCount64();
    u32 status = ST_NONE;
    if (content && g_cl_content == ptr && g_cl_tid == GetCurrentThreadId()) {
        status = g_cl_status;                    /* verbose: exact job status, from on_cleanup */
        if (g_cl_site) site = g_cl_site;         /* and the exact poller branch */
        g_cl_content = 0;
    }
    q_lock();
    for (i = 0; i < Q_N && g_q[i].ptr; i++) { }
    if (i == Q_N) {
        q_unlock();
        if (!__sync_lock_test_and_set(&g_q_full_logged, 1)) log_msg("WARNING: quarantine full, freeing normally");
        return 0;
    }
    g_q[i].ptr = ptr; g_q[i].t = now; g_q[i].site = site; g_q[i].cnt0 = cnt; g_q[i].status = status;
    g_q[i].t_zero = content && (int)cnt <= 0 ? now : 0;    /* already unused when freed */
    g_q[i].flags = (content ? QF_CONTENT : 0u) | (content && (int)cnt > 0 ? QF_INUSE : 0u);
    g_q_used++;
    q_unlock();
    __sync_add_and_fetch(&g_q_in, 1);
    if (content) {
        __sync_add_and_fetch(&g_n_content, 1);
        if ((int)cnt > 0) {
            __sync_add_and_fetch(&g_n_inuse, 1);
            alog("CONTENT FREED WHILE IN USE (the bug, now harmless)", ptr, cnt, status, site, 0, 0, "tid", ret_sp);
        } else if (g_verbose) {
            alog("content freed", ptr, cnt, status, site, 0, 0, "tid", 0);
        }
    }
    return 1;
}

/* Verbose mode: replaces SLSaveContent::Release (+1CBD7C0). Runs on the
 * thread that destroys the save job. Performs the game's decrement. */
void on_release(u64 obj, u64 *sp) {
    u64 now = GetTickCount64(), t = 0, site = 0;
    int i, found = 0;
    u32 before, status = ST_NONE;
    q_lock();
    for (i = 0; i < Q_N; i++)
        if (g_q[i].ptr == obj) {
            found = 1; t = g_q[i].t; site = g_q[i].site; status = g_q[i].status; g_q[i].flags |= QF_RELSEEN;
            break;
        }
    q_unlock();
    before = __sync_fetch_and_sub((volatile u32 *)(obj + CNT_OFF), 1);   /* the game's own decrement */
    __sync_add_and_fetch(&g_n_release, 1);
    if (found) {
        __sync_add_and_fetch(&g_n_late_caught, 1);
        alog("LATE RELEASE CAUGHT: save job released a freed content object", obj, before - 1, status, site,
             now - t, 1, "tid", sp);
    } else if (*(volatile u64 *)obj != (u64)g_base + RVA_CONTENT_VT) {
        __sync_add_and_fetch(&g_n_rel_bad, 1);
        alog("RELEASE ON A NON-CONTENT OBJECT (freed and reused memory?)", obj, before - 1, ST_NONE, 0, 0, 0,
             "tid", sp);
        log_hexdump("object", obj, 0x260);
    } else if (g_verbose) {
        alog("release", obj, before - 1, ST_NONE, 0, 0, 0, "tid", sp);
    }
}

static int validate_core(u64 heap, u64 ptr, u64 *ret_sp, int allow_q);
int validate_free(u64 heap, u64 ptr, u64 *ret_sp)    { return validate_core(heap, ptr, ret_sp, 1); }
int validate_free_nq(u64 heap, u64 ptr, u64 *ret_sp) { return validate_core(heap, ptr, ret_sp, 0); }

static int validate_core(u64 heap, u64 ptr, u64 *ret_sp, int allow_q) {
    u64 B, h = 0, N, nh = 0, P = 0, cand, fixed = 0, lo, hi;
    u64 *sp = ret_sp;
    int d, res = 1;

    __sync_add_and_fetch(&g_n_frees, 1);
    lo = HEAP_LO(heap); hi = HEAP_HI(heap);
    note_heap(heap, lo, hi);

    if ((ptr & 0xF) || ptr < lo || ptr > hi) {
        /* the game's own range check would also catch this; let it handle */
        ring_add(ptr, 0, 0, 0, ret_sp, 9);
        return 1;
    }
    B = ptr - 0x10;
    h = rd(B + 8);

    if ((h & 1) == 0) {                          /* not in use: double free */
        __sync_add_and_fetch(&g_n_skip, 1);
        log_event("SKIP double free", ptr, h, 0, sp, 1);
        ring_add(ptr, h, P, nh, ret_sp, 0);
        return 0;
    }

    if (allow_q && heap == (u64)g_base + RVA_MAIN_HEAP) {
        q_drain();                               /* release what is safe to release */
        if ((h & ~3ull) - B == VICTIM_BLOCK && q_push(ptr, ret_sp)) {
            ring_add(ptr, h, 0, 0, ret_sp, 3);   /* 3 = quarantined */
            return 0;                            /* the game thinks it is freed */
        }
    }

    /* ---- next block ---- */
    N = h & ~3ull;
    if (!in_heap(N, lo, hi) || N <= B) {
        __sync_add_and_fetch(&g_n_skip, 1);
        log_event("SKIP bad next pointer", ptr, h, 0, sp, 1);
        ring_add(ptr, h, P, nh, ret_sp, 0);
        return 0;
    }
    nh = rd(N + 8);
    if ((nh & 2) == 0) {
        /* N thinks we are already free although we are in use: the game
         * would compute "nh - 2" and create a misaligned pointer. */
        __sync_add_and_fetch(&g_n_skip, 1);
        log_event("SKIP next block flags inconsistent", ptr, h, nh, sp, 1);
        ring_add(ptr, h, P, nh, ret_sp, 0);
        return 0;
    }
    if ((nh & 1) == 0) {
        /* N is free and will be merged: its own next must be sane */
        u64 NN = nh & ~3ull;
        if ((nh & 3) != 2 || !in_heap(NN, lo, hi) || NN <= N || rd(NN) != N) {
            __sync_add_and_fetch(&g_n_skip, 1);
            log_event("SKIP corrupt free neighbour (next)", ptr, nh, NN, sp, 0);
            ring_add(ptr, h, P, nh, ret_sp, 0);
            return 0;
        }
    }

    /* ---- previous block (only used when it is free) ---- */
    if ((h & 2) == 0) {
        P = rd(B);
        if (!is_free_before(P, B, lo, hi)) {
            /* Use-after-free damage: P is off by a few bytes. Look for the
             * real free block among the 16-byte aligned addresses nearby. */
            for (d = -2; d <= 2 && !fixed; d++) {
                cand = ((P + 8) & ~0xFull) + (u64)(long long)(d * 16);
                if (is_free_before(cand, B, lo, hi)) fixed = cand;
            }
            if (fixed) {
                LONG nr;
                *(volatile u64 *)B = fixed;
                nr = __sync_add_and_fetch(&g_n_repair, 1);
                log_event("REPAIR prev pointer", ptr, P, fixed, sp, 1);
                if (nr <= 3) log_hexdump("damaged free block (P+0x10..B+8)", fixed + 0x10, B + 8 - (fixed + 0x10));
                res = 2;
            } else {
                __sync_add_and_fetch(&g_n_skip, 1);
                log_event("SKIP corrupt free neighbour (prev)", ptr, P, h, sp, 0);
                ring_add(ptr, h, P, nh, ret_sp, 0);
                return 0;
            }
        }
    }
    ring_add(ptr, h, P, nh, ret_sp, (u32)res);
    return 1;
}

/* Game's own error branches (should now be rare: validate_free runs first) */
void on_game_error(u64 ptr, int reason, u64 *sp, u64 heap) {
    (void)heap;
    __sync_add_and_fetch(&g_n_game, 1);
    log_event(reason == 1 ? "SKIP (game check) block not in use"
                          : "SKIP (game check) pointer outside heap", ptr, 0, 0, sp, 1);
}


/* ------------------------------------------------------------------ */
/* Crash reporter (first-chance, never interferes: always continues    */
/* the normal exception search)                                        */
/* ------------------------------------------------------------------ */
static const char *REGN[16] = {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
                               "r8 ","r9 ","r10","r11","r12","r13","r14","r15"};
static volatile u64 g_seen_rip[8];

static int put_addr(char *b, int p, u64 v) {           /* "sekiro+RVA" or raw */
    if (v >= (u64)g_base && v < (u64)g_base + 0x5000000) {
        p = put_str(b, p, "sekiro+"); return put_hex(b, p, v - (u64)g_base, 7);
    }
    return put_hex(b, p, v, 16);
}

static void dump_ring(void) {
    char buf[300]; int p; long long end = g_ring_i, i;
    u64 now = GetTickCount64();
    p = put_str(buf, 0, "  last frees (newest last; res 0=skipped 1=ok 2=repaired 3=quarantined 9=out of range):\r\n");
    write_log(buf, p);
    for (i = end - 32; i < end; i++) {
        FreeRec *r;
        if (i < 0) continue;
        r = &g_ring[i & (RING - 1)];
        p = put_str(buf, 0, "    -"); p = put_dec(buf, p, now - r->t, 1); p = put_str(buf, p, "ms tid=");
        p = put_hex(buf, p, r->tid, 4);
        p = put_str(buf, p, " res="); p = put_dec(buf, p, r->res, 1);
        p = put_str(buf, p, " ptr="); p = put_hex(buf, p, r->ptr, 12);
        p = put_str(buf, p, " h=");   p = put_hex(buf, p, r->h, 12);
        p = put_str(buf, p, " prev="); p = put_hex(buf, p, r->prev, 12);
        p = put_str(buf, p, " nh=");  p = put_hex(buf, p, r->nh, 12);
        p = put_str(buf, p, " from "); p = put_addr(buf, p, r->ret1);
        p = put_str(buf, p, " <- ");  p = put_addr(buf, p, r->ret2);
        buf[p++] = '\r'; buf[p++] = '\n'; write_log(buf, p);
    }
}

static LONG WINAPI crash_veh(void *ep_) {
    u64 *ep = (u64 *)ep_;
    u32 *er = (u32 *)ep[0];
    u8 *ctx = (u8 *)ep[1];
    u32 code = er[0];
    u64 rip, *regs, nparams;
    char buf[700]; int p, i, k;

    if (code != 0xC0000005u && code != 0xC0000374u && code != 0xC000001Du &&
        code != 0xC0000096u && code != 0x80000002u) return 0;
    rip = *(u64 *)(ctx + 0xF8);
    for (i = 0; i < 8; i++) {
        if (g_seen_rip[i] == rip) return 0;              /* already reported */
        if (g_seen_rip[i] == 0 && __sync_bool_compare_and_swap(&g_seen_rip[i], 0, rip)) break;
    }
    if (i == 8) return 0;
    if (__sync_add_and_fetch(&g_n_crash, 1) > 5) return 0;

    regs = (u64 *)(ctx + 0x78);                        /* rax..r15, Windows order */
    p = put_time(buf, 0);
    p = put_str(buf, p, "=== EXCEPTION (first-chance, may still be handled) code=");
    p = put_hex(buf, p, code, 8);
    p = put_str(buf, p, " at "); p = put_addr(buf, p, rip);
    nparams = *(u32 *)((u8 *)er + 0x18);
    if (code == 0xC0000005u && nparams >= 2) {
        u64 *info = (u64 *)((u8 *)er + 0x20);
        p = put_str(buf, p, info[0] == 0 ? " read " : info[0] == 1 ? " write " : " exec ");
        p = put_hex(buf, p, info[1], 16);
    }
    p = put_str(buf, p, " tid="); p = put_hex(buf, p, GetCurrentThreadId(), 4);
    buf[p++] = '\r'; buf[p++] = '\n'; write_log(buf, p);

    /* registers, 4 per line */
    for (i = 0; i < 16; i += 4) {
        p = put_str(buf, 0, "  ");
        for (k = i; k < i + 4; k++) {
            p = put_str(buf, p, REGN[k]); buf[p++] = '='; p = put_hex(buf, p, regs[k], 16); buf[p++] = ' ';
        }
        buf[p++] = '\r'; buf[p++] = '\n'; write_log(buf, p);
    }
    /* code bytes around rip */
    log_hexdump("code at rip-32", rip - 32, 64);
    /* memory around every register that points somewhere readable;
     * for odd values also show the 16-byte aligned neighbourhood */
    for (i = 0; i < 16; i++) {
        u64 v = regs[i], a = (v & ~0xFull) - 0x20;
        if (i == 4) continue;                          /* rsp: stack dumped below */
        if (!readable(a, 0x60)) continue;
        if (v >= (u64)g_base && v < (u64)g_base + 0x5000000) continue;   /* code/data of exe */
        log_hexdump(REGN[i], a, 0x60);
    }
    /* call stack (heuristic scan) */
    p = put_str(buf, 0, "  stack:");
    {
        u64 *q = (u64 *)regs[4], top; int n = 0;
        top = STACK_BASE();
        for (; (u64)(q + 1) <= top && n < 24 && q < (u64 *)regs[4] + 1024; q++)
            if (looks_like_ret(*q)) { p = put_str(buf, p, " "); p = put_addr(buf, p, *q); n++; }
    }
    buf[p++] = '\r'; buf[p++] = '\n'; write_log(buf, p);
    log_hexdump("stack", regs[4], 0x100);

    p = put_str(buf, 0, "  counters: frees="); p = put_dec(buf, p, (u64)g_n_frees, 1);
    p = put_str(buf, p, " repaired="); p = put_dec(buf, p, (u64)g_n_repair, 1);
    p = put_str(buf, p, " skipped="); p = put_dec(buf, p, (u64)g_n_skip, 1);
    p = put_str(buf, p, " game_checks="); p = put_dec(buf, p, (u64)g_n_game, 1);
    p = put_str(buf, p, " in_use_at_free="); p = put_dec(buf, p, (u64)g_n_inuse, 1);
    buf[p++] = '\r'; buf[p++] = '\n'; write_log(buf, p);
    dump_ring();
    p = put_str(buf, 0, "=== end of report\r\n"); write_log(buf, p);
    return 0;                                          /* EXCEPTION_CONTINUE_SEARCH */
}

static void heartbeat(void) {
    char buf[800]; int p = put_time(buf, 0);
    p = put_str(buf, p, "alive: frees="); p = put_dec(buf, p, (u64)g_n_frees, 1);
    p = put_str(buf, p, " quarantined="); p = put_dec(buf, p, (u64)g_q_used, 1);
    p = put_str(buf, p, " q_total="); p = put_dec(buf, p, (u64)g_q_in, 1);
    p = put_str(buf, p, " q_released="); p = put_dec(buf, p, (u64)g_q_out, 1);
    p = put_str(buf, p, " repaired="); p = put_dec(buf, p, (u64)g_n_repair, 1);
    p = put_str(buf, p, " skipped="); p = put_dec(buf, p, (u64)g_n_skip, 1);
    p = put_str(buf, p, " game_checks="); p = put_dec(buf, p, (u64)g_n_game, 1);
    p = put_str(buf, p, " | content_freed="); p = put_dec(buf, p, (u64)g_n_content, 1);
    p = put_str(buf, p, " in_use_at_free="); p = put_dec(buf, p, (u64)g_n_inuse, 1);
    p = put_str(buf, p, " late_decrements="); p = put_dec(buf, p, (u64)g_n_late_seen, 1);
    p = put_str(buf, p, " max_late_ms="); p = put_dec(buf, p, g_max_late_ms, 1);
    p = put_str(buf, p, " stuck="); p = put_dec(buf, p, (u64)g_n_stuck, 1);
    if (g_verbose) {
        p = put_str(buf, p, " releases="); p = put_dec(buf, p, (u64)g_n_release, 1);
        p = put_str(buf, p, " late_caught="); p = put_dec(buf, p, (u64)g_n_late_caught, 1);
        p = put_str(buf, p, " bad_releases="); p = put_dec(buf, p, (u64)g_n_rel_bad, 1);
        p = put_str(buf, p, " file_calls="); p = put_dec(buf, p, (u64)g_n_fcalls, 1);
        p = put_str(buf, p, " file_errors="); p = put_dec(buf, p, (u64)g_n_ffail, 1);
    }
    {
        int k; u64 tot = 0;
        for (k = 0; k < 8; k++) tot += (u64)g_n_question[k];
        p = put_str(buf, p, " | failed_saves="); p = put_dec(buf, p, tot, 1);
        p = put_str(buf, p, " fixed="); p = put_dec(buf, p, (u64)g_n_deferred_done, 1);
        p = put_str(buf, p, " gave_up="); p = put_dec(buf, p, (u64)g_n_gaveup, 1);
    }
    buf[p++] = '\r'; buf[p++] = '\n'; write_log(buf, p);
}


/* ------------------------------------------------------------------ */
/* Save-file trace (verbose mode)                                     */
/* ------------------------------------------------------------------ */
/* The game's kernel32 imports for file work are redirected (import table
 * only, no code patch) to wrappers that call the real function, then log
 * any call on the save folder (path containing "\AppData\Roaming\Sekiro\") and above all
 * every failure, with the Windows error code. The last error is restored
 * so the game sees exactly what it would have seen. */
typedef void *(WINAPI *pCreateFileW)(const WCHAR *, u32, u32, void *, u32, u32, void *);
typedef BOOL  (WINAPI *pWriteFile)(void *, const void *, u32, u32 *, void *);
typedef BOOL  (WINAPI *pH)(void *);
typedef BOOL  (WINAPI *pMoveFileExW)(const WCHAR *, const WCHAR *, u32);
typedef BOOL  (WINAPI *pMoveFileW)(const WCHAR *, const WCHAR *);
typedef BOOL  (WINAPI *pCopyFileW)(const WCHAR *, const WCHAR *, BOOL);
typedef BOOL  (WINAPI *pDeleteFileW)(const WCHAR *);
static pCreateFileW o_CreateFileW;  static pWriteFile o_WriteFile;
static pH o_FlushFileBuffers, o_SetEndOfFile, o_CloseHandle;
static pMoveFileExW o_MoveFileExW;  static pMoveFileW o_MoveFileW;
static pCopyFileW o_CopyFileW;      static pDeleteFileW o_DeleteFileW;


#define FT_N 32
static void *g_ft_h[FT_N];
static WCHAR g_ft_name[FT_N][64];
static volatile LONG g_ft_lock, g_ft_count;
static void ft_lock(void)   { while (__sync_lock_test_and_set(&g_ft_lock, 1)) { } }
static void ft_unlock(void) { __sync_lock_release(&g_ft_lock); }

static int is_save_path(const WCHAR *s) {
    static const char K[] = "\\appdata\\roaming\\sekiro\\";   /* the save folder only */
    int i, k;
    if (!s) return 0;
    for (i = 0; s[i]; i++) {
        for (k = 0; K[k]; k++) {
            WCHAR c = s[i + k];
            if (c >= 'A' && c <= 'Z') c = (WCHAR)(c + 32);
            if (c != (WCHAR)K[k]) break;
        }
        if (!K[k]) return 1;
    }
    return 0;
}
/* last 60 characters of a path, as ASCII */
static int put_wpath(char *b, int p, const WCHAR *s) {
    int n = 0, i;
    if (!s) return put_str(b, p, "(null)");
    while (s[n]) n++;
    i = n > 60 ? n - 60 : 0;
    if (i) p = put_str(b, p, "...");
    for (; i < n; i++) b[p++] = s[i] < 128 ? (char)s[i] : '?';
    return p;
}
static void ft_log(const char *op, const WCHAR *a, const WCHAR *b2, u64 x, int ok, u32 err) {
    char buf[400]; int p;
    if (!ok) __sync_add_and_fetch(&g_n_ffail, 1);
    if (!alog_budget()) return;
    p = put_time(buf, 0);
    p = put_str(buf, p, ok ? "file: " : "FILE ERROR: ");
    p = put_str(buf, p, op); buf[p++] = ' ';
    p = put_wpath(buf, p, a);
    if (b2) { p = put_str(buf, p, " -> "); p = put_wpath(buf, p, b2); }
    if (x != ~0ull) { p = put_str(buf, p, " arg=0x"); p = put_hex(buf, p, x, 16); }
    if (!ok) { p = put_str(buf, p, " error="); p = put_dec(buf, p, err, 1); }
    p = put_str(buf, p, " tid="); p = put_hex(buf, p, GetCurrentThreadId(), 4);
    buf[p++] = '\r'; buf[p++] = '\n';
    write_log(buf, p);
}
static const WCHAR *ft_find(void *h) {
    int i;
    for (i = 0; i < FT_N; i++) if (g_ft_h[i] == h && h) return g_ft_name[i];
    return 0;
}

static void *WINAPI w_CreateFileW(const WCHAR *f, u32 acc, u32 share, void *sa, u32 disp, u32 fl, void *t) {
    void *h = o_CreateFileW(f, acc, share, sa, disp, fl, t);
    if (is_save_path(f)) {
        u32 e = GetLastError();
        int ok = h != (void *)(long long)-1;
        __sync_add_and_fetch(&g_n_fcalls, 1);
        if (ok && (acc & 0x40000000u)) {                 /* opened for writing: track the handle */
            int i, k, n = 0, from;
            while (f[n]) n++;
            from = n > 63 ? n - 63 : 0;                  /* keep the last 63 characters */
            ft_lock();
            for (i = 0; i < FT_N && g_ft_h[i]; i++) { }
            if (i < FT_N) {
                g_ft_h[i] = h;
                for (k = 0; from + k < n; k++) g_ft_name[i][k] = f[from + k];
                g_ft_name[i][k] = 0;
                g_ft_count++;
            }
            ft_unlock();
        }
        if (!ok || g_verbose) ft_log("CreateFileW", f, 0, ((u64)acc << 32) | (disp << 8) | (share & 0xFF), ok, e);
        SetLastError(e);
    }
    return h;
}
static BOOL WINAPI w_WriteFile(void *h, const void *b, u32 n, u32 *w, void *ov) {
    BOOL r = o_WriteFile(h, b, n, w, ov);
    if (!r) {
        u32 e = GetLastError();
        const WCHAR *nm;
        ft_lock(); nm = ft_find(h); ft_unlock();
        if (nm && e != 997 /* ERROR_IO_PENDING */) ft_log("WriteFile", nm, 0, n, 0, e);
        SetLastError(e);
    }
    return r;
}
static BOOL WINAPI w_FlushFileBuffers(void *h) {
    BOOL r = o_FlushFileBuffers(h);
    if (!r) { u32 e = GetLastError(); const WCHAR *nm; ft_lock(); nm = ft_find(h); ft_unlock();
              if (nm) ft_log("FlushFileBuffers", nm, 0, ~0ull, 0, e); SetLastError(e); }
    return r;
}
static BOOL WINAPI w_SetEndOfFile(void *h) {
    BOOL r = o_SetEndOfFile(h);
    if (!r) { u32 e = GetLastError(); const WCHAR *nm; ft_lock(); nm = ft_find(h); ft_unlock();
              if (nm) ft_log("SetEndOfFile", nm, 0, ~0ull, 0, e); SetLastError(e); }
    return r;
}
static BOOL WINAPI w_CloseHandle(void *h) {
    int i;
    if (g_ft_count) {                                    /* called very often: cheap when nothing is tracked */
        ft_lock();
        for (i = 0; i < FT_N; i++) if (g_ft_h[i] == h && h) { g_ft_h[i] = 0; g_ft_count--; break; }
        ft_unlock();
    }
    return o_CloseHandle(h);
}
#define FT_PATH2(name, call, a, b2, x)                                       \
    {   BOOL r = call;                                                      \
        if (is_save_path(a) || is_save_path(b2)) {                          \
            u32 e = GetLastError();                                         \
            __sync_add_and_fetch(&g_n_fcalls, 1);                           \
            if (!r || g_verbose) ft_log(name, a, b2, x, r != 0, e);         \
            SetLastError(e);                                                \
        }                                                                   \
        return r; }
static BOOL WINAPI w_MoveFileExW(const WCHAR *a, const WCHAR *b, u32 fl) FT_PATH2("MoveFileExW", o_MoveFileExW(a, b, fl), a, b, fl)
static BOOL WINAPI w_MoveFileW(const WCHAR *a, const WCHAR *b) FT_PATH2("MoveFileW", o_MoveFileW(a, b), a, b, ~0ull)
static BOOL WINAPI w_CopyFileW(const WCHAR *a, const WCHAR *b, BOOL fe) FT_PATH2("CopyFileW", o_CopyFileW(a, b, fe), a, b, (u64)fe)
static BOOL WINAPI w_DeleteFileW(const WCHAR *a) FT_PATH2("DeleteFileW", o_DeleteFileW(a), a, (const WCHAR *)0, ~0ull)

/* Slot of one kernel32 import of a loaded module. */
static void **iat_slot_in(u8 *mb, const char *fn) {
    const u8 *nt = mb + *(const u32 *)(mb + 0x3C);
    u32 rva = *(const u32 *)(nt + 0x18 + 0x78);
    const u32 *d;
    if (!rva) return 0;
    for (d = (const u32 *)(mb + rva); d[3]; d += 5) {
        const char *dll = (const char *)(mb + d[3]);
        const char *K = "kernel32.dll"; int k;
        u64 *oft, *ft;
        for (k = 0; K[k]; k++) { char c = dll[k]; if (c >= 'A' && c <= 'Z') c += 32; if (c != K[k]) break; }
        if (K[k] || dll[k]) continue;
        if (!d[0]) return 0;
        oft = (u64 *)(mb + d[0]); ft = (u64 *)(mb + d[4]);
        for (k = 0; oft[k]; k++) {
            const char *nm; int j;
            if (oft[k] >> 63) continue;                   /* by ordinal */
            nm = (const char *)(mb + (u32)oft[k] + 2);
            for (j = 0; fn[j] && nm[j] == fn[j]; j++) { }
            if (!fn[j] && !nm[j]) return (void **)&ft[k];
        }
    }
    return 0;
}
static void **iat_slot(const char *fn) { return iat_slot_in(g_base, fn); }
typedef struct { const char *name; void *wrapper; void **orig; void **slot; } IatHook;
static IatHook g_iat[] = {
    {"CreateFileW",      (void *)w_CreateFileW,      (void **)&o_CreateFileW,      0},
    {"WriteFile",        (void *)w_WriteFile,        (void **)&o_WriteFile,        0},
    {"FlushFileBuffers", (void *)w_FlushFileBuffers, (void **)&o_FlushFileBuffers, 0},
    {"SetEndOfFile",     (void *)w_SetEndOfFile,     (void **)&o_SetEndOfFile,     0},
    {"CloseHandle",      (void *)w_CloseHandle,      (void **)&o_CloseHandle,      0},
    {"MoveFileExW",      (void *)w_MoveFileExW,      (void **)&o_MoveFileExW,      0},
    {"MoveFileW",        (void *)w_MoveFileW,        (void **)&o_MoveFileW,        0},
    {"CopyFileW",        (void *)w_CopyFileW,        (void **)&o_CopyFileW,        0},
    {"DeleteFileW",      (void *)w_DeleteFileW,      (void **)&o_DeleteFileW,      0},
};
#define N_IAT ((int)(sizeof g_iat / sizeof g_iat[0]))
static int iat_set(void **slot, void *v) {
    u32 old, tmp;
    if (!VirtualProtect(slot, 8, 0x04, &old)) return 0;
    *(void *volatile *)slot = v;
    VirtualProtect(slot, 8, old, &tmp);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Compatibility: SekiroFPSUnlockAndMoreNative + SekiroTSR (DLSS)      */
/* ------------------------------------------------------------------ */
/* The FPS mod (loaded as d3dcompiler_43.dll from the game folder)
 * creates a throwaway D3D11 device and swap chain a few seconds after
 * start-up, only to read DXGI function addresses. ReShade reports that
 * device to its add-ons; SekiroTSR then re-initialises its renderer and
 * DLSS on it, and is left on a destroyed device when the FPS mod releases
 * it 0.25 s later: the 3D picture stays black. The FPS mod finds
 * D3D11CreateDeviceAndSwapChain through GetProcAddress, so its
 * GetProcAddress import is redirected here and that one function is
 * answered with a stub that refuses to create the throwaway device. */
typedef void *(WINAPI *pGetProcAddress)(void *, const char *);
static pGetProcAddress o_fps_GetProcAddress;
static volatile LONG g_n_fps_blocked;

static long WINAPI fps_no_dummy_device(void *adapter, u32 type, void *sw, u32 flags, const void *levels,
                                       u32 nlevels, u32 sdk, const void *desc, void **swap, void **dev,
                                       u32 *level, void **ctx) {
    (void)adapter; (void)type; (void)sw; (void)flags; (void)levels; (void)nlevels; (void)sdk; (void)desc;
    if (swap) *swap = 0;
    if (dev) *dev = 0;
    if (ctx) *ctx = 0;
    if (level) *level = 0;
    if (__sync_add_and_fetch(&g_n_fps_blocked, 1) <= 5)
        log_msg("compat: FPS mod's throwaway D3D11 device refused (keeps SekiroTSR's DLSS on the game's device)");
    return (long)0x80004005;                     /* E_FAIL */
}
static void *WINAPI w_fps_GetProcAddress(void *mod, const char *name) {
    if ((u64)name > 0xFFFF) {
        static const char K[] = "D3D11CreateDeviceAndSwapChain";
        int i;
        for (i = 0; K[i] && name[i] == K[i]; i++) { }
        if (!K[i] && !name[i]) return (void *)fps_no_dummy_device;
    }
    return o_fps_GetProcAddress(mod, name);
}
/* Installed from DllMain (all of the game's imports are mapped by then) and
 * re-checked by the worker. Only for a d3dcompiler_43.dll outside System32. */
static int fps_compat_install(void) {
    u8 *m = (u8 *)GetModuleHandleW(L"d3dcompiler_43.dll");
    WCHAR path[600]; u32 n, i, sys = 0;
    void **slot;
    if (!m) return 0;
    n = GetModuleFileNameW(m, path, 590);
    for (i = 0; i + 8 < n; i++) {                /* "\System32\" or "\SysWOW64\" means the real compiler */
        WCHAR c0 = path[i + 1] | 32, c1 = path[i + 2] | 32, c2 = path[i + 3] | 32;
        if (path[i] == '\\' && c0 == 's' && c1 == 'y' && c2 == 's') sys = 1;
    }
    if (sys) return 0;
    slot = iat_slot_in(m, "GetProcAddress");
    if (!slot || *slot == (void *)w_fps_GetProcAddress) return slot != 0;
    o_fps_GetProcAddress = (pGetProcAddress)*slot;
    if (!iat_set(slot, (void *)w_fps_GetProcAddress)) return 0;
    log_msg("compat: FPS mod (d3dcompiler_43.dll in the game folder) found, its throwaway D3D11 device will be refused");
    return 1;
}
static void file_trace_install(void) {
    int i, n = 0;
    char buf[200]; int p;
    for (i = 0; i < N_IAT; i++) {
        void **s = iat_slot(g_iat[i].name);
        if (!s || !*s) continue;
        *g_iat[i].orig = *s;                             /* original must be set before the slot */
        if (iat_set(s, g_iat[i].wrapper)) { g_iat[i].slot = s; n++; }
    }
    p = put_time(buf, 0);
    p = put_str(buf, p, "verbose: save-file trace on "); p = put_dec(buf, p, (u64)n, 1);
    p = put_str(buf, p, " of "); p = put_dec(buf, p, (u64)N_IAT, 1); p = put_str(buf, p, " file functions\r\n");
    write_log(buf, p);
}
/* watchdog: put a wrapper back if the slot was overwritten */
static void file_trace_check(void) {
    int i;
    for (i = 0; i < N_IAT; i++)
        if (g_iat[i].slot && *g_iat[i].slot != g_iat[i].wrapper) {
            *g_iat[i].orig = *g_iat[i].slot;
            iat_set(g_iat[i].slot, g_iat[i].wrapper);
            log_msg("verbose: an import slot was overwritten, save-file trace re-applied");
        }
}


/* ------------------------------------------------------------------ */
/* Patching                                                           */
/* ------------------------------------------------------------------ */
typedef struct { u32 rva; int len; const u8 *orig; u8 patch[32]; const char *name; } Patch;
static Patch g_p[6];
static int   g_np;

static int eq(const u8 *a, const u8 *b, int n) { int i; for (i = 0; i < n; i++) if (a[i] != b[i]) return 0; return 1; }

static void make_jump(Patch *pt, u32 rva, int len, const u8 *orig, void (*target)(void), const char *name) {
    u64 t = (u64)target; int i;
    pt->rva = rva; pt->len = len; pt->orig = orig; pt->name = name;
    pt->patch[0] = 0x48; pt->patch[1] = 0xB8;            /* mov rax, imm64 */
    for (i = 0; i < 8; i++) pt->patch[2 + i] = (u8)(t >> (8 * i));
    pt->patch[10] = 0xFF; pt->patch[11] = 0xE0;          /* jmp rax        */
    for (i = 12; i < len; i++) pt->patch[i] = 0xCC;
}
/* jmp qword ptr [rip+0] ; dq target : 14 bytes, leaves every register intact
 * (used where rax is live, e.g. the poller's status) */
static void make_absjump(Patch *pt, u32 rva, int len, const u8 *orig, void (*target)(void), const char *name) {
    u64 t = (u64)target; int i;
    pt->rva = rva; pt->len = len; pt->orig = orig; pt->name = name;
    pt->patch[0] = 0xFF; pt->patch[1] = 0x25;
    pt->patch[2] = pt->patch[3] = pt->patch[4] = pt->patch[5] = 0;
    for (i = 0; i < 8; i++) pt->patch[6 + i] = (u8)(t >> (8 * i));
    for (i = 14; i < len; i++) pt->patch[i] = 0xCC;
}
static int write_code(u8 *dst, const u8 *src, int n) {
    u32 old, tmp; int i;
    if (!VirtualProtect(dst, (u64)n, 0x40, &old)) return 0;
    for (i = 0; i < n; i++) dst[i] = src[i];
    VirtualProtect(dst, (u64)n, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), dst, (u64)n);
    return 1;
}
/* 2 = already in place, 1 = applied now, 0 = write failed, -1 = unknown bytes */
static int apply(Patch *pt) {
    u8 *s = g_base + pt->rva;
    if (eq(s, pt->patch, pt->len)) return 2;
    if (!eq(s, pt->orig, pt->len)) return -1;
    return write_code(s, pt->patch, pt->len) ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Diagnostic: undo other mods' patches (sekiro_crashfix_unpatch.txt)  */
/* ------------------------------------------------------------------ */
/* Each line of the file: "[module.dll!]<RVA hex> <length decimal>", '#'
 * starts a comment. Without a module the RVA is in sekiro.exe. The
 * original bytes are saved as soon as the game's code is decrypted, before
 * the other mods start patching; afterwards a thread puts them back
 * whenever they change (every 10 ms for 3 minutes, then every second).
 * Used to find which patch of another mod causes a problem. */
#define UP_N 64
static u32 g_up_rva[UP_N];
static int g_up_len[UP_N], g_up_hits[UP_N], g_up_n;
static u8  g_up_orig[UP_N][32];
static u8 *g_up_addr[UP_N];
static char g_up_mod[UP_N][32];
static WCHAR g_up_path[600];

static int hexdig(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static void unpatch_load(void) {
    static char buf[8192];
    u32 got = 0; int i = 0;
    HANDLE h = CreateFileW(g_up_path, 0x80000000u /*GENERIC_READ*/, 1, 0, 3 /*OPEN_EXISTING*/, 0x80, 0);
    if (h == (HANDLE)(long long)-1) return;
    ReadFile(h, buf, sizeof buf - 1, &got, 0);
    CloseHandle(h);
    buf[got] = 0;
    while (buf[i] && g_up_n < UP_N) {
        u32 rva = 0; int len = 0, d, any = 0, m = 0, j;
        char mod[32];
        while (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' || buf[i] == '\n') i++;
        if (buf[i] == '#') { while (buf[i] && buf[i] != '\n') i++; continue; }
        for (j = i; buf[j] && buf[j] != '!' && buf[j] != ' ' && buf[j] != '\n' && j - i < 31; j++) { }
        if (buf[j] == '!') {                     /* module name */
            for (; i < j; i++) mod[m++] = buf[i];
            i++;
        }
        mod[m] = 0;
        if (buf[i] == '+') i++;
        while ((d = hexdig(buf[i])) >= 0) { rva = rva * 16 + (u32)d; i++; any = 1; }
        while (buf[i] == ' ' || buf[i] == '\t') i++;
        while (buf[i] >= '0' && buf[i] <= '9') { len = len * 10 + (buf[i] - '0'); i++; }
        while (buf[i] && buf[i] != '\n') i++;
        if (any && len > 0 && len <= 32 && rva >= 0x1000 && (m || rva < 0x291D000)) {
            g_up_rva[g_up_n] = rva; g_up_len[g_up_n] = len;
            for (j = 0; j <= m; j++) g_up_mod[g_up_n][j] = mod[j];
            g_up_n++;
        }
    }
}
static void unpatch_save(void) {
    int k, j;
    for (k = 0; k < g_up_n; k++) {
        u8 *base = g_base;
        if (g_up_mod[k][0]) {
            WCHAR w[32];
            for (j = 0; g_up_mod[k][j]; j++) w[j] = (WCHAR)g_up_mod[k][j];
            w[j] = 0;
            base = (u8 *)GetModuleHandleW(w);
        }
        g_up_addr[k] = base ? base + g_up_rva[k] : 0;
        if (g_up_addr[k])
            for (j = 0; j < g_up_len[k]; j++) g_up_orig[k][j] = g_up_addr[k][j];
        {
            char buf[160]; int p = put_time(buf, 0);
            p = put_str(buf, p, "unpatch: "); p = put_str(buf, p, g_up_mod[k][0] ? g_up_mod[k] : "sekiro.exe");
            p = put_str(buf, p, "+"); p = put_hex(buf, p, g_up_rva[k], 7);
            if (!g_up_addr[k]) p = put_str(buf, p, " module NOT loaded, ignored");
            else if (g_up_mod[k][0]) { p = put_str(buf, p, " at "); p = put_hex(buf, p, (u64)g_up_addr[k], 12); }
            buf[p++] = '\r'; buf[p++] = '\n';
            if (g_up_mod[k][0] || !g_up_addr[k]) write_log(buf, p);
        }
    }
}
static u32 WINAPI unpatch_thread(void *arg) {
    int k, n;
    (void)arg;
    for (n = 0; ; n++) {
        for (k = 0; k < g_up_n; k++) {
            u8 *s = g_up_addr[k];
            if (s && !eq(s, g_up_orig[k], g_up_len[k])) {
                if (g_up_hits[k]++ < 3) {
                    char buf[200]; int p = put_time(buf, 0), j;
                    p = put_str(buf, p, "unpatch: restored ");
                    p = put_str(buf, p, g_up_mod[k][0] ? g_up_mod[k] : "sekiro");
                    p = put_str(buf, p, "+"); p = put_hex(buf, p, g_up_rva[k], 7);
                    p = put_str(buf, p, ", other mod had written");
                    for (j = 0; j < g_up_len[k] && j < 16; j++) { buf[p++] = ' '; p = put_hex(buf, p, s[j], 2); }
                    buf[p++] = '\r'; buf[p++] = '\n'; write_log(buf, p);
                }
                write_code(s, g_up_orig[k], g_up_len[k]);
            }
        }
        Sleep(n < 18000 ? 10 : 1000);
    }
    return 0;
}

static void parse_sections(void) {
    const u8 *nt = g_base + *(const u32 *)(g_base + 0x3C);
    u16 nsec = *(const u16 *)(nt + 6), optsz = *(const u16 *)(nt + 0x14), k;
    const u8 *sec = nt + 0x18 + optsz;
    for (k = 0; k < nsec && g_nx < 16; k++, sec += 40) {
        u32 vsize = *(const u32 *)(sec + 8), va = *(const u32 *)(sec + 12);
        if (*(const u32 *)(sec + 36) & 0x20000000u) {
            g_xlo[g_nx] = (u64)g_base + va; g_xhi[g_nx] = (u64)g_base + va + vsize; g_nx++;
        }
    }
}

static u32 WINAPI worker(void *arg) {
    int i, k, warned = 0;
    (void)arg;
    /* The game's code is decrypted after DLLs load: wait for it. */
    for (i = 0; ; i++) {
        if (eq(g_base + RVA_FREE, ORIG_FREE, 14) && eq(g_base + RVA_FREE + 14, ORIG_FREE_TAIL, 5)) break;
        if (i == 1200) {
            log_bytes("ERROR: game code never found, fix NOT applied. Bytes:", g_base + RVA_FREE, 14);
            return 0;
        }
        Sleep(500);
    }
    fps_compat_install();                        /* in case the FPS mod was not mapped at DllMain time */
    if (g_up_n) {                                /* diagnostic: undo other mods' patches */
        char buf[120]; int p = put_time(buf, 0);
        unpatch_save();
        p = put_str(buf, p, "unpatch: watching "); p = put_dec(buf, p, (u64)g_up_n, 1);
        p = put_str(buf, p, " code ranges from sekiro_crashfix_unpatch.txt\r\n");
        write_log(buf, p);
        CreateThread(0, 0, unpatch_thread, 0, 0, 0);
    }
    g_free_cont = (u64)g_base + RVA_FREE_CONT;
    make_jump(&g_p[0], RVA_SITE_A, 27, ORIG_A, err_stub_a, "site A");
    make_jump(&g_p[1], RVA_SITE_B, 27, ORIG_B, err_stub_b, "site B");
    make_jump(&g_p[2], RVA_FREE,   14, ORIG_FREE, free_hook, "free hook");
    for (k = 0; k < 3; k++) {
        int r = apply(&g_p[k]);
        if (r <= 0) {
            char buf[120]; int p = put_time(buf, 0);
            p = put_str(buf, p, "ERROR: could not apply "); p = put_str(buf, p, g_p[k].name);
            buf[p++] = '\r'; buf[p++] = '\n'; write_log(buf, p);
            return 0;
        }
    }
    g_np = 3;
    /* analysis / experiment hooks: if one of these fails, the fix itself still works */
    if (g_verbose) {
        make_jump(&g_p[g_np], RVA_RELEASE, 16, ORIG_REL, release_hook, "release hook");
        if (apply(&g_p[g_np]) > 0) { g_np++; log_msg("verbose: release hook applied at sekiro+1CBD7C0"); }
        else log_bytes("WARNING: release hook NOT applied (verbose analysis limited). Bytes:", g_base + RVA_RELEASE, 16);
    }
    if (g_verbose || g_logicfix) {
        g_cleanup_cont = (u64)g_base + RVA_CLEANUP_CONT;
        g_job_status = (u32 (*)(u64))(g_base + RVA_JOB_STATUS);
        g_job_lookup = (u64 (*)(u64, int))(g_base + RVA_JOB_LOOKUP);
        g_job_unlock = (void (*)(u64, int))(g_base + RVA_JOB_UNLOCK);
        make_jump(&g_p[g_np], RVA_CLEANUP, 12, ORIG_CLEANUP, cleanup_hook, "cleanup hook");
        if (eq(g_base + RVA_CLEANUP + 12, ORIG_CLEANUP_TAIL, 3) && apply(&g_p[g_np]) > 0) {
            g_np++; log_msg("cleanup hook applied at sekiro+097D950 (exact job status)");
        } else {
            g_job_status = 0;
            log_bytes("WARNING: cleanup hook NOT applied (no exact job status). Bytes:", g_base + RVA_CLEANUP, 15);
        }
        g_answer_fn = (u64)g_base + RVA_ANSWER;
        g_q_cleanup = (u64)g_base + RVA_Q_CLEANUP;
        g_q_keep    = (u64)g_base + RVA_Q_KEEP;
        make_absjump(&g_p[g_np], RVA_Q_BRANCH, 16, ORIG_QBRANCH, question_hook, "question hook");
        if (apply(&g_p[g_np]) > 0) {
            g_np++;
            log_msg("fix applied at sekiro+097CCD0: failed saves are cleaned up after their job ends");
        } else {
            log_bytes("WARNING: fix at sekiro+097CCD0 NOT applied (the quarantine still prevents the crash). Bytes:",
                      g_base + RVA_Q_BRANCH, 16);
        }
    }
    if (g_verbose) file_trace_install();
    {
        char buf[120]; int p = put_time(buf, 0);
        p = put_str(buf, p, "sekiro_crashfix " SCF_VERSION " active (applied after ");
        p = put_dec(buf, p, (u64)i / 2, 1);
        p = put_str(buf, p, " s)\r\n");
        write_log(buf, p);
    }
    heartbeat();
    for (i = 1; ; i++) {
        Sleep(5000);
        if (i % (g_verbose ? 12 : 120) == 0) heartbeat();   /* every 1 min (verbose) / 10 min */
        if (g_verbose) file_trace_check();
        for (k = 0; k < g_np; k++) {
            int r = apply(&g_p[k]);
            if (r == 1) log_msg("patch was reverted by the game, re-applied");
            if (r < 0 && !warned) { log_msg("WARNING: patched bytes changed by something else"); warned = 1; }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* dinput8 proxy                                                      */
/* ------------------------------------------------------------------ */
static void *g_real;
static void *real_proc(const char *name) {
    if (!g_real) {
        WCHAR path[600]; u32 n = GetSystemDirectoryW(path, 560);
        const WCHAR *f = L"\\dinput8.dll"; int i = 0;
        while (f[i]) { path[n + i] = f[i]; i++; } path[n + i] = 0;
        g_real = LoadLibraryW(path);
        if (!g_real) return 0;
    }
    return GetProcAddress(g_real, name);
}
typedef long (WINAPI *fn5)(void *, u32, const void *, void **, void *);
typedef long (WINAPI *fn3)(const void *, const void *, void **);
typedef long (WINAPI *fn0)(void);
typedef void *(WINAPI *fnp)(void);

__declspec(dllexport) long WINAPI DirectInput8Create(void *h, u32 v, const void *iid, void **out, void *u) {
    fn5 f = (fn5)real_proc("DirectInput8Create"); return f ? f(h, v, iid, out, u) : (long)0x80004005;
}
__declspec(dllexport) long WINAPI DllGetClassObject(const void *a, const void *b, void **c) {
    fn3 f = (fn3)real_proc("DllGetClassObject"); return f ? f(a, b, c) : (long)0x80004005;
}
__declspec(dllexport) long WINAPI DllCanUnloadNow(void) {
    fn0 f = (fn0)real_proc("DllCanUnloadNow"); return f ? f() : 1;
}
__declspec(dllexport) long WINAPI DllRegisterServer(void) {
    fn0 f = (fn0)real_proc("DllRegisterServer"); return f ? f() : (long)0x80004005;
}
__declspec(dllexport) long WINAPI DllUnregisterServer(void) {
    fn0 f = (fn0)real_proc("DllUnregisterServer"); return f ? f() : (long)0x80004005;
}
__declspec(dllexport) void *WINAPI GetdfDIJoystick(void) {
    fnp f = (fnp)real_proc("GetdfDIJoystick"); return f ? f() : 0;
}

/* Replace the file name at the end of g_logpath-like path `dir` (which
 * ends with a backslash at index `slash`) and store it in `out`. */
static void path_in_game_dir(WCHAR *out, u32 slash, const WCHAR *name) {
    u32 i;
    for (i = 0; i < slash; i++) out[i] = g_logpath[i];
    for (i = 0; name[i]; i++) out[slash + i] = name[i];
    out[slash + i] = 0;
}

BOOL WINAPI DllMain(void *inst, u32 reason, void *res) {
    (void)res;
    if (reason == 1) {
        u32 n, i, slash = 0;
        WCHAR flag[600];
        DisableThreadLibraryCalls(inst);
        g_base = (u8 *)GetModuleHandleW(0);
        n = GetModuleFileNameW(0, g_logpath, 560);
        for (i = 0; i < n; i++) if (g_logpath[i] == '\\') slash = i + 1;
        path_in_game_dir(flag, slash, L"sekiro_crashfix_verbose.txt");
        g_verbose = GetFileAttributesW(flag) != 0xFFFFFFFFu;
        g_logicfix = 1;                          /* the fix: always on (quarantine stays as a safety net) */
        path_in_game_dir(g_up_path, slash, L"sekiro_crashfix_unpatch.txt");
        unpatch_load();
        path_in_game_dir(g_logpath, slash, L"sekiro_crashfix.log");
        log_msg(g_verbose ? "loading sekiro_crashfix " SCF_VERSION " (verbose)"
                          : "loading sekiro_crashfix " SCF_VERSION);
        parse_sections();
        fps_compat_install();
        AddVectoredExceptionHandler(1, crash_veh);
        CreateThread(0, 0, worker, 0, 0, 0);
    }
    return 1;
}
