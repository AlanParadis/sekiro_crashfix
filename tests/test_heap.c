/*
 * Unit tests for the heap validation, quarantine and analysis logic of
 * sekiro_crashfix, run on a simulated copy of the game's heap layout.
 *   Linux / WSL / macOS:  ./tests/run_tests.sh
 *   Windows (LLVM):       tests\run_tests.bat
 *
 * Block layout reproduced here (see docs/TECHNICAL.md):
 *   [B+0] previous block pointer (only meaningful while the previous block is free)
 *   [B+8] next block pointer | bit0 (in use) | bit1 (previous in use)
 */
#define __declspec(x)
#define __stdcall
#define STACK_BASE() 0ull

/* Rename the Windows API so the stubs below never collide with the real
 * kernel32 that the C runtime links on Windows. */
#define GetSystemDirectoryW stub_GetSystemDirectoryW
#define LoadLibraryW stub_LoadLibraryW
#define GetProcAddress stub_GetProcAddress
#define GetModuleHandleW stub_GetModuleHandleW
#define GetModuleFileNameW stub_GetModuleFileNameW
#define CreateFileW stub_CreateFileW
#define WriteFile stub_WriteFile
#define CloseHandle stub_CloseHandle
#define GetLocalTime stub_GetLocalTime
#define DisableThreadLibraryCalls stub_DisableThreadLibraryCalls
#define VirtualProtect stub_VirtualProtect
#define FlushInstructionCache stub_FlushInstructionCache
#define GetCurrentProcess stub_GetCurrentProcess
#define GetCurrentThreadId stub_GetCurrentThreadId
#define CreateThread stub_CreateThread
#define Sleep stub_Sleep
#define GetTickCount64 stub_GetTickCount64
#define VirtualQuery stub_VirtualQuery
#define AddVectoredExceptionHandler stub_AddVectoredExceptionHandler
#define GetFileAttributesW stub_GetFileAttributesW
#define GetLastError stub_GetLastError
#define ReadFile stub_ReadFile
#define SetLastError stub_SetLastError

#include "../src/sekiro_crashfix.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <malloc.h>
#define aligned16(n) _aligned_malloc((n), 16)
#else
#define aligned16(n) aligned_alloc(16, (n))
#endif

/* ---- Windows API stubs ---- */
static u64 fake_now = 1000;
u32 GetSystemDirectoryW(WCHAR *a, u32 b) { return 0; }
void *LoadLibraryW(const WCHAR *a) { return 0; }
void *GetProcAddress(void *a, const char *b) { return 0; }
void *GetModuleHandleW(const WCHAR *a) { return 0; }
u32 GetModuleFileNameW(void *a, WCHAR *b, u32 c) { return 0; }
HANDLE CreateFileW(const WCHAR *a, u32 b, u32 c, void *d, u32 e, u32 f, HANDLE g) { return (HANDLE)1; }
BOOL WriteFile(HANDLE h, const void *b, u32 n, u32 *w, void *o) { fwrite(b, 1, n, stdout); return 1; }
BOOL CloseHandle(HANDLE h) { return 1; }
void GetLocalTime(SYSTEMTIME *t) { memset(t, 0, sizeof *t); }
BOOL DisableThreadLibraryCalls(void *a) { return 1; }
BOOL VirtualProtect(void *a, u64 b, u32 c, u32 *d) { return 1; }
BOOL FlushInstructionCache(HANDLE a, const void *b, u64 c) { return 1; }
HANDLE GetCurrentProcess(void) { return 0; }
u32 GetCurrentThreadId(void) { return 1; }
HANDLE CreateThread(void *a, u64 b, u32 (*c)(void *), void *d, u32 e, u32 *f) { return 0; }
void Sleep(u32 a) {}
u64 GetTickCount64(void) { return fake_now; }
u64 VirtualQuery(const void *a, void *b, u64 c) { return 0; }
void *AddVectoredExceptionHandler(u32 a, LONG (*f)(void *)) { return 0; }
u32 GetFileAttributesW(const WCHAR *a) { return 0xFFFFFFFFu; }
static u32 fake_last_error;
u32 GetLastError(void) { return fake_last_error; }
BOOL ReadFile(HANDLE h, void *b, u32 n, u32 *r, void *o) { *r = 0; return 0; }
void SetLastError(u32 e) { fake_last_error = e; }

