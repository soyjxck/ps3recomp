/*
 * ps3recomp - console self-test.
 *
 * A title that checks, on the console itself, what the runtime needs of one
 * (runtime/platform/host_console.h) before a game is put on top of it, and
 * shows the result where someone without a debugger can read it:
 *
 *   - on the screen, a row of bars, one a test, left to right in the order of
 *     s_names below: grey not run yet, yellow running, green passed, red
 *     failed, blue skipped. A small square moves along the bottom while frames
 *     are presented, and the square above it lights while Cross is held;
 *   - in the log (standard output, which the console's host puts in a file in
 *     the title's folder, and standard error, the console's own log), a line
 *     a check with the numbers measured.
 *
 * The tests go through the same doors the runtime does: the Win32 shim's
 * VirtualAlloc family and vectored exception handlers for guest memory
 * (reserve a 3.5 GB arena, commit on first touch from the fault handler,
 * write-protect and reopen), its threads, and the console's display, pad and
 * sound through the host interface. Nothing of a game is involved.
 *
 * SELFTEST_BIG_CODE: built with tests/console_selftest/bigcode.py's object,
 * which pads the program's code out to a few hundred MB with a function
 * every MB: calling each one shows that an executable of a recompiled game's
 * size is loaded whole.
 *
 * The title ends when OPTIONS is pressed, or SELFTEST_SECONDS (default 45)
 * after the tests are done. SELFTEST_VOLUME_MB is how much memory the volume
 * test commits (default 768); SELFTEST_NO_PAD skips the pad where there is
 * none by design. SELFTEST_NO_FAULTS is for a host that does not hand a
 * fault back to the program at all (an emulator that ends the title at a
 * data abort): the memory tests then commit each block themselves before
 * they touch it, with the calls the fault handler would have made, and
 * reopen a protected page themselves. Reserving, committing, protecting,
 * decommitting and the queries are tested as before; that a fault arrives,
 * and what it arrives as, is not, and the log says so.
 */
#include "host_console.h"
#include "win32_compat.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dirent.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

#ifndef PS3RECOMP_HOST_CONSOLE
#error "the console self-test is for a console build (PS3RECOMP_CONSOLE)"
#endif

enum { T_FILES, T_FLOAT, T_ARENA, T_PROTECT, T_VOLUME, T_THREADS, T_SPEED, T_BIGCODE, T_SOUND, T_PAD, T_DISPLAY, T_COUNT };
static const char* const s_names[T_COUNT] = {
    "files", "float", "arena", "protect", "volume", "threads", "speed", "bigcode", "sound", "pad", "display",
};
enum { S_NONE, S_RUNNING, S_PASS, S_FAIL, S_SKIP };
static volatile int s_state[T_COUNT];
static volatile int s_tests_done;
static volatile int s_cross_held, s_options_pressed, s_pad_seen;
static volatile unsigned s_frames;

