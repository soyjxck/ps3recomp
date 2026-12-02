/*
 * ps3recomp - the PlayStation 5 as the host: the process, memory, threads.
 *
 * A homebrew title built with the payload SDK and its platform layer
 * (libps5platform: the ps5platform headers), which this file is written
 * against. What the console does, as that layer's probe measured it:
 *
 *   - an anonymous mapping and libc's heap come out of the title's flexible
 *     memory (448 MiB); direct memory (12 GiB) is physical memory a title
 *     allocates and maps at an address of its choosing, in 64 KiB units, with
 *     16 KiB pages for protection. Nothing the kernel hands out is cleared;
 *   - a mapping with no address can land in the Vulkan driver's window, so
 *     everything is mapped inside a range reserved first;
 *   - a read or write of a reserved address raises SIGSEGV with that address,
 *     and a handler can return to the instruction;
 *   - a thread starts with denormals flushed (MXCSR 0x9fe0), and a thread
 *     created with no size has a 64 KiB stack;
 *   - a title ends by asking the shell to close it; exit() is reported as a
 *     crash.
 *
 * Guest memory is committed 64 KiB at a time on first touch (console_vm.c),
 * which would be tens of thousands of mappings: so direct memory is taken in
 * slabs and mapped a 2 MiB granule at a time, each granule inaccessible until
 * its units are committed.
 */
#if defined(__PROSPERO__)

#include "../host_console.h"

#include <ps5platform/fp.h>
#include <ps5platform/kernel.h>
#include <ps5platform/klog.h>
#include <ps5platform/shm.h>

#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

int sceSystemServiceHideSplashScreen(void);
int sceSystemServiceLoadExec(const char* path, const char* const* argv);
int sceKernelUsleep(uint32_t microseconds);

/* ---- the process ------------------------------------------------------------ */

static int s_log_open;   /* standard output is the log file in the title's folder */

void ps3_console_init(const char* title)
{
    static char prefix[64];
    snprintf(prefix, sizeof prefix, "[%s] ", title && *title ? title : "ps3recomp");
    ps5_fp_ieee();
    /* What the title makes (its saves, its settings, its caches) is fetched
     * and replaced over FTP, by another process: no permission is held back. */
    umask(0);
    /* Nothing reads a title's standard error: into the kernel log with it. */
    const int captured = ps5_klog_capture_stderr(prefix);
    /* Standard output has no reader either; a file in the title's folder
     * survives the run and can be fetched over FTP. */
    char path[256];
    snprintf(path, sizeof path, "%s%s.log", ps3_console_data_dir(), title && *title ? title : "ps3recomp");
    if (freopen(path, "w", stdout)) {
        setvbuf(stdout, NULL, _IOLBF, 0);
        chmod(path, 0666);   /* the FTP server is another process: it has to be let in */
        s_log_open = 1;
    }
    fprintf(stderr, "starts (standard error to the kernel log: %s; standard output: %s)\n",
            captured == 0 ? "yes" : "no", path);
    fflush(stderr);
}

/* host_console.h. The kernel log is read with a debugger's tools; the log
 * file is fetched with what copied the title over. From here both streams are
 * the one that writes the file, a line at a time, so their lines stay in the
 * order they were written (two streams on one file would each write at its
 * own place). The kernel log keeps what was said before this. */
void ps3_console_log_stderr(void)
{
    if (!s_log_open) return;
    fprintf(stderr, "standard error goes to the log file from here\n");
    fflush(stderr);
    stderr = stdout;
}

const char* ps3_console_data_dir(void) { return "/app0/"; }

void ps3_console_exit(int code)
{
    fprintf(stderr, "exit status %d: asking the shell to close the title\n", code);
    fflush(NULL);
    (void)sceSystemServiceLoadExec("exit", NULL);
    for (;;) sceKernelUsleep(100000);   /* the shell closes the title when it gets to it */
}