/* ---- helpers ---- */
static int failures;
#define CHECK(cond, what) do { \
    if (cond) printf("  ok    %s\n", what); \
    else { printf("  FAIL  %s\n", what); failures++; } } while (0)

static u64 W(u64 a, u64 v) { *(u64 *)a = v; return v; }
static u64 R64(u64 a) { return *(u64 *)a; }
static void W32(u64 a, u32 v) { *(u32 *)a = v; }
static u32 R32(u64 a) { return *(u32 *)a; }
static u64 fake_stack[64];
static u64 heap_obj[16];        /* fake heap object: +0x28 lo, +0x30 hi */
static u64 mem;

static int real_frees; static u64 last_real;
static void stub_real_free(u64 heap, u64 ptr) {
    validate_free_nq(heap, ptr, fake_stack);
    real_frees++; last_real = ptr;
}

static void new_heap(int as_main_heap) {
    memset((void *)mem, 0, 0x4000);
    memset(heap_obj, 0, sizeof heap_obj);
    heap_obj[5] = mem + 0x10;           /* lo */
    heap_obj[6] = mem + 0x3000;         /* hi */
    /* make this fake heap the "main heap" (quarantine on) or not */
    g_base = as_main_heap ? (u8 *)((u64)heap_obj - RVA_MAIN_HEAP) : (u8 *)0x10000000;
    g_free_direct = stub_real_free;
    real_frees = 0; last_real = 0;
    memset(g_q, 0, sizeof g_q); g_q_used = 0; g_q_last_scan = 0;
}

/* X used | V used (0x260 = victim size) | Y used | end */
static u64 X, V, Y, E;
static void victim_heap(void) {
    new_heap(1);
    X = mem; V = mem + 0x100; Y = V + VICTIM_BLOCK; E = Y + 0x200;
    W(X + 8, V | 3); W(V + 8, Y | 3); W(Y + 8, E | 3); W(E + 8, (E + 0x100) | 3);
}
static void make_content(u64 blk, u32 counter) {
    W(blk + 0x10, (u64)g_base + RVA_CONTENT_VT);       /* vtable at the user pointer */
    W32(blk + 0x10 + CNT_OFF, counter);                /* counter = last field = [next+0] */
}
static u32 fake_status(u64 handle) { return 0x11; }
/* fake job lookup: one session, with step result 6 and mode 0 */
static u64 fake_session[0x40];
static int lookups, unlocks;
static u64 fake_lookup(u64 mgr, int id) { lookups++; return id == 7 ? (u64)fake_session : 0; }
static void fake_unlock(u64 mgr, int id) { unlocks++; }
/* a free of some other block, which is what triggers the quarantine scan */
static void tick(u64 ms) { fake_now += ms; validate_free((u64)heap_obj, X + 0x10, fake_stack); }