static void say(const char* format, ...)
{
    char line[512];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    fprintf(stdout, "%s\n", line); fflush(stdout);
    fprintf(stderr, "%s\n", line); fflush(stderr);
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void nap_ms(unsigned ms)
{
    struct timespec t = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    nanosleep(&t, NULL);
}

static int finish(int test, int ok)
{
    s_state[test] = ok ? S_PASS : S_FAIL;
    say("[%s] %s", s_names[test], ok ? "PASSED" : "FAILED");
    return ok;
}

static uint64_t rng_next(uint64_t* s)
{
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return *s = x;
}

/* ---- files ------------------------------------------------------------------- */

/* The C library names the runtime and the C++ library under a game lean on,
 * which a console may not have (the PlayStation 5 exports no isatty, pathconf,
 * _setjmp or working getcwd and realpath to a title: tools/ps5/link-title.sh
 * binds stand-ins, and an import left unbound is a jump to address 0). Each
 * is named before it is called, so that a fault says which. */
static int __attribute__((noinline)) jump_back(sigjmp_buf env, volatile int* passes)
{
    if (sigsetjmp(env, 0) == 0) { (*passes)++; siglongjmp(env, 7); }
    return *passes;
}

static int libc_names_ok(void)
{
    int ok = 1;
    char buffer[4096 + 8];   /* realpath wants room for the longest path of any host */
    say("[files] calling isatty");
    const int tty = isatty(2);
    say("[files] calling pathconf");
    const long longest = pathconf(ps3_console_data_dir(), _PC_PATH_MAX);
    if (longest <= 0) ok = 0;
    say("[files] calling getcwd");
    const char* cwd = getcwd(buffer, sizeof buffer);
    say("[files] isatty(2) %d, the longest path %ld, the current folder %s", tty, longest, cwd ? cwd : "(none)");
    say("[files] calling realpath");
    const char* real = realpath(ps3_console_data_dir(), buffer);
    say("[files] the title's folder resolves to %s", real ? real : "(nothing)");
    say("[files] calling sigsetjmp and siglongjmp");
    sigjmp_buf env;
    volatile int passes = 0;
    if (jump_back(env, &passes) != 1) { say("[files] a jump did not come back once"); ok = 0; }
    return ok;
}

static int test_files(void)
{
    s_state[T_FILES] = S_RUNNING;
    char path[512];
    snprintf(path, sizeof path, "%sselftest.tmp", ps3_console_data_dir());
    const size_t bytes = (size_t)8 << 20;
    uint8_t* data = (uint8_t*)malloc(bytes);
    uint8_t* back = (uint8_t*)malloc(bytes);
    int ok = data && back;
    if (ok) {
        uint64_t s = 1234567;
        for (size_t i = 0; i < bytes; i += 8) { const uint64_t v = rng_next(&s); memcpy(data + i, &v, 8); }
        const double t0 = now_s();
        FILE* f = fopen(path, "wb");
        ok = f && fwrite(data, 1, bytes, f) == bytes;
        if (f) ok = fclose(f) == 0 && ok;
        const double t1 = now_s();
        f = ok ? fopen(path, "rb") : NULL;
        ok = f && fread(back, 1, bytes, f) == bytes && memcmp(data, back, bytes) == 0;
        if (f) fclose(f);
        const double t2 = now_s();
        say("[files] %s: 8 MiB written in %.0f ms, read back in %.0f ms, %s", path, (t1 - t0) * 1e3,
            (t2 - t1) * 1e3, ok ? "identical" : "NOT identical or not written");
        remove(path);
    }
    free(data); free(back);
    /* the title's folders can be listed (a console's C library may lack this):
     * the data folder, written above, and the content folder, which may be
     * another one and read-only */
    int entries = 0;
    DIR* d = opendir(ps3_console_data_dir());
    if (d) { while (readdir(d)) entries++; closedir(d); }
    say("[files] data %s lists %d entries%s", ps3_console_data_dir(), entries, d ? "" : " (opendir failed)");
    int shipped = 0;
    DIR* c = opendir(ps3_console_content_dir());
    if (c) { while (readdir(c)) shipped++; closedir(c); }
    say("[files] content %s lists %d entries%s%s", ps3_console_content_dir(), shipped, c ? "" : " (opendir failed)",
        strcmp(ps3_console_content_dir(), ps3_console_data_dir()) ? "" : " (the same folder)");
    return finish(T_FILES, ok && d != NULL && c != NULL && libc_names_ok());
}

/* ---- floating point ------------------------------------------------------------ */

static int float_state_ok(const char* where)
{
    int ok = 1;
#if defined(__x86_64__)
    const unsigned mxcsr = _mm_getcsr();
    /* round to nearest, nothing flushed, every exception masked */
    if ((mxcsr & 0xFFC0u) != 0x1F80u) { say("[float] %s: MXCSR 0x%04x, expected 0x1f80", where, mxcsr); ok = 0; }
#endif
    volatile float tiny = 1e-39f, one = 1.0f;       /* a denormal survives a multiply */
    volatile float product = tiny * one;
    if (!(product > 0.0f)) { say("[float] %s: a denormal was flushed to zero", where); ok = 0; }
    return ok;
}

static int test_float(void)
{
    s_state[T_FLOAT] = S_RUNNING;
    const int ok = float_state_ok("the first thread");
    volatile double a = 0.1, b = 0.2;
    say("[float] 0.1 + 0.2 = %.17g, sqrt(2) = %.17g", a + b, sqrt(2.0));
    return finish(T_FLOAT, ok);
}

/* ---- guest memory: an arena committed on first touch ------------------------------ */

#define ARENA_BYTES ((size_t)0xE0000000u)
#define BLOCK       ((size_t)0x10000)

static uint8_t*      s_arena;
static volatile LONG s_commit_faults, s_reopen_faults, s_last_fault_was_write;
static int           s_no_faults;      /* SELFTEST_NO_FAULTS */

static volatile LONG s_fault_other_code, s_fault_other_count;

static LONG WINAPI arena_fault(EXCEPTION_POINTERS* ep)
{
    /* What a fault on guest memory is reported as is one of the things under
     * test: anything but an access violation is noted (and said by the
     * protect test), and handled all the same when it is in the arena. */
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION) {
        if (code != EXCEPTION_IN_PAGE_ERROR) return EXCEPTION_CONTINUE_SEARCH;
        s_fault_other_code = (LONG)code;
        InterlockedIncrement(&s_fault_other_count);
    }
    const uintptr_t fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    const uintptr_t base = (uintptr_t)s_arena;
    if (!base || fault < base || fault - base >= ARENA_BYTES) return EXCEPTION_CONTINUE_SEARCH;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery((void*)fault, &mi, sizeof mi)) return EXCEPTION_CONTINUE_SEARCH;
    if (mi.State == MEM_RESERVE) {
        if (!VirtualAlloc((void*)(fault & ~(uintptr_t)(BLOCK - 1)), BLOCK, MEM_COMMIT, PAGE_READWRITE))
            return EXCEPTION_CONTINUE_SEARCH;
        InterlockedIncrement(&s_commit_faults);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (mi.State == MEM_COMMIT) {
        if (mi.Protect & PAGE_READWRITE) return EXCEPTION_CONTINUE_EXECUTION;   /* another thread got there first */
        const size_t page = ps3_console_page_size();
        DWORD old;
        if (VirtualProtect((void*)(fault & ~(uintptr_t)(page - 1)), page, PAGE_READWRITE, &old)) {
            s_last_fault_was_write = (LONG)ep->ExceptionRecord->ExceptionInformation[0];
            InterlockedIncrement(&s_reopen_faults);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* SELFTEST_NO_FAULTS: what the handler above does for a first touch, done by
 * the test before it touches (counted with the commit faults it stands for). */
static void arena_prepare(const volatile void* p)
{
    if (!s_no_faults) return;
    const uintptr_t at = (uintptr_t)p;
    MEMORY_BASIC_INFORMATION mi;
    if (VirtualQuery((void*)at, &mi, sizeof mi) && mi.State == MEM_RESERVE &&
        VirtualAlloc((void*)(at & ~(uintptr_t)(BLOCK - 1)), BLOCK, MEM_COMMIT, PAGE_READWRITE))
        InterlockedIncrement(&s_commit_faults);
}

typedef struct touch_job { uint64_t seed; unsigned count; unsigned bad; } touch_job;

/* Writes a value derived from each address at `count` scattered addresses,
 * after checking that the address reads zero or already holds that value. */
static DWORD WINAPI touch_thread(LPVOID arg)
{
    touch_job* job = (touch_job*)arg;
    uint64_t s = job->seed;
    for (unsigned i = 0; i < job->count; i++) {
        const uint64_t at = (rng_next(&s) % (ARENA_BYTES - 8)) & ~(uint64_t)7;
        volatile uint64_t* p = (volatile uint64_t*)(s_arena + at);
        const uint64_t want = at * 0x9E3779B97F4A7C15ull + 1;
        arena_prepare(p);
        const uint64_t was = *p;
        if (was != 0 && was != want) job->bad++;
        *p = want;
    }
    return 0;
}

static unsigned touch_verify(uint64_t seed, unsigned count)
{
    unsigned bad = 0;
    uint64_t s = seed;
    for (unsigned i = 0; i < count; i++) {
        const uint64_t at = (rng_next(&s) % (ARENA_BYTES - 8)) & ~(uint64_t)7;
        if (*(volatile uint64_t*)(s_arena + at) != at * 0x9E3779B97F4A7C15ull + 1) bad++;
    }
    return bad;
}

static int test_arena(void)
{
    s_state[T_ARENA] = S_RUNNING;
    if (s_no_faults) say("[arena] SELFTEST_NO_FAULTS: blocks are committed by the tests before they are touched; "
                         "the delivery of faults is not tested");
    AddVectoredExceptionHandler(1, arena_fault);
    s_arena = (uint8_t*)VirtualAlloc(NULL, ARENA_BYTES, MEM_RESERVE, PAGE_READWRITE);
    if (!s_arena) { say("[arena] 3.5 GB could not be reserved"); return finish(T_ARENA, 0); }
    int ok = 1;
    say("[arena] 3.5 GB reserved at %p, page %zu, commit unit %zu", (void*)s_arena, ps3_console_page_size(),
        ps3_console_commit_unit());
    if ((uintptr_t)s_arena & 0xFFFFFFFFu) { say("[arena] the base is not a multiple of 4 GB"); ok = 0; }

    MEMORY_BASIC_INFORMATION mi;
    VirtualQuery(s_arena + 0x12345678u, &mi, sizeof mi);
    if (mi.State != MEM_RESERVE) { say("[arena] an untouched address is not reported reserved (state 0x%x)", (unsigned)mi.State); ok = 0; }

    /* one thread first, timed: each new 64 KiB block is one fault and one commit */
    touch_job first = { 0x1111, 2000, 0 };
    const double t0 = now_s();
    touch_thread(&first);
    const double t1 = now_s();
    const LONG faults = s_commit_faults;
    say("[arena] 2000 scattered writes: %ld commit faults, %.1f us a fault, %u wrong values before writing",
        (long)faults, faults ? (t1 - t0) * 1e6 / faults : 0.0, first.bad);
    if (first.bad || faults < 1900 || faults > 2000) ok = 0;

    /* four threads over the same addresses: two can fault on one block at once */
    touch_job jobs[4];
    HANDLE threads[4];
    for (int i = 0; i < 4; i++) {
        jobs[i].seed = 0x2222; jobs[i].count = 3000; jobs[i].bad = 0;
        threads[i] = CreateThread(NULL, (SIZE_T)1 << 20, touch_thread, &jobs[i], 0, NULL);
        if (!threads[i]) { say("[arena] a thread could not be created"); ok = 0; }
    }
    for (int i = 0; i < 4; i++) {
        if (!threads[i]) continue;
        WaitForSingleObject(threads[i], INFINITE);
        CloseHandle(threads[i]);
        if (jobs[i].bad) { say("[arena] thread %d read %u wrong values", i, jobs[i].bad); ok = 0; }
    }
    const unsigned bad = touch_verify(0x1111, 2000) + touch_verify(0x2222, 3000);
    say("[arena] %ld commit faults in all; %u of 5000 values wrong on reading back", (long)s_commit_faults, bad);
    if (bad) ok = 0;

    VirtualQuery(s_arena + (0x1111 % 7), &mi, sizeof mi);   /* the arena's first block: untouched or committed, never free */
    if (mi.State == MEM_FREE) { say("[arena] the arena's own address is reported free"); ok = 0; }
    return finish(T_ARENA, ok);
}

/* ---- guest memory: protection and decommit ------------------------------------------ */

static int test_protect(void)
{
    s_state[T_PROTECT] = S_RUNNING;
    if (!s_arena) { s_state[T_PROTECT] = S_SKIP; return 1; }
    int ok = 1;
    const size_t page = ps3_console_page_size();
    uint8_t* block = s_arena + 0x40000000u;            /* 1 GB in: nothing has touched it */
    volatile uint32_t* word = (volatile uint32_t*)(block + page);
    arena_prepare(word);
    *word = 0xC0FFEE01u;                                /* commits the block */
    DWORD old = 0;
    if (!VirtualProtect(block + page, page, PAGE_READONLY, &old)) { say("[protect] a page could not be made read-only"); ok = 0; }
    MEMORY_BASIC_INFORMATION mi;
    VirtualQuery(block + page, &mi, sizeof mi);
    if (mi.State != MEM_COMMIT || mi.Protect != PAGE_READONLY) { say("[protect] the page is not reported read-only (0x%x)", (unsigned)mi.Protect); ok = 0; }
    if (*word != 0xC0FFEE01u) { say("[protect] a read-only page lost its contents"); ok = 0; }
    const LONG before = s_reopen_faults;
    s_last_fault_was_write = -1;
    if (s_no_faults) {
        /* no fault to reopen the page on: the test does what the handler would */
        if (!VirtualProtect(block + page, page, PAGE_READWRITE, &old)) { say("[protect] a read-only page could not be reopened"); ok = 0; }
        if (old != PAGE_READONLY) { say("[protect] the page's old protection was not reported read-only (0x%x)", (unsigned)old); ok = 0; }
        InterlockedIncrement(&s_reopen_faults);
        s_last_fault_was_write = 1;
    }
    *word = 0xC0FFEE02u;                                /* faults; the handler reopens the page; the store re-runs */
    if (s_reopen_faults != before + 1) { say("[protect] a write to a read-only page raised %ld faults, expected 1", (long)(s_reopen_faults - before)); ok = 0; }
    if (s_last_fault_was_write != 1) { say("[protect] the fault was not reported as a write (%ld)", (long)s_last_fault_was_write); ok = 0; }
    if (*word != 0xC0FFEE02u) { say("[protect] the store did not land after the page was reopened"); ok = 0; }
    /* the neighbouring pages of the block were never protected */
    volatile uint32_t* neighbour = (volatile uint32_t*)(block + page * 2);
    *neighbour = 7;
    if (s_reopen_faults != before + 1) { say("[protect] a neighbouring page faulted"); ok = 0; }

    /* decommitted memory faults again and comes back zeroed */
    if (!VirtualFree(block, BLOCK, MEM_DECOMMIT)) { say("[protect] a block could not be decommitted"); ok = 0; }
    VirtualQuery(block + page, &mi, sizeof mi);
    if (mi.State != MEM_RESERVE) { say("[protect] a decommitted page is not reported reserved"); ok = 0; }
    const LONG commits = s_commit_faults;
    arena_prepare(word);
    if (*word != 0) { say("[protect] a recommitted page was not zero (0x%08x)", (unsigned)*word); ok = 0; }
    if (s_commit_faults != commits + 1) { say("[protect] reading a decommitted page raised %ld commit faults, expected 1", (long)(s_commit_faults - commits)); ok = 0; }
    say("[protect] read-only, reopen on write, decommit and recommit: %s", ok ? "as on Windows" : "see above");
    if (s_fault_other_count) {
        /* the runtime's own handlers look for access violations only */
        say("[protect] %ld faults on guest memory arrived as exception 0x%08lx, not as an access violation",
            (long)s_fault_other_count, (unsigned long)s_fault_other_code);
        ok = 0;
    }
    return finish(T_PROTECT, ok);
}

/* ---- guest memory: a game's worth of it ---------------------------------------------- */

static int test_volume(void)
{
    s_state[T_VOLUME] = S_RUNNING;
    if (!s_arena) { s_state[T_VOLUME] = S_SKIP; return 1; }
    size_t megabytes = 768;
    { const char* e = getenv("SELFTEST_VOLUME_MB"); if (e && atoi(e) > 0) megabytes = (size_t)atoi(e); }
    uint8_t* at = s_arena + 0x80000000u;               /* 2 GB in */
    const size_t bytes = megabytes << 20;
    const LONG commits = s_commit_faults;
    const double t0 = now_s();
    for (size_t i = 0; i < bytes; i += 8) {
        if (s_no_faults && !(i & (BLOCK - 1))) arena_prepare(at + i);
        *(uint64_t*)(at + i) = (uint64_t)i ^ 0x5555AAAA5555AAAAull;
    }
    const double t1 = now_s();
    size_t wrong = 0;
    for (size_t i = 0; i < bytes; i += 8) wrong += *(uint64_t*)(at + i) != ((uint64_t)i ^ 0x5555AAAA5555AAAAull);
    const double t2 = now_s();
    say("[volume] %zu MiB written through %ld commit faults in %.2f s, read back in %.2f s, %zu words wrong",
        megabytes, (long)(s_commit_faults - commits), t1 - t0, t2 - t1, wrong);
    int ok = wrong == 0;
    /* the whole arena goes back, and can be had again */
    if (!VirtualFree(s_arena, 0, MEM_RELEASE)) { say("[volume] the arena could not be released"); ok = 0; }
    s_arena = (uint8_t*)VirtualAlloc(NULL, ARENA_BYTES, MEM_RESERVE, PAGE_READWRITE);
    if (!s_arena) { say("[volume] the arena could not be reserved a second time"); ok = 0; }
    else {
        volatile uint64_t* p = (volatile uint64_t*)(s_arena + 0x80000000u);
        arena_prepare(p);
        if (*p != 0) { say("[volume] memory of a new arena was not zero"); ok = 0; }
        VirtualFree(s_arena, 0, MEM_RELEASE);
        s_arena = NULL;
    }
    return finish(T_VOLUME, ok);
}

/* ---- threads -------------------------------------------------------------------------- */

static _Thread_local unsigned t_mark;
static _Thread_local unsigned t_mark_other;   /* a second one, for the distance between the two */
static volatile LONG s_thread_bad;

/* Uses `depth` KiB of stack, a frame at a time. The frame's address is given
 * away each time: left to itself the compiler keeps only the two bytes that
 * are written, and 6 MB of frames came to about 100 KiB of stack (measured
 * under hosttest, PS3_CONSOLE_STACK_REPORT). */
static void* s_stack_sink;
static unsigned __attribute__((noinline)) stack_use(unsigned depth, unsigned mark)
{
    volatile uint8_t frame[1024];
    __atomic_store_n(&s_stack_sink, (void*)frame, __ATOMIC_RELAXED);
    frame[0] = (uint8_t)mark; frame[1023] = (uint8_t)depth;
    if (depth == 0) return frame[0];
    return stack_use(depth - 1, mark) + (frame[1023] & 0u);
}

typedef struct thread_job { unsigned index; unsigned stack_kib; intptr_t tls_distance; } thread_job;

static DWORD WINAPI worker_thread(LPVOID arg)
{
    thread_job* job = (thread_job*)arg;
    t_mark = 0xA000u + job->index;
    t_mark_other = job->index;
    job->tls_distance = (intptr_t)((char*)&t_mark_other - (char*)&t_mark);
    if (!float_state_ok("a new thread")) InterlockedIncrement(&s_thread_bad);
    if (stack_use(job->stack_kib, job->index) != (job->index & 0xFFu)) InterlockedIncrement(&s_thread_bad);
    nap_ms(20);
    if (t_mark != 0xA000u + job->index) InterlockedIncrement(&s_thread_bad);   /* a thread-local kept its value */
    return job->index;
}

static volatile LONG s_raw_uncut;
#if defined(__GLIBC__)
/* glibc's own (declared here: <pthread.h> is read before this file can ask for the GNU names) */
extern int pthread_getattr_np(pthread_t thread, pthread_attr_t* attributes);
#endif

static void* raw_thread(void* arg)
{
#if defined(__GLIBC__)
    /* Where the C library can say what stack a thread was given (the Linux
     * stand-in): a request for 256 MB made with pthread_create itself came
     * out cut to the console's size, as one made through CreateThread does. */
    pthread_attr_t self;
    if (pthread_getattr_np(pthread_self(), &self) == 0) {
        size_t bytes = 0;
        void* base = NULL;
        pthread_attr_getstack(&self, &base, &bytes);
        pthread_attr_destroy(&self);
        if (bytes > ps3_console_thread_stack((size_t)256 << 20) + ((size_t)1 << 20)) InterlockedIncrement(&s_raw_uncut);
    }
#endif
    worker_thread(arg);
    return NULL;
}

static int test_threads(void)
{
    s_state[T_THREADS] = S_RUNNING;
    enum { SMALL = 56, LARGE = 8, ALL = SMALL + LARGE };
    static thread_job jobs[ALL];
    HANDLE threads[ALL];
    int ok = 1, made = 0;
    const double t0 = now_s();
    for (int i = 0; i < ALL; i++) {
        const int large = i >= SMALL;
        jobs[i].index = (unsigned)i;
        /* a guest thread asks for 256 MB and uses a few; the others ask for 1 MB */
        jobs[i].stack_kib = large ? 6 * 1024 : 512;
        threads[i] = CreateThread(NULL, large ? (SIZE_T)256 << 20 : (SIZE_T)1 << 20, worker_thread, &jobs[i], 0, NULL);
        if (threads[i]) made++;
        else say("[threads] thread %d could not be created", i);
    }
    for (int i = 0; i < ALL; i++) {
        if (!threads[i]) continue;
        WaitForSingleObject(threads[i], INFINITE);
        DWORD code = 0;
        if (!GetExitCodeThread(threads[i], &code) || code != (DWORD)i) ok = 0;
        CloseHandle(threads[i]);
    }
    say("[threads] %d of %d threads ran (%d asking for a 256 MB stack and using 6 MB) in %.2f s, %ld checks failed, "
        "%d processors, a 256 MB request gets %zu MB",
        made, ALL, LARGE, now_s() - t0, (long)s_thread_bad, ps3_console_cpu_count(),
        ps3_console_thread_stack((size_t)256 << 20) >> 20);
    /* Said, never a failure: whether a thread's thread-locals are one block
     * (the distance between two is then the same on every thread) or each an
     * allocation of its own, as a compiler that emulates them makes them
     * (-femulated-tls). The runtime may assume no distance where they are
     * emulated (ps3_indirect_call, runtime/ppu/ppu_loader.cpp). */
    {
        int differing = 0;
        for (int i = 1; i < ALL; i++)
            if (threads[i] && jobs[i].tls_distance != jobs[0].tls_distance) differing++;
        say("[threads] thread-locals: the distance between two is %s (%ld bytes on the first thread)",
            differing ? "another on every thread: each is its own allocation (emulated)"
                      : "the same on every thread: one block a thread",
            (long)jobs[0].tls_distance);
    }

    /* The runtime also starts threads with pthread_create itself, asking for
     * 256 MB: twice over, so the second round can be given the first's stacks. */
    int raw_made = 0;
    for (int round = 0; round < 2; round++) {
        static thread_job raw_jobs[LARGE];
        pthread_t raw[LARGE];
        int raw_ok[LARGE];
        for (int i = 0; i < LARGE; i++) {
            raw_jobs[i].index = (unsigned)i; raw_jobs[i].stack_kib = 6 * 1024;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setstacksize(&attr, (size_t)256 << 20);
            raw_ok[i] = pthread_create(&raw[i], &attr, raw_thread, &raw_jobs[i]) == 0;
            pthread_attr_destroy(&attr);
            if (!raw_ok[i]) say("[threads] pthread_create asking for 256 MB failed (thread %d, round %d)", i, round);
        }
        for (int i = 0; i < LARGE; i++)
            if (raw_ok[i] && pthread_join(raw[i], NULL) == 0) raw_made++;
        if (round == 0) nap_ms(2500);   /* a console keeps a returned stack aside for a moment */
    }
    say("[threads] %d of %d pthread_create threads asking for 256 MB ran, %ld checks failed, %ld of them on a stack "
        "that was not cut down", raw_made, LARGE * 2, (long)s_thread_bad, (long)s_raw_uncut);
    return finish(T_THREADS, ok && made == ALL && raw_made == LARGE * 2 && s_thread_bad == 0 && s_raw_uncut == 0);
}

/* ---- speed: numbers to compare with a desktop, never a failure ---------------------------- */

static _Thread_local uint64_t t_counter;

static int test_speed(void)
{
    s_state[T_SPEED] = S_RUNNING;
    /* integer work */
    uint64_t s = 88172645463325252ull, sum = 0;
    double t0 = now_s();
    for (unsigned i = 0; i < 200000000u; i++) sum += rng_next(&s) >> 60;
    double t1 = now_s();
    say("[speed] 200 million xorshift steps: %.3f s (%.2f ns a step, sum %llu)", t1 - t0, (t1 - t0) * 1e9 / 2e8,
        (unsigned long long)sum);
    /* scattered reads over 256 MiB */
    const size_t bytes = (size_t)256 << 20;
    uint32_t* table = (uint32_t*)malloc(bytes);
    if (table) {
        for (size_t i = 0; i < bytes / 4; i++) table[i] = (uint32_t)(i * 2654435761u);
        s = 123456789; sum = 0;
        t0 = now_s();
        for (unsigned i = 0; i < 20000000u; i++) sum += table[rng_next(&s) % (bytes / 4)];
        t1 = now_s();
        say("[speed] 20 million scattered reads of 256 MiB: %.3f s (%.1f ns a read, sum %llu)", t1 - t0,
            (t1 - t0) * 1e9 / 2e7, (unsigned long long)sum);
        free(table);
    }
    /* floating point */
    volatile double x = 1.0001;
    double acc = 0.0;
    t0 = now_s();
    for (unsigned i = 0; i < 50000000u; i++) acc += sqrt(x + (double)i) * 1.0000001;
    t1 = now_s();
    say("[speed] 50 million square roots: %.3f s (%.2f ns each, %.6g)", t1 - t0, (t1 - t0) * 1e9 / 5e7, acc);
    /* a thread-local variable, which a console may reach through a call */
    t0 = now_s();
    for (unsigned i = 0; i < 100000000u; i++) { t_counter += i; __asm__ volatile("" ::: "memory"); }
    t1 = now_s();
    say("[speed] 100 million thread-local updates: %.3f s (%.2f ns each, %llu)", t1 - t0, (t1 - t0) * 1e9 / 1e8,
        (unsigned long long)t_counter);
    s_state[T_SPEED] = S_PASS;
    return 1;
}

/* ---- a large executable ------------------------------------------------------------------- */

#ifdef SELFTEST_BIG_CODE
typedef unsigned (*bigcode_fn)(void);
extern const bigcode_fn bigcode_table[];
extern const unsigned bigcode_count;
extern const unsigned bigcode_megabytes;
#endif

static int test_bigcode(void)
{
#ifdef SELFTEST_BIG_CODE
    s_state[T_BIGCODE] = S_RUNNING;
    unsigned long long sum = 0, want = 0;
    for (unsigned i = 0; i < bigcode_count; i++) { sum += bigcode_table[i](); want += i; }
    say("[bigcode] %u functions spread over %u MiB of code: sum %llu, expected %llu (first at %p, last at %p)",
        bigcode_count, bigcode_megabytes, sum, want, (void*)bigcode_table[0], (void*)bigcode_table[bigcode_count - 1]);
    return finish(T_BIGCODE, sum == want);
#else
    s_state[T_BIGCODE] = S_SKIP;
    say("[bigcode] not built in");
    return 1;
#endif
}

/* ---- sound --------------------------------------------------------------------------------- */

static int test_sound(void)
{
    s_state[T_SOUND] = S_RUNNING;
    if (ps3_console_audio_open() != 0) { say("[sound] the output did not open"); return finish(T_SOUND, 0); }
    /* two seconds of a 440 Hz tone, fading in and out, a block at a time as the mixer would */
    static float block[256 * 2];
    const unsigned total = 48000u * 2u;
    unsigned sent = 0, stalls = 0;
    const double t0 = now_s();
    while (sent < total && now_s() - t0 < 6.0) {
        if (ps3_console_audio_queued() >= 256u * 4u) { nap_ms(1); stalls++; continue; }
        for (unsigned i = 0; i < 256; i++) {
            const unsigned n = sent + i;
            float gain = 0.2f;
            if (n < 4800) gain *= (float)n / 4800.0f;
            if (n > total - 4800) gain *= (float)(total - n) / 4800.0f;
            const float v = gain * sinf((float)n * (2.0f * 3.14159265f * 440.0f / 48000.0f));
            block[i * 2] = v; block[i * 2 + 1] = v;
        }
        ps3_console_audio_submit(block, 256);
        sent += 256;
    }
    const double seconds = now_s() - t0;
    while (ps3_console_audio_queued() > 0 && now_s() - t0 < 8.0) nap_ms(5);
    say("[sound] %u frames of a 440 Hz tone taken in %.2f s (2.00 s at 48 kHz); the queue was full %u times",
        sent, seconds, stalls);
    /* a device that plays at its rate takes two seconds of sound in about two seconds */
    const int ok = sent >= total && seconds > 1.6 && seconds < 2.6;
    ps3_console_audio_close();
    return finish(T_SOUND, ok);
}

/* ---- the tests, on a thread of their own while the first one presents ------------------------ */

static DWORD WINAPI tests_thread(LPVOID unused)
{
    (void)unused;
    int failed = 0;
    failed += !test_files();
    failed += !test_float();
    failed += !test_arena();
    failed += !test_protect();
    failed += !test_volume();
    failed += !test_threads();
    failed += !test_speed();
    failed += !test_bigcode();
    failed += !test_sound();
    /* the pad: held open by the display loop's polling; a controller that is on passes */
    if (getenv("SELFTEST_NO_PAD")) {
        s_state[T_PAD] = S_SKIP;
        say("[pad] not tested (SELFTEST_NO_PAD)");
    } else {
        s_state[T_PAD] = S_RUNNING;
        for (int i = 0; i < 100 && !s_pad_seen; i++) nap_ms(50);
        if (s_pad_seen) finish(T_PAD, 1);
        else { say("[pad] no controller answered in 5 s"); failed += !finish(T_PAD, 0); }
    }
    say("[selftest] tests done: %d failed (the display is judged by its own bar)", failed);
    s_tests_done = 1 + failed;
    return 0;
}

/* ---- the display --------------------------------------------------------------------------- */

#define VK_FNS(X) \
    X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkGetPhysicalDeviceProperties) X(vkCreateDevice) X(vkGetDeviceQueue) \
    X(vkCreateSwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkCreateImageView) X(vkCreateCommandPool) \
    X(vkAllocateCommandBuffers) X(vkCreateSemaphore) X(vkCreateFence) X(vkAcquireNextImageKHR) \
    X(vkResetCommandBuffer) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdPipelineBarrier) \
    X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdClearAttachments) X(vkQueueSubmit) X(vkQueuePresentKHR) \
    X(vkWaitForFences) X(vkResetFences) X(vkDeviceWaitIdle)