/* What the title's C runtime calls when main returns. */
void catchReturnFromMain(int status) { ps3_console_exit(status); }

/* exit() itself, which a title's link wraps (tools/ps5/link-title.sh): the
 * console reports a process that exits as a crash. */
void __wrap_exit(int code) { ps3_console_exit(code); }

void ps3_console_first_frame(void)
{
    /* The shell's splash covers the title's frames until it is dismissed. */
    (void)sceSystemServiceHideSplashScreen();
}

int ps3_console_pump(void) { return 0; }

/* A title's threads run on CPUs 0 to 12, whatever sysconf answers (16). */
int ps3_console_cpu_count(void) { return 13; }

/* ---- threads ---------------------------------------------------------------- */

/* A stack is direct memory, all of it at once. A guest thread asks for
 * 256 MB as it does on a desktop, where only what it touches is ever backed:
 * PS3_CONSOLE_STACK_MB caps a request (default 32). */
size_t ps3_console_thread_stack(size_t requested)
{
    static size_t cap;
    if (requested == 0) return 0;
    /* read at the first sized request, not before: a port's settings file may set it */
    if (!cap) {
        const char* e = getenv("PS3_CONSOLE_STACK_MB");
        long mb = e ? atol(e) : 0;
        if (mb < 1 || mb > 1024) mb = 32;
        cap = (size_t)mb << 20;
    }
    if (requested < ((size_t)2 << 20)) requested = (size_t)2 << 20;   /* the lifted code's frames are large */
    return requested > cap ? cap : requested;
}

void ps3_console_thread_enter(void) { ps5_fp_ieee(); }

/* The stacks themselves. The C library takes a stack it is asked to size from
 * flexible memory, which a few dozen guest threads would use up: these are
 * direct memory mapped above an inaccessible 64 KiB, so running off the end
 * faults. A thread gives its stack back while it is still on it, so a stack
 * returned is kept aside for two seconds before another thread may have it;
 * none goes back to the system. */
#define STACK_SLOTS    256
#define STACK_GUARD    PS5_KERNEL_DIRECT_ALIGNMENT
#define STACK_COOL_MS  2000u

static struct { void* stack; size_t bytes; uint64_t freed_ms; int taken; } s_stacks[STACK_SLOTS];
static volatile char s_stack_busy;

static uint64_t stack_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t ms = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
    return ms ? ms : 1;
}

void* ps3_console_stack_alloc(size_t bytes)
{
    bytes = (bytes + PS5_KERNEL_DIRECT_ALIGNMENT - 1) & ~(PS5_KERNEL_DIRECT_ALIGNMENT - 1);
    const uint64_t now = stack_now_ms();
    int slot = -1;
    while (__atomic_test_and_set(&s_stack_busy, __ATOMIC_ACQUIRE)) sched_yield();
    for (int i = 0; i < STACK_SLOTS; i++) {
        if (s_stacks[i].stack && !s_stacks[i].taken && s_stacks[i].bytes == bytes &&
            now - s_stacks[i].freed_ms >= STACK_COOL_MS) {
            s_stacks[i].taken = 1;
            void* stack = s_stacks[i].stack;
            __atomic_clear(&s_stack_busy, __ATOMIC_RELEASE);
            return stack;
        }
        if (slot < 0 && !s_stacks[i].stack && !s_stacks[i].taken) slot = i;
    }
    if (slot >= 0) s_stacks[slot].taken = 1;   /* the slot is this call's while it maps */
    __atomic_clear(&s_stack_busy, __ATOMIC_RELEASE);
    if (slot < 0) return NULL;

    void* base = NULL;
    int64_t start = -1;
    void* stack = NULL;
    if (ps5_vrange_reserve(bytes + STACK_GUARD, NULL, 0, &base) == 0 && base) {
        if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), bytes, PS5_KERNEL_DIRECT_ALIGNMENT,
                                          PS5_KERNEL_DIRECT_TYPE_CPU, &start) == 0) {
            void* mapped = (char*)base + STACK_GUARD;
            if (sceKernelMapDirectMemory(&mapped, bytes, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE,
                                         PS5_KERNEL_MAP_FIXED, start, PS5_KERNEL_PAGE_SIZE) == 0 &&
                mapped == (void*)((char*)base + STACK_GUARD))
                stack = mapped;
            else
                sceKernelReleaseDirectMemory(start, bytes);
        }
        if (!stack) ps5_vrange_release(base, bytes + STACK_GUARD);
    }
    while (__atomic_test_and_set(&s_stack_busy, __ATOMIC_ACQUIRE)) sched_yield();
    if (stack) { s_stacks[slot].stack = stack; s_stacks[slot].bytes = bytes; s_stacks[slot].freed_ms = 0; }
    else s_stacks[slot].taken = 0;
    __atomic_clear(&s_stack_busy, __ATOMIC_RELEASE);
    if (!stack) fprintf(stderr, "[threads] no direct memory for a %zu MiB stack\n", bytes >> 20);
    return stack;
}