int main(void) {
    u64 P, B, N;
    setvbuf(stdout, 0, _IONBF, 0);
    mem = (u64)aligned16(0x4000);

    printf("validation (non-quarantined heap)\n");
    new_heap(0);
    /* X used | P free | B used | N used | end */
    X = mem; P = mem + 0x100; B = mem + 0x360; N = mem + 0x500; E = mem + 0x600;
    W(X + 8, P | 3); W(P + 8, B | 2); W(B, P); W(B + 8, N | 1); W(N + 8, E | 3); W(E + 8, (E + 0x100) | 3);

    CHECK(validate_free((u64)heap_obj, B + 0x10, fake_stack) == 1 && R64(B) == P,
          "consistent heap: free allowed, nothing changed");

    W(B, P - 1);    /* exactly the corruption seen in the crash dumps */
    CHECK(validate_free((u64)heap_obj, B + 0x10, fake_stack) == 1 && R64(B) == P,
          "prev pointer = P-1: repaired to P, free allowed");

    W(B, 0x1234567);
    CHECK(validate_free((u64)heap_obj, B + 0x10, fake_stack) == 0,
          "garbage prev pointer: free skipped");
    W(B, P);

    W(B + 8, N | 0);
    CHECK(validate_free((u64)heap_obj, B + 0x10, fake_stack) == 0,
          "block already free (double free): free skipped");
    W(B + 8, N | 1);

    W(N + 8, E | 1);
    CHECK(validate_free((u64)heap_obj, B + 0x10, fake_stack) == 0,
          "next block thinks we are free: free skipped");
    W(N + 8, E | 3);

    W(B + 8, N | 3); W(B, 0xdeadbeef);
    CHECK(validate_free((u64)heap_obj, B + 0x10, fake_stack) == 1,
          "previous block in use: stale prev field ignored, free allowed");

    printf("quarantine, other 0x260 blocks (fixed delay, as in 1.0)\n");
    victim_heap();
    fake_now = 1000;
    CHECK(validate_free((u64)heap_obj, V + 0x10, fake_stack) == 0 && R64(V + 8) == (Y | 3),
          "0x260 block: quarantined, its block left untouched");
    W(Y, R64(Y) - 1);   /* a late decrement: lands in the dead object */
    CHECK(validate_free((u64)heap_obj, X + 0x10, fake_stack) == 1 && real_frees == 0,
          "other block freed right after: quarantined block kept");
    fake_now += Q_MS - 1;
    CHECK(validate_free((u64)heap_obj, Y + 0x10, fake_stack) == 1 && real_frees == 0,
          "just before the delay: still kept");
    fake_now += Q_SCAN_MS;    /* the table is scanned at most every Q_SCAN_MS */
    CHECK(validate_free((u64)heap_obj, Y + 0x10, fake_stack) == 1 && real_frees == 1 && last_real == V + 0x10,
          "after the delay: really freed on the next scan");

    printf("quarantine, SLSaveContent objects (released when the counter is 0)\n");
    victim_heap(); fake_now = 100000;
    make_content(V, 0);
    CHECK(validate_free((u64)heap_obj, V + 0x10, fake_stack) == 0 && g_q_used == 1 && g_n_inuse == 0,
          "content freed with counter 0: quarantined, not counted as in use");
    tick(Q_MIN_MS - 100);
    CHECK(real_frees == 0, "counter 0: kept for the minimum hold");
    tick(200);
    CHECK(real_frees == 1 && last_real == V + 0x10 && g_q_used == 0,
          "counter 0: released after the minimum hold, long before 10 s");

    victim_heap(); fake_now = 200000;
    make_content(V, 1);
    CHECK(validate_free((u64)heap_obj, V + 0x10, fake_stack) == 0 && g_n_inuse == 1,
          "content freed with counter 1 (the bug): quarantined and counted");
    tick(Q_MS + 5000);
    CHECK(real_frees == 0, "counter still 1 after 15 s: still kept (1.0 would have freed it)");
    W32(V + 0x10 + CNT_OFF, R32(V + 0x10 + CNT_OFF) - 1);   /* the game's late decrement */
    tick(100);
    CHECK(real_frees == 0 && g_n_late_seen == 1 && g_max_late_ms >= Q_MS + 5000,
          "late decrement observed and timed, block kept for the settle margin");
    tick(Q_SETTLE_MS);
    CHECK(real_frees == 1 && last_real == V + 0x10, "released once the counter has been 0 long enough");

    victim_heap(); fake_now = 1000000;
    make_content(V, 1);
    validate_free((u64)heap_obj, V + 0x10, fake_stack);
    tick(Q_STUCK_MS + 1);
    CHECK(real_frees == 0 && g_n_stuck == 1, "still in use after 10 min: warned once, kept (leaked)");
    tick(Q_STUCK_MS);
    CHECK(real_frees == 0 && g_n_stuck == 1, "...and the warning is not repeated");

    printf("release hook (verbose analysis)\n");
    victim_heap(); fake_now = 5000000;
    make_content(V, 1);
    validate_free((u64)heap_obj, V + 0x10, fake_stack);
    fake_now += 300;
    on_release(V + 0x10, fake_stack);
    CHECK(R32(V + 0x10 + CNT_OFF) == 0 && g_n_late_caught == 1,
          "Release on a quarantined object: decremented, caught as late");
    make_content(Y, 2);
    on_release(Y + 0x10, fake_stack);
    CHECK(R32(Y + 0x10 + CNT_OFF) == 1 && g_n_late_caught == 1 && g_n_rel_bad == 0,
          "Release on a live object: decremented, not reported");
    W(Y + 0x10, 0x1234);
    on_release(Y + 0x10, fake_stack);
    CHECK(g_n_rel_bad == 1, "Release on an object without the content vtable: reported");

    printf("cleanup hook (verbose analysis: exact job status)\n");
    victim_heap(); fake_now = 6000000;
    make_content(V, 1);
    {
        u64 owner[8] = {0}, handle = 0x1234;
        owner[3] = V + 0x10;                  /* [owner+18h] = content */
        owner[5] = (u64)&handle;              /* [owner+28h] = handle  */
        g_job_status = fake_status;
        on_cleanup((u64)owner, (u64)g_base + 0x97CDE6);
        CHECK(g_cl_content == V + 0x10 && g_cl_status == 0x11, "status read through the game's own function");
        validate_free((u64)heap_obj, V + 0x10, fake_stack);
        CHECK(g_q_used == 1 && g_q[0].status == 0x11 && g_q[0].site == (u64)g_base + 0x97CDE6 && g_cl_content == 0,
              "content free tagged with that status and branch, record consumed");
        owner[3] = 0;
        on_cleanup((u64)owner, (u64)g_base + 0x97CDE6);
        CHECK(g_cl_content == 0, "cleanup with no content: nothing recorded");
        g_job_status = 0;
    }

    printf("question hook and logic fix\n");
    victim_heap(); fake_now = 7000000;
    make_content(V, 1);
    {
        u64 owner[8] = {0}, handle[4] = {0}, result[4] = {0};
        handle[0] = 0x5000; handle[1] = 7; handle[2] = (u64)result;   /* manager, job id, result object */
        result[2] = 8;                                                   /* result code at +0x10 */
        owner[3] = V + 0x10; owner[5] = (u64)handle;
        fake_session[0] = (u64)g_base + RVA_SAVE_SESSION_VT;
        *(u32 *)((u8 *)fake_session + 0x9C) = 6;
        g_job_lookup = fake_lookup; g_job_unlock = fake_unlock; g_job_status = fake_status;
        lookups = unlocks = 0;

        g_logicfix = 0;
        CHECK(on_question(0x10, (u64)owner) == 0 && g_n_question[2] == 1,
              "logic fix off: counted as status 0x10, cleanup now (game behaviour)");
        CHECK(lookups == 1 && unlocks == 1, "job looked up and unlocked exactly once");

        g_logicfix = 1;
        CHECK(on_question(0x10, (u64)owner) == 1 && g_n_deferred == 1 && g_deferred[0] == (u64)owner,
              "logic fix on: cleanup deferred, owner remembered");
        on_question(0x10, (u64)owner);
        CHECK(g_n_deferred == 1, "same job asked again: not counted twice");
        on_cleanup((u64)owner, (u64)g_base + 0x97CDA9);
        CHECK(g_n_deferred_done == 1 && g_deferred[0] == 0, "deferred job's later cleanup reported and forgotten");
        CHECK(on_question(0x10, (u64)owner) == 1 && on_question(0x10, (u64)owner) == 1 &&
              on_question(0x10, (u64)owner) == 1 && on_question(0x10, (u64)owner) == 0 && g_n_gaveup == 1,
              "job asking more than 3 times: falls back to the game behaviour (precaution)");
        g_logicfix = 0; g_job_lookup = 0; g_job_unlock = 0; g_job_status = 0; g_cl_content = 0;
    }

    printf("save-file trace\n");
    CHECK(is_save_path(L"C:\\Users\\x\\AppData\\Roaming\\Sekiro\\7656\\S0000.sl2") &&
          is_save_path(L"c:\\users\\x\\appdata\\roaming\\SEKIRO\\a") &&
          !is_save_path(L"C:\\Games\\Sekiro.exe") && !is_save_path(0) &&
          !is_save_path(L"C:\\Steam\\steamapps\\common\\Sekiro\\data0.bdt"),
          "save-folder paths recognised, case-insensitive; game folder and others ignored");

    printf("%s\n", failures ? "SOME TESTS FAILED" : "all tests passed");
    return failures != 0;
}