#define VK_DECLARE(name) static PFN_##name name;
VK_FNS(VK_DECLARE)
static PFN_vkCreateInstance vkCreateInstance;   /* the one command asked for before there is an instance */

static VkDevice       s_dev;
static VkQueue        s_queue;
static VkSwapchainKHR s_swap;
static VkExtent2D     s_extent;
static VkImage        s_images[8];
static VkImageView    s_views[8];
static uint32_t       s_image_count;
static VkCommandBuffer s_cmd;
static VkSemaphore    s_acquired, s_rendered;
static VkFence        s_fence;

static int display_open(void)
{
    const PFN_vkGetInstanceProcAddr loader = (PFN_vkGetInstanceProcAddr)ps3_console_vk_loader();
    if (!loader) { say("[display] no Vulkan driver"); return 0; }
    vkCreateInstance = (PFN_vkCreateInstance)loader(VK_NULL_HANDLE, "vkCreateInstance");
    const char* extensions[8];
    const int extension_count = ps3_console_vk_instance_extensions(extensions, 8);
    if (!vkCreateInstance || extension_count < 0) { say("[display] no vkCreateInstance, or no surface extensions"); return 0; }

    VkApplicationInfo app;
    memset(&app, 0, sizeof app);
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "ps3recomp console self-test";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof ici);
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = (uint32_t)extension_count;
    ici.ppEnabledExtensionNames = extensions;
    VkInstance instance = VK_NULL_HANDLE;
    VkResult r = vkCreateInstance(&ici, NULL, &instance);
    if (r != VK_SUCCESS) { say("[display] vkCreateInstance: %d", (int)r); return 0; }