void ps3_console_stack_free(void* stack, size_t bytes)
{
    (void)bytes;
    const uint64_t now = stack_now_ms();
    while (__atomic_test_and_set(&s_stack_busy, __ATOMIC_ACQUIRE)) sched_yield();
    for (int i = 0; i < STACK_SLOTS; i++)
        if (s_stacks[i].stack == stack) { s_stacks[i].freed_ms = now; s_stacks[i].taken = 0; break; }
    __atomic_clear(&s_stack_busy, __ATOMIC_RELEASE);
}

/* ---- memory ----------------------------------------------------------------- */

#define VM_PAGE     PS5_KERNEL_PAGE_SIZE
#define VM_UNIT     PS5_KERNEL_DIRECT_ALIGNMENT
#define VM_GRANULE  ((size_t)2 << 20)     /* mapped at once */
#define VM_SLAB     ((size_t)64 << 20)    /* direct memory is taken this much at a time */
#define VM_RANGES   600

/* Where a reservation as large as a guest address space goes: the kernel
 * gives 16 GiB at this hint, away from the view area the small ones use. */
#define VM_ARENA_HINT   ((uintptr_t)0x1000000000ull)
#define VM_ARENA_BYTES  ((size_t)1 << 30)
#define VM_ARENA_ALIGN  ((size_t)1 << 32)

typedef struct vm_range {
    uintptr_t base;            /* 0: a free slot */
    size_t    size;
    uintptr_t g0;              /* base, rounded down to a granule */
    uint32_t  granules;
    int64_t*  direct;          /* a granule's direct memory, -1 while it has none */
} vm_range;

static vm_range      s_vm[VM_RANGES];
static volatile char s_vm_busy;
static int64_t       s_slab_at;      /* the next free byte of the current slab */
static size_t        s_slab_left;

static void vm_lock(void)   { while (__atomic_test_and_set(&s_vm_busy, __ATOMIC_ACQUIRE)) sched_yield(); }
static void vm_unlock(void) { __atomic_clear(&s_vm_busy, __ATOMIC_RELEASE); }

size_t ps3_console_page_size(void)   { return VM_PAGE; }
size_t ps3_console_commit_unit(void) { return VM_UNIT; }

static int vm_kprot(int prot)
{
    return ((prot & PS3_CONSOLE_PROT_READ)  ? PS5_KERNEL_PROT_CPU_READ  : 0) |
           ((prot & PS3_CONSOLE_PROT_WRITE) ? PS5_KERNEL_PROT_CPU_WRITE : 0) |
           ((prot & PS3_CONSOLE_PROT_EXEC)  ? PS5_KERNEL_PROT_CPU_EXEC  : 0);
}

