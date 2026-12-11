/*
 * ps3recomp - the PlayStation 5 host's memory code on a stand-in for its kernel.
 *
 * Nobody can run a console in a test. The kernel calls ps5_host.c makes are
 * played here by Linux ones, with the console's rules where they matter to
 * that code:
 *
 *   - direct memory is a file in memory. What is handed out is dirty (every
 *     byte 0xCC), and so is what is given back: the console clears nothing;
 *   - a reservation is an inaccessible mapping, and direct memory is mapped
 *     at a fixed address inside one (a map anywhere else is counted, and
 *     fails the test); the same direct memory may be mapped at any number of
 *     addresses, as the console allows;
 *   - the kernel is slow to return from a call that opens memory (a map or a
 *     protection change that grants access): the moment after a unit becomes
 *     accessible is as long here as a busy console could make it, so a host
 *     that opened memory before it was clear would be caught at it.
 *
 * The test drives the code the way a title does: through console_vm.c's
 * VirtualAlloc family, with a vectored handler that commits a guest arena on
 * first touch, from eight threads that all touch the same 64 KiB unit at the
 * same moment, each at addresses of its own. A thread must read zero where it
 * has not written and its own value where it has: a unit opened before it was
 * cleared shows as a dirty read, or as a store that was cleared away. Then
 * the same for units that were decommitted, and for single pages committed
 * and decommitted inside a unit.
 *
 * Built and run by tools/ps5/test_vm.sh (Linux x86-64; the payload SDK's
 * ps5platform headers are needed, nothing of it is linked). What it cannot
 * say is whether the console's kernel behaves as the stand-in does.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../../win32_compat.h"
#include "../../host_console.h"

#include <ps5platform/kernel.h>
#include <ps5platform/shm.h>

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <xmmintrin.h>

/* ---- the stand-in kernel -------------------------------------------------------- */

#define DMEM_BYTES  ((size_t)3 << 30)
#define KPAGE       ((size_t)0x4000)
#define RESERVES    256

static int             s_dmem_fd = -1;
static int64_t         s_dmem_next;            /* a bump allocator: nothing released is handed out again */
static pthread_mutex_t s_kernel_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uintptr_t at; size_t len; } s_reserved[RESERVES];
static unsigned        s_unfixed_maps, s_outside_maps, s_bad_calls;
static volatile int    s_dawdle_us = 150;      /* how long an opening call takes to return */

static void kernel_start(void)
{
    s_dmem_fd = memfd_create("direct memory", 0);
    if (s_dmem_fd < 0 || ftruncate(s_dmem_fd, (off_t)DMEM_BYTES) != 0) { perror("memfd"); exit(2); }
}

static void dmem_fill(int64_t start, size_t len, int byte)
{
    void* p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, s_dmem_fd, start);
    if (p == MAP_FAILED) { perror("direct memory"); exit(2); }
    memset(p, byte, len);
    munmap(p, len);
}

static void dawdle(void)
{
    const int us = s_dawdle_us;
    if (us <= 0) return;
    struct timespec t = { 0, (long)us * 1000L };
    nanosleep(&t, NULL);
}

static void reserved_note(uintptr_t at, size_t len)
{
    pthread_mutex_lock(&s_kernel_lock);
    for (int i = 0; i < RESERVES; i++)
        if (!s_reserved[i].len) { s_reserved[i].at = at; s_reserved[i].len = len; break; }
    pthread_mutex_unlock(&s_kernel_lock);
}

static int reserved_covers(uintptr_t at, size_t len)
{
    int inside = 0;
    pthread_mutex_lock(&s_kernel_lock);
    for (int i = 0; i < RESERVES && !inside; i++)
        inside = s_reserved[i].len && at >= s_reserved[i].at && at + len <= s_reserved[i].at + s_reserved[i].len;
    pthread_mutex_unlock(&s_kernel_lock);
    return inside;
}