#define VK_LOAD(name) name = (PFN_##name)loader(instance, #name); \
                      if (!name) { say("[display] the driver has no " #name); return 0; }
    VK_FNS(VK_LOAD)
#undef VK_LOAD

    uint64_t surface_handle = 0;
    if (ps3_console_vk_create_surface((void*)instance, &surface_handle) != 0 || !surface_handle) {
        say("[display] the console's surface could not be made");
        return 0;
    }
    const VkSurfaceKHR surface = (VkSurfaceKHR)surface_handle;

    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t n = 1;
    r = vkEnumeratePhysicalDevices(instance, &n, &phys);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !phys) { say("[display] no physical device: %d", (int)r); return 0; }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);
    say("[display] %s, Vulkan %u.%u.%u", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
        VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));

    VkQueueFamilyProperties families[16];
    n = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &n, families);
    uint32_t family = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n && family == 0xFFFFFFFFu; i++) {
        VkBool32 presents = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(phys, i, surface, &presents);
        if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && presents) family = i;
    }
    if (family == 0xFFFFFFFFu) { say("[display] no queue family that draws and presents"); return 0; }

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci;
    memset(&qci, 0, sizeof qci);
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = family; qci.queueCount = 1; qci.pQueuePriorities = &priority;
    VkPhysicalDeviceVulkan13Features f13;
    memset(&f13, 0, sizeof f13);
    f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    f13.dynamicRendering = VK_TRUE;
    const char* device_extensions[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof dci);
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &f13;
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = device_extensions;
    r = vkCreateDevice(phys, &dci, NULL, &s_dev);
    if (r != VK_SUCCESS) { say("[display] vkCreateDevice: %d", (int)r); return 0; }
    vkGetDeviceQueue(s_dev, family, 0, &s_queue);

    VkSurfaceCapabilitiesKHR caps;
    r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps);
    if (r != VK_SUCCESS) { say("[display] surface capabilities: %d", (int)r); return 0; }
    VkSurfaceFormatKHR formats[32];
    n = 32;
    r = vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &n, formats);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0) { say("[display] surface formats: %d", (int)r); return 0; }
    VkSurfaceFormatKHR format = formats[0];
    for (uint32_t i = 0; i < n; i++)
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM) { format = formats[i]; break; }
    s_extent = caps.currentExtent;
    if (s_extent.width == 0xFFFFFFFFu) ps3_console_display_size(&s_extent.width, &s_extent.height);

    VkSwapchainCreateInfoKHR sci;
    memset(&sci, 0, sizeof sci);
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = surface;
    sci.minImageCount = caps.minImageCount > 3 ? caps.minImageCount : 3;
    if (caps.maxImageCount && sci.minImageCount > caps.maxImageCount) sci.minImageCount = caps.maxImageCount;
    sci.imageFormat = format.format; sci.imageColorSpace = format.colorSpace;
    sci.imageExtent = s_extent;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sci.clipped = VK_TRUE;
    r = vkCreateSwapchainKHR(s_dev, &sci, NULL, &s_swap);
    if (r != VK_SUCCESS) { say("[display] vkCreateSwapchainKHR: %d", (int)r); return 0; }
    s_image_count = 8;
    r = vkGetSwapchainImagesKHR(s_dev, s_swap, &s_image_count, s_images);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || s_image_count == 0) { say("[display] swap chain images: %d", (int)r); return 0; }
    for (uint32_t i = 0; i < s_image_count; i++) {
        VkImageViewCreateInfo vci;
        memset(&vci, 0, sizeof vci);
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = s_images[i]; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = format.format;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount = 1; vci.subresourceRange.layerCount = 1;
        if (vkCreateImageView(s_dev, &vci, NULL, &s_views[i]) != VK_SUCCESS) { say("[display] an image view failed"); return 0; }
    }

    VkCommandPoolCreateInfo pci;
    memset(&pci, 0, sizeof pci);
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = family;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (vkCreateCommandPool(s_dev, &pci, NULL, &pool) != VK_SUCCESS) return 0;
    VkCommandBufferAllocateInfo cai;
    memset(&cai, 0, sizeof cai);
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(s_dev, &cai, &s_cmd) != VK_SUCCESS) return 0;
    VkSemaphoreCreateInfo semaphore_info;
    memset(&semaphore_info, 0, sizeof semaphore_info);
    semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkFenceCreateInfo fence_info;
    memset(&fence_info, 0, sizeof fence_info);
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateSemaphore(s_dev, &semaphore_info, NULL, &s_acquired) != VK_SUCCESS ||
        vkCreateSemaphore(s_dev, &semaphore_info, NULL, &s_rendered) != VK_SUCCESS ||
        vkCreateFence(s_dev, &fence_info, NULL, &s_fence) != VK_SUCCESS) return 0;
    say("[display] %ux%u, %u swap chain images, format %d", s_extent.width, s_extent.height, s_image_count, (int)format.format);
    return 1;
}