static vm_range* vm_find(uintptr_t a)
{
    for (int i = 0; i < VM_RANGES; i++)
        if (s_vm[i].base && a >= s_vm[i].base && a - s_vm[i].base < s_vm[i].size) return &s_vm[i];
    return NULL;
}

/* Direct memory for a granule. Call with the lock held. */
static int64_t vm_direct_take(size_t bytes)
{
    if (bytes > s_slab_left) {
        /* what is left of the old slab is too small for a granule: it stays unused */
        int64_t start = -1;
        if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), VM_SLAB, VM_GRANULE,
                                          PS5_KERNEL_DIRECT_TYPE_CPU, &start) != 0)
            return -1;
        s_slab_at = start; s_slab_left = VM_SLAB;
    }
    const int64_t at = s_slab_at;
    s_slab_at += (int64_t)bytes; s_slab_left -= bytes;
    return at;
}

/* The part of granule `gi` that lies in the range. */
static void vm_granule_span(const vm_range* r, uint32_t gi, uintptr_t* lo, uintptr_t* hi)
{
    uintptr_t a = r->g0 + (uintptr_t)gi * VM_GRANULE, b = a + VM_GRANULE;
    if (a < r->base) a = r->base;
    if (b > r->base + r->size) b = r->base + r->size;
    *lo = a; *hi = b;
}

void* ps3_console_vm_reserve(void* at, size_t bytes, size_t alignment)
{
    if (bytes == 0 || (bytes & (VM_UNIT - 1))) return NULL;
    void* base = NULL;
    if (at) {
        if (ps5_vrange_reserve_at(at, bytes) != 0) return NULL;
        base = at;
    } else {
        /* A guest address space goes on a 4 GiB boundary, so a host pointer
         * into it truncates to its guest address, and where the kernel has
         * the room: asked for exactly, a boundary at a time from the hint,
         * which leaves the alignment the kernel would accept out of it. */
        if (bytes >= VM_ARENA_BYTES) {
            for (unsigned step = 0; step < 64 && !base; step++) {
                void* want = (void*)(VM_ARENA_HINT + (uintptr_t)step * VM_ARENA_ALIGN);
                if (ps5_vrange_reserve_at(want, bytes) == 0) base = want;
            }
        }
        if (!base && (ps5_vrange_reserve(bytes, NULL, alignment, &base) != 0 || !base))
            return NULL;
    }
    const uintptr_t g0 = (uintptr_t)base & ~(uintptr_t)(VM_GRANULE - 1);
    const uint32_t granules = (uint32_t)(((uintptr_t)base + bytes - g0 + VM_GRANULE - 1) / VM_GRANULE);
    int64_t* direct = (int64_t*)malloc((size_t)granules * sizeof *direct);
    vm_range* r = NULL;
    if (direct) {
        for (uint32_t i = 0; i < granules; i++) direct[i] = -1;
        vm_lock();
        for (int i = 0; i < VM_RANGES && !r; i++)
            if (!s_vm[i].base) r = &s_vm[i];
        if (r) {
            r->size = bytes; r->g0 = g0; r->granules = granules;
            r->direct = direct;
            r->base = (uintptr_t)base;
        }
        vm_unlock();
    }
    if (!r) {
        free(direct);
        ps5_vrange_release(base, bytes);
        return NULL;
    }
    return base;
}

int ps3_console_vm_release(void* base, size_t bytes)
{
    vm_range gone;
    memset(&gone, 0, sizeof gone);
    vm_lock();
    vm_range* r = vm_find((uintptr_t)base);
    if (r && r->base == (uintptr_t)base && r->size == bytes) {
        gone = *r;
        r->size = 0; r->direct = NULL;
        r->base = 0;
    }
    vm_unlock();
    if (!gone.base) return -1;
    /* The range goes with its mappings; then their memory. */
    const int rc = ps5_vrange_release(base, bytes);
    for (uint32_t gi = 0; gi < gone.granules; gi++) {
        if (gone.direct[gi] < 0) continue;
        uintptr_t lo, hi;
        vm_granule_span(&gone, gi, &lo, &hi);
        sceKernelReleaseDirectMemory(gone.direct[gi], hi - lo);
    }
    free(gone.direct);
    return rc;
}