/* Inaccessible address space at `hint` or wherever there is room, aligned. */
static void* reserve_anywhere(void* hint, size_t len, size_t alignment)
{
    if (alignment < KPAGE) alignment = KPAGE;
    uint8_t* raw = (uint8_t*)mmap(hint, len + alignment, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (raw == MAP_FAILED) return NULL;
    const uintptr_t a = ((uintptr_t)raw + alignment - 1) & ~(uintptr_t)(alignment - 1);
    if (a > (uintptr_t)raw) munmap(raw, a - (uintptr_t)raw);
    munmap((void*)(a + len), (uintptr_t)raw + len + alignment - (a + len));
    reserved_note(a, len);
    return (void*)a;
}

int32_t sceKernelReserveVirtualRange(void** address, size_t length, int flags, size_t alignment)
{
    if (!address || length == 0 || (length & (KPAGE - 1))) { s_bad_calls++; return -1; }
    if (flags & PS5_KERNEL_MAP_FIXED) {
        /* exactly there, in place of what is there */
        void* p = mmap(*address, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
        if (p == MAP_FAILED) return -1;
        if (!reserved_covers((uintptr_t)p, length)) reserved_note((uintptr_t)p, length);
        return 0;
    }
    void* p = reserve_anywhere(*address, length, alignment);
    if (!p) return -1;
    *address = p;
    return 0;
}

int64_t sceKernelGetDirectMemorySize(void) { return (int64_t)DMEM_BYTES; }

int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment,
                                      int memory_type, int64_t* physical_start)
{
    (void)search_start; (void)memory_type;
    if (alignment < KPAGE) alignment = KPAGE;
    pthread_mutex_lock(&s_kernel_lock);
    const int64_t at = (s_dmem_next + (int64_t)alignment - 1) & ~((int64_t)alignment - 1);
    const int ok = at + (int64_t)length <= search_end && at + (int64_t)length <= (int64_t)DMEM_BYTES;
    if (ok) s_dmem_next = at + (int64_t)length;
    pthread_mutex_unlock(&s_kernel_lock);
    if (!ok) return -1;
    dmem_fill(at, length, 0xCC);            /* what the last owner left */
    *physical_start = at;
    return 0;
}

int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length)
{
    dmem_fill(start, length, 0xDD);
    return 0;
}

int32_t sceKernelMapDirectMemory(void** address, size_t length, int protection, int flags, int64_t direct_start,
                                 size_t alignment)
{
    (void)alignment;
    const uintptr_t at = (uintptr_t)*address;
    if (!(flags & PS5_KERNEL_MAP_FIXED)) { __atomic_add_fetch(&s_unfixed_maps, 1, __ATOMIC_RELAXED); return -1; }
    if (!reserved_covers(at, length)) __atomic_add_fetch(&s_outside_maps, 1, __ATOMIC_RELAXED);
    void* p = mmap((void*)at, length, protection & 3, MAP_SHARED | MAP_FIXED, s_dmem_fd, direct_start);
    if (p == MAP_FAILED) return -1;
    if (protection & 3) dawdle();
    return 0;
}

int32_t sceKernelMprotect(const void* address, size_t length, int protection)
{
    if (((uintptr_t)address & (KPAGE - 1)) || (length & (KPAGE - 1))) { s_bad_calls++; return -1; }
    if (mprotect((void*)address, length, protection & 3) != 0) return -1;
    if (protection & 3) dawdle();
    return 0;
}

int32_t sceKernelMunmap(void* address, size_t length)
{
    pthread_mutex_lock(&s_kernel_lock);
    for (int i = 0; i < RESERVES; i++)   /* a whole reservation given back is one no longer */
        if (s_reserved[i].len && s_reserved[i].at == (uintptr_t)address && s_reserved[i].len == length) s_reserved[i].len = 0;
    pthread_mutex_unlock(&s_kernel_lock);
    return munmap(address, length) == 0 ? 0 : -1;
}

int32_t sceKernelQueryMemoryProtection(void* address, void** start, void** end, uint32_t* protection)
{
    (void)address; (void)start; (void)end; (void)protection;
    return -1;
}

int sceKernelUsleep(uint32_t microseconds) { usleep(microseconds); return 0; }
/* the thread priorities ps5_host.c sets, the heap's budget and the log's
 * buffering (ps3_console_init, which the test does not call): not this
 * test's concern, but ps5_host.c must link */