static void rect_add(VkClearAttachment* attachments, VkClearRect* rects, uint32_t* count,
                     int32_t x, int32_t y, uint32_t w, uint32_t h, float r, float g, float b)
{
    VkClearAttachment* a = &attachments[*count];
    VkClearRect* c = &rects[*count];
    memset(a, 0, sizeof *a); memset(c, 0, sizeof *c);
    a->aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    a->clearValue.color.float32[0] = r; a->clearValue.color.float32[1] = g;
    a->clearValue.color.float32[2] = b; a->clearValue.color.float32[3] = 1.0f;
    c->rect.offset.x = x; c->rect.offset.y = y; c->rect.extent.width = w; c->rect.extent.height = h;
    c->layerCount = 1;
    (*count)++;
}

static void barrier(VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
                    VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage)
{
    VkImageMemoryBarrier b;
    memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = src; b.dstAccessMask = dst;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(s_cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}

/* One frame: the bars, the moving square, the Cross square. */
static int display_frame(unsigned frame)
{
    uint32_t index = 0;
    VkResult r = vkAcquireNextImageKHR(s_dev, s_swap, UINT64_MAX, s_acquired, VK_NULL_HANDLE, &index);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { say("[display] vkAcquireNextImageKHR: %d", (int)r); return 0; }
    vkResetCommandBuffer(s_cmd, 0);
    VkCommandBufferBeginInfo begin;
    memset(&begin, 0, sizeof begin);
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s_cmd, &begin);
    barrier(s_images[index], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

    VkRenderingAttachmentInfo colour;
    memset(&colour, 0, sizeof colour);
    colour.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    colour.imageView = s_views[index];
    colour.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    colour.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    colour.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colour.clearValue.color.float32[0] = 0.04f; colour.clearValue.color.float32[1] = 0.04f;
    colour.clearValue.color.float32[2] = 0.07f; colour.clearValue.color.float32[3] = 1.0f;
    VkRenderingInfo rendering;
    memset(&rendering, 0, sizeof rendering);
    rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea.extent = s_extent;
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &colour;
    vkCmdBeginRendering(s_cmd, &rendering);

    VkClearAttachment attachments[T_COUNT + 2];
    VkClearRect rects[T_COUNT + 2];
    uint32_t count = 0;
    const uint32_t w = s_extent.width, h = s_extent.height;
    const uint32_t slot = w / (T_COUNT + 1), bar = slot * 3 / 4;
    for (int i = 0; i < T_COUNT; i++) {
        static const float colours[5][3] = {
            { 0.25f, 0.25f, 0.25f },   /* not run */
            { 0.95f, 0.80f, 0.10f },   /* running */
            { 0.10f, 0.75f, 0.20f },   /* passed */
            { 0.90f, 0.10f, 0.10f },   /* failed */
            { 0.15f, 0.35f, 0.85f },   /* skipped */
        };
        const float* c = colours[s_state[i]];
        rect_add(attachments, rects, &count, (int32_t)(slot / 2 + (uint32_t)i * slot), (int32_t)(h / 4), bar, h / 3,
                 c[0], c[1], c[2]);
    }
    const uint32_t square = h / 20;
    rect_add(attachments, rects, &count, (int32_t)((frame * 8u) % (w - square)), (int32_t)(h - square * 2), square, square,
             0.9f, 0.9f, 0.9f);
    const float lit = s_cross_held ? 1.0f : 0.2f;
    rect_add(attachments, rects, &count, (int32_t)(w / 2 - square), (int32_t)(h - square * 5), square * 2, square * 2,
             lit * 0.3f, lit * 0.6f, lit);
    for (uint32_t i = 0; i < count; i++) vkCmdClearAttachments(s_cmd, 1, &attachments[i], 1, &rects[i]);
    vkCmdEndRendering(s_cmd);

    barrier(s_images[index], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    vkEndCommandBuffer(s_cmd);

    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit;
    memset(&submit, 0, sizeof submit);
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = 1; submit.pWaitSemaphores = &s_acquired; submit.pWaitDstStageMask = &wait_stage;
    submit.commandBufferCount = 1; submit.pCommandBuffers = &s_cmd;
    submit.signalSemaphoreCount = 1; submit.pSignalSemaphores = &s_rendered;
    r = vkQueueSubmit(s_queue, 1, &submit, s_fence);
    if (r != VK_SUCCESS) { say("[display] vkQueueSubmit: %d", (int)r); return 0; }
    VkPresentInfoKHR present;
    memset(&present, 0, sizeof present);
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.waitSemaphoreCount = 1; present.pWaitSemaphores = &s_rendered;
    present.swapchainCount = 1; present.pSwapchains = &s_swap; present.pImageIndices = &index;
    r = vkQueuePresentKHR(s_queue, &present);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { say("[display] vkQueuePresentKHR: %d", (int)r); return 0; }
    vkWaitForFences(s_dev, 1, &s_fence, VK_TRUE, UINT64_MAX);
    vkResetFences(s_dev, 1, &s_fence);
    return 1;
}

static void pad_poll(void)
{
    ps3_console_pad pad;
    if (!ps3_console_pad_read(0, &pad)) { s_cross_held = 0; return; }
    if (!s_pad_seen) {
        s_pad_seen = 1;
        say("[pad] a controller of kind %d answers: buttons 0x%04x, sticks %u,%u %u,%u, triggers %u,%u", pad.kind,
            pad.buttons, pad.lx, pad.ly, pad.rx, pad.ry, pad.l2, pad.r2);
    }
    static unsigned last;
    if (pad.buttons != last) { say("[pad] buttons 0x%04x", pad.buttons); last = pad.buttons; }
    s_cross_held = (pad.buttons & PS3_CONSOLE_PAD_CROSS) != 0;
    if (pad.buttons & PS3_CONSOLE_PAD_START) s_options_pressed = 1;
    ps3_console_pad_rumble(0, 0, s_cross_held ? 160 : 0);
}

int main(int argc, char** argv)
{
    (void)argc; (void)argv;
    ps3_console_init("selftest");
    say("[selftest] ps3recomp console self-test starts; data in %s", ps3_console_data_dir());
    s_no_faults = getenv("SELFTEST_NO_FAULTS") != NULL;

    HANDLE tests = CreateThread(NULL, (SIZE_T)8 << 20, tests_thread, NULL, 0, NULL);
    if (!tests) { say("[selftest] the test thread could not be created: running the tests here"); tests_thread(NULL); }

    double linger = 45.0;
    { const char* e = getenv("SELFTEST_SECONDS"); if (e && atof(e) >= 0.0) linger = atof(e); }
    s_state[T_DISPLAY] = S_RUNNING;
    const int have_display = display_open();
    if (!have_display) finish(T_DISPLAY, 0);
    double done_at = 0.0, first_frame = 0.0, frame_120 = 0.0;
    int end_asked = 0;
    for (;;) {
        pad_poll();
        if (ps3_console_pump()) { say("[selftest] the system asks the title to end"); break; }
        if (have_display && s_state[T_DISPLAY] != S_FAIL) {
            if (s_frames == 0) ps3_console_first_frame();
            if (!display_frame(s_frames)) finish(T_DISPLAY, 0);
            else {
                const unsigned n = ++s_frames;
                if (n == 1) first_frame = now_s();
                if (n == 121) {
                    frame_120 = now_s();
                    say("[display] 120 frames presented in %.2f s (%.2f ms a frame)", frame_120 - first_frame,
                        (frame_120 - first_frame) * 1000.0 / 120.0);
                    finish(T_DISPLAY, 1);
                }
            }
        } else {
            nap_ms(16);
        }
        if (s_tests_done && done_at == 0.0) done_at = now_s();
        if (s_options_pressed && !end_asked) { end_asked = 1; say("[selftest] OPTIONS pressed"); }
        if (done_at != 0.0 && (end_asked || now_s() - done_at >= linger) &&
            (!have_display || s_state[T_DISPLAY] != S_RUNNING)) break;
    }
    int failed = 0;
    for (int i = 0; i < T_COUNT; i++) failed += s_state[i] == S_FAIL;
    char summary[256] = "";
    for (int i = 0; i < T_COUNT; i++) {
        static const char* const words[5] = { "not run", "running", "passed", "FAILED", "skipped" };
        char one[40];
        snprintf(one, sizeof one, "%s%s %s", i ? ", " : "", s_names[i], words[s_state[i]]);
        strncat(summary, one, sizeof summary - strlen(summary) - 1);
    }
    say("[selftest] result: %s", summary);
    say("[selftest] %s; %u frames presented", failed ? "SOME TESTS FAILED" : "all tests that ran passed", s_frames);
    if (s_dev) vkDeviceWaitIdle(s_dev);
    ps3_console_exit(failed ? 1 : 0);
    return 0;
}