int ps3_console_vm_commit(void* address, size_t bytes, int prot)
{
    const uintptr_t a0 = (uintptr_t)address;
    if ((a0 & (VM_UNIT - 1)) || (bytes & (VM_UNIT - 1)) || bytes == 0) return -1;
    int rc = 0;
    vm_lock();
    vm_range* r = vm_find(a0);
    if (!r || a0 + bytes > r->base + r->size) { vm_unlock(); return -1; }
    for (uintptr_t u = a0; rc == 0 && u < a0 + bytes; u += VM_UNIT) {
        const uint32_t gi = (uint32_t)((u - r->g0) / VM_GRANULE);
        if (r->direct[gi] < 0) {
            uintptr_t lo, hi;
            vm_granule_span(r, gi, &lo, &hi);
            const int64_t start = vm_direct_take(hi - lo);
            if (start < 0) { rc = -1; break; }
            void* mapped = (void*)lo;
            rc = sceKernelMapDirectMemory(&mapped, hi - lo, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE,
                                          PS5_KERNEL_MAP_FIXED, start, VM_PAGE);
            if (rc == 0 && mapped != (void*)lo) { sceKernelMunmap(mapped, hi - lo); rc = -1; }
            if (rc != 0) break;   /* the slab keeps the bytes: a failure here is the end of the pool */
            r->direct[gi] = start;
            /* nothing of the granule is committed yet */
            rc = sceKernelMprotect((void*)lo, hi - lo, 0);
            if (rc != 0) break;
        }
        /* The unit is opened and cleared: what the kernel gave is not, and
         * neither is a unit that was committed before. */
        const int kprot = vm_kprot(prot);
        rc = sceKernelMprotect((void*)u, VM_UNIT, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE);
        if (rc != 0) break;
        memset((void*)u, 0, VM_UNIT);
        if (kprot != (PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE))
            rc = sceKernelMprotect((void*)u, VM_UNIT, kprot);
    }
    vm_unlock();
    return rc == 0 ? 0 : -1;
}

int ps3_console_vm_decommit(void* address, size_t bytes)
{
    const uintptr_t a0 = (uintptr_t)address;
    if ((a0 & (VM_UNIT - 1)) || (bytes & (VM_UNIT - 1)) || bytes == 0) return -1;
    vm_lock();
    vm_range* r = vm_find(a0);
    if (!r || a0 + bytes > r->base + r->size) { vm_unlock(); return -1; }
    /* The granule stays mapped: the units are closed, and cleared when they
     * are next committed. */
    const int rc = sceKernelMprotect((void*)a0, bytes, 0);
    vm_unlock();
    return rc == 0 ? 0 : -1;
}

int ps3_console_vm_protect(void* address, size_t bytes, int prot)
{
    return sceKernelMprotect(address, bytes, vm_kprot(prot)) == 0 ? 0 : -1;
}

int ps3_console_vm_query(void* address, void** start, void** end, int* prot)
{
    uint32_t kprot = 0;
    if (sceKernelQueryMemoryProtection(address, start, end, &kprot) != 0) return 0;
    *prot = ((kprot & PS5_KERNEL_PROT_CPU_READ)  ? PS3_CONSOLE_PROT_READ  : 0) |
            ((kprot & PS5_KERNEL_PROT_CPU_WRITE) ? PS3_CONSOLE_PROT_WRITE : 0) |
            ((kprot & PS5_KERNEL_PROT_CPU_EXEC)  ? PS3_CONSOLE_PROT_EXEC  : 0);
    return 1;
}

#else
typedef int ps3recomp_ps5_host_unused;
#endif /* __PROSPERO__ */