int scePthreadGetprio(pthread_t thread, int* prio) { (void)thread; *prio = 700; return 0; }
int scePthreadSetprio(pthread_t thread, int prio) { (void)thread; (void)prio; return 0; }
int32_t sceKernelAvailableFlexibleMemorySize(size_t* available) { *available = 0; return 0; }
int32_t sceKernelConfiguredFlexibleMemorySize(size_t* configured) { *configured = 0; return 0; }
void ps3_stdio_init(void) { }
int sceSystemServiceHideSplashScreen(void) { return 0; }
int sceSystemServiceLoadExec(const char* path, const char* const* argv) { (void)path; (void)argv; _exit(3); }

/* the platform layer's part */
void ps5_fp_ieee(void) { _mm_setcsr(0x1F80u); }
int  ps5_klog_capture_stderr(const char* prefix) { (void)prefix; return 0; }

int ps5_vrange_reserve(size_t bytes, void* hint, size_t alignment, void** base)
{
    void* p = reserve_anywhere(hint, (bytes + KPAGE - 1) & ~(KPAGE - 1), alignment ? alignment : PS5_KERNEL_DIRECT_ALIGNMENT);
    if (!p) return -1;
    *base = p;
    return 0;
}

int ps5_vrange_reserve_at(void* address, size_t bytes)
{
    void* p = mmap(address, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return -1;
    if (p != address) { munmap(p, bytes); return -1; }
    reserved_note((uintptr_t)p, bytes);
    return 0;
}

int ps5_vrange_release(void* base, size_t bytes) { return sceKernelMunmap(base, bytes); }

/* ---- the test -------------------------------------------------------------------- */

#define ARENA_BYTES ((size_t)0x100010000ull)   /* a guest address space, as a port reserves it */
#define UNIT        ((size_t)0x10000)
#define PAGE        ((size_t)0x4000)
#define THREADS     8
#define SLOTS       6                           /* words a thread uses in a unit, on different pages */

static uint8_t*      s_arena;
static volatile LONG s_commits, s_reopens, s_failures;

static LONG WINAPI arena_fault(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    const uintptr_t base = (uintptr_t)s_arena;
    if (!base || fault < base || fault - base >= ARENA_BYTES) return EXCEPTION_CONTINUE_SEARCH;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery((void*)fault, &mi, sizeof mi)) return EXCEPTION_CONTINUE_SEARCH;
    if (mi.State == MEM_RESERVE) {
        if (!VirtualAlloc((void*)(fault & ~(uintptr_t)(UNIT - 1)), UNIT, MEM_COMMIT, PAGE_READWRITE))
            return EXCEPTION_CONTINUE_SEARCH;
        InterlockedIncrement(&s_commits);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (mi.State == MEM_COMMIT) {
        if (mi.Protect & PAGE_READWRITE) return EXCEPTION_CONTINUE_EXECUTION;   /* another thread got there first */
        DWORD old;
        if (VirtualProtect((void*)(fault & ~(uintptr_t)(PAGE - 1)), PAGE, PAGE_READWRITE, &old)) {
            InterlockedIncrement(&s_reopens);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void fail(const char* what, uintptr_t at, uint64_t got, uint64_t want)
{
    if (InterlockedIncrement(&s_failures) <= 12)
        fprintf(stderr, "FAIL %s at arena+0x%llx: read 0x%016llx, expected 0x%016llx\n", what,
                (unsigned long long)(at - (uintptr_t)s_arena), (unsigned long long)got, (unsigned long long)want);
}

/* Where thread `t` keeps its word number `k` of a unit: every thread on every
 * page of the unit, no two threads on the same word. */
static volatile uint64_t* slot(size_t unit, int t, int k)
{
    const size_t page = (size_t)(k + t) % (UNIT / PAGE);
    return (volatile uint64_t*)(s_arena + unit * UNIT + page * PAGE + (size_t)(64 * t + 8 * k + 8));
}

static uint64_t value_of(size_t unit, int t, int k, unsigned pass)
{
    return ((uint64_t)unit * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)(t + 1) << 56) ^ ((uint64_t)(k + 1) << 48) ^ (pass + 1u);
}

typedef struct round_plan {
    size_t   unit;        /* the unit every thread touches this round */
    unsigned pass;        /* how often it has been committed before: its values differ each time */
} round_plan;

static pthread_barrier_t s_start, s_done;
static round_plan        s_plan;
static volatile int      s_quit;

static void* toucher(void* arg)
{
    const int t = (int)(intptr_t)arg;
    for (;;) {
        pthread_barrier_wait(&s_start);
        if (s_quit) break;
        const size_t unit = s_plan.unit;
        const unsigned pass = s_plan.pass;
        /* never written since the unit was last committed: zero */
        for (int k = 0; k < SLOTS; k++) {
            volatile uint64_t* p = slot(unit, t, k);
            const uint64_t was = *p;
            if (was != 0) fail("a word nobody has written is not zero", (uintptr_t)p, was, 0);
            *p = value_of(unit, t, k, pass);
        }
        /* and what was written stays: nothing clears a unit that is in use */
        for (int again = 0; again < 3; again++) {
            for (int k = 0; k < SLOTS; k++) {
                volatile uint64_t* p = slot(unit, t, k);
                const uint64_t got = *p;
                if (got != value_of(unit, t, k, pass)) fail("a stored word changed", (uintptr_t)p, got, value_of(unit, t, k, pass));
            }
            sched_yield();
        }
        pthread_barrier_wait(&s_done);
    }
    return NULL;
}

static void run_round(size_t unit, unsigned pass)
{
    s_plan.unit = unit; s_plan.pass = pass;
    pthread_barrier_wait(&s_start);
    pthread_barrier_wait(&s_done);
    /* every thread's words, read from here once all have gone through */
    for (int t = 0; t < THREADS; t++)
        for (int k = 0; k < SLOTS; k++) {
            volatile uint64_t* p = slot(unit, t, k);
            if (*p != value_of(unit, t, k, pass)) fail("a word is wrong afterwards", (uintptr_t)p, *p, value_of(unit, t, k, pass));
        }
}

int main(void)
{
    kernel_start();
    ps3_console_thread_enter();   /* (not ps3_console_init: its log file is the console's) */
    AddVectoredExceptionHandler(1, arena_fault);
    s_arena = (uint8_t*)VirtualAlloc(NULL, ARENA_BYTES, MEM_RESERVE, PAGE_READWRITE);
    if (!s_arena) { fprintf(stderr, "FAIL the arena could not be reserved\n"); return 1; }
    if ((uintptr_t)s_arena & 0xFFFFFFFFu) { fprintf(stderr, "FAIL the arena is not on a 4 GiB boundary\n"); s_failures++; }
    printf("arena at %p; page %zu, commit unit %zu\n", (void*)s_arena, ps3_console_page_size(), ps3_console_commit_unit());

    pthread_barrier_init(&s_start, NULL, THREADS + 1);
    pthread_barrier_init(&s_done, NULL, THREADS + 1);
    pthread_t threads[THREADS];
    for (int t = 0; t < THREADS; t++) pthread_create(&threads[t], NULL, toucher, (void*)(intptr_t)t);

    /* 1. First touches, all threads on one unit at once: units in granules
     *    of their own (new direct memory each time) and units beside one
     *    already committed (memory mapped before, never opened). */
    enum { ROUNDS = 240 };
    static size_t units[ROUNDS];
    for (int i = 0; i < ROUNDS; i++) {
        const size_t granule = 7 + (size_t)(i / 4) * 31;            /* a 2 MiB granule is 32 units; the arena has 2048 */
        units[i] = granule * 32 + (size_t)(i % 4) * 5 + 3;
        run_round(units[i], 0);
    }
    const LONG commits_first = s_commits;
    printf("first touch: %d units by %d threads at once, %ld commits, %ld failures\n", ROUNDS, THREADS,
           (long)commits_first, (long)s_failures);

    /* 2. Decommitted and touched again: zero again, at once for all. */
    for (int i = 0; i < ROUNDS; i += 2) {
        if (!VirtualFree(s_arena + units[i] * UNIT, UNIT, MEM_DECOMMIT)) { fprintf(stderr, "FAIL a unit could not be decommitted\n"); s_failures++; }
        run_round(units[i], 1);
    }
    printf("recommit: %d units decommitted and touched again, %ld commits in all, %ld failures\n", ROUNDS / 2,
           (long)s_commits, (long)s_failures);

    /* 3. A run of units decommitted in one call, across granules. */
    {
        const size_t first = 40 * 32 - 3, count = 9;      /* straddles the granule boundary at unit 1280 */
        for (size_t u = first; u < first + count; u++) run_round(u, 0);
        if (!VirtualFree(s_arena + first * UNIT, count * UNIT, MEM_DECOMMIT)) { fprintf(stderr, "FAIL a run of units could not be decommitted\n"); s_failures++; }
        for (size_t u = first; u < first + count; u++) run_round(u, 1);
    }

    /* 4. Pages inside a unit, from this thread and by explicit commits (the
     *    handler above commits whole units): a page committed by itself is
     *    zero and its neighbours stay reserved; a page decommitted inside a
     *    unit that keeps another comes back zero and leaves the other alone;
     *    and so do a unit's last pages, with which the unit itself goes. */
    {
        uint8_t* unit = s_arena + (size_t)5000 * UNIT;
        MEMORY_BASIC_INFORMATION mi;
        const struct { int page; const char* what; } zero_checks[] = {
            { 1, "a page committed by itself is not zero" },
            { 2, "a second page committed in a unit is not zero" },
            { 1, "a page decommitted inside a unit did not come back zero" },
            { 2, "a unit whose last pages were decommitted did not come back zero" },
        };
        for (int step = 0; step < 4; step++) {
            uint8_t* page = unit + (size_t)zero_checks[step].page * PAGE;
            if (step == 2) {
                VirtualFree(unit + PAGE, PAGE, MEM_DECOMMIT);          /* the unit keeps page 2 */
                VirtualQuery(unit + PAGE, &mi, sizeof mi);
                if (mi.State != MEM_RESERVE) { fprintf(stderr, "FAIL a decommitted page is not reserved\n"); s_failures++; }
                if (unit[2 * PAGE + 100] != 0xA5) { fprintf(stderr, "FAIL decommitting a page disturbed its neighbour\n"); s_failures++; }
            }
            if (step == 3) {
                VirtualFree(unit + PAGE, 2 * PAGE, MEM_DECOMMIT);      /* its last two: the unit goes */
                VirtualQuery(unit + 2 * PAGE, &mi, sizeof mi);
                if (mi.State != MEM_RESERVE) { fprintf(stderr, "FAIL a decommitted unit is not reserved\n"); s_failures++; }
            }
            if (!VirtualAlloc(page, PAGE, MEM_COMMIT, PAGE_READWRITE)) { fprintf(stderr, "FAIL a page could not be committed\n"); s_failures++; break; }
            for (size_t i = 0; i < PAGE; i += 8)
                if (*(volatile uint64_t*)(page + i)) { fail(zero_checks[step].what, (uintptr_t)(page + i), *(volatile uint64_t*)(page + i), 0); break; }
            if (step == 0) {
                VirtualQuery(unit, &mi, sizeof mi);
                if (mi.State != MEM_RESERVE) { fprintf(stderr, "FAIL the page before a committed page is not reserved\n"); s_failures++; }
            }
            memset(page, zero_checks[step].page == 1 ? 0x5A : 0xA5, PAGE);
        }
    }

    s_quit = 1;
    pthread_barrier_wait(&s_start);
    for (int t = 0; t < THREADS; t++) pthread_join(threads[t], NULL);

    if (s_unfixed_maps || s_outside_maps || s_bad_calls) {
        fprintf(stderr, "FAIL the kernel was asked for %u maps without a fixed address, %u outside a reservation, %u calls "
                "with a size or address that is not whole pages\n", s_unfixed_maps, s_outside_maps, s_bad_calls);
        s_failures++;
    }
    printf("%ld commits, %ld pages reopened, %zu MiB behind the arena, direct memory used %lld MiB\n", (long)s_commits,
           (long)s_reopens, ps3_console_vm_committed() >> 20, (long long)(s_dmem_next >> 20));
    if (s_failures) { printf("ps5_vm_test: FAILED (%ld)\n", (long)s_failures); return 1; }
    printf("ps5_vm_test: passed\n");
    return 0;
}
