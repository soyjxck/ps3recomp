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
 *
 * Memory is never accessible at a guest address before it is zero. A unit is
 * committed by the first thread that faults on it while others run, and a
 * second thread that touches another page of a unit that is open takes no
 * fault: were the unit opened and then cleared, that thread would read what
 * the kernel left there, or have a store it just made cleared away. So what
 * the kernel hands out is cleared through a view of the host's own, at an
 * address no thread knows, before it is mapped where the guest sees it; a
 * commit only opens memory that is zero already; and a decommit closes the
 * units first and clears them through that view again (direct memory can be
 * mapped at any number of addresses), ready for the commit after it.
 *
 * runtime/platform/ps5/tests/ps5_vm_test.c runs this file's memory code on a
 * Linux machine against a stand-in for the console's kernel that hands out
 * dirty memory (tools/ps5/test_vm.sh), which is the one place it has run.
 */
#if defined(__PROSPERO__) || defined(PS3RECOMP_PS5_HOST_TEST)

#include "../host_console.h"
#include "../console_prof.h"
#include "../ps3_stdio.h"

#include <ps5platform/fp.h>
#include <ps5platform/kernel.h>
#include <ps5platform/klog.h>
#include <ps5platform/shm.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int sceSystemServiceHideSplashScreen(void);
int sceSystemServiceLoadExec(const char* path, const char* const* argv);
int sceKernelUsleep(uint32_t microseconds);

/* ---- the process ------------------------------------------------------------ */

static int s_log_open;   /* standard output is the log file in the title's data folder */
static const char* s_data_dir;   /* ps3_console_data_dir, below */
static const char* s_data_why;

void ps3_console_init(const char* title)
{
    static char prefix[64];
    snprintf(prefix, sizeof prefix, "[%s] ", title && *title ? title : "ps3recomp");
    ps5_fp_ieee();
    /* (No umask(0) here, for the files a title makes and an FTP server then
     * replaces: no module a title loads exports umask, and the import would
     * be null. The log below is opened up by name instead.) */
    /* Nothing reads a title's standard error: into the kernel log with it. */
    const int captured = ps5_klog_capture_stderr(prefix);
    /* Standard output has no reader either; a file in the title's folder
     * survives the run and can be fetched over FTP. */
    char path[256], before[256];
    snprintf(path, sizeof path, "%s%s.log", ps3_console_data_dir(), title && *title ? title : "ps3recomp");
    /* The run before this one keeps its log under another name: where the data
     * folder is the console's own (/download0), it can be fetched only while
     * the title runs, so the log of a run that crashed is read during the next. */
    snprintf(before, sizeof before, "%s%s.before.log", ps3_console_data_dir(), title && *title ? title : "ps3recomp");
    (void)rename(path, before);
    if (freopen(path, "w", stdout)) {
        chmod(path, 0666);   /* the FTP server is another process: it has to be let in */
        s_log_open = 1;
    }
    fprintf(stderr, "starts (standard error to the kernel log: %s; standard output: %s%s)\n",
            captured == 0 ? "yes" : "no", path, s_log_open ? "" : ", which could not be opened");
    fprintf(stderr, "content %s, data %s: %s\n", ps3_console_content_dir(), ps3_console_data_dir(),
            s_data_why ? s_data_why : "");
    fflush(stderr);
    /* Buffered from here, as a desktop's log is from its main: 64 KiB a
     * stream, written out every 50 ms by a thread of its own, on abort and
     * on a crash (runtime/platform/ps3_stdio.c), and when the title ends
     * (ps3_console_exit). ppu_run's call used to be the first, and until then
     * the log went out a line at a time, a system call for each on the thread
     * that printed it; that call now applies the settings read since. */
    ps3_stdio_init();
}

/* host_console.h. The kernel log is read with a debugger's tools; the log
 * file is fetched with what copied the title over. From here both streams are
 * the one that writes the file, so their lines stay in the order they were
 * written (two streams on one file would each write at its own place). The
 * kernel log keeps what was said before this. */
void ps3_console_log_stderr(void)
{
    if (!s_log_open) return;
    fprintf(stderr, "standard error goes to the log file from here\n");
    fflush(stderr);
    stderr = stdout;
}

/* The title's two folders (host_console.h). The content is /app0/: the
 * title's folder under /data/homebrew as the loader mounts it, or an image of
 * that folder, or an installed package. What the title writes goes
 *   - into that same folder when it can be written and does not say it is an
 *     image: a title run from a folder, whose log and saves are then where
 *     the title was copied to;
 *   - to /download0/, the console's own place for a title's data, when /app0
 *     cannot be written (a loader mounts an image read-only unless told
 *     otherwise; a package is read-only) or when the content holds a file
 *     named content.image, which whatever made the image puts there: an image
 *     mounted writable is replaced whole by the next build, and saves kept in
 *     it would go with it. /download0 is there when the title's param.json
 *     has a downloadDataSize (tools/ps5/link-title.sh writes one).
 * Decided once, before the log is opened; ps3_console_init says which. */
static int ps5_folder_takes_a_file(const char* folder)
{
    char path[96];
    snprintf(path, sizeof path, "%s.ps3recomp-write-probe", folder);
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return 0;
    close(fd);
    unlink(path);
    return 1;
}

const char* ps3_console_content_dir(void) { return "/app0/"; }

const char* ps3_console_data_dir(void)
{
    if (!s_data_dir) {
        struct stat st;   /* (access() is refused to a title for every path: stat) */
        if (stat("/app0/content.image", &st) == 0) {
            s_data_dir = "/download0/";
            s_data_why = "the content is an image (content.image)";
        } else if (ps5_folder_takes_a_file("/app0/")) {
            s_data_dir = "/app0/";
            s_data_why = "the title's folder can be written";
        } else {
            s_data_dir = "/download0/";
            s_data_why = "the title's folder cannot be written";
        }
    }
    return s_data_dir;
}

void ps3_console_exit(int code)
{
    fprintf(stderr, "exit status %d: asking the shell to close the title\n", code);
    fflush(NULL);
    (void)sceSystemServiceLoadExec("exit", NULL);
    for (;;) sceKernelUsleep(100000);   /* the shell closes the title when it gets to it */
}

/* What the title's C runtime calls when main returns. */
void catchReturnFromMain(int status) { ps3_console_exit(status); }

/* pathconf. No module a title loads exports it, so an import of it is null
 * and a call jumps to address 0; tools/ps5/link-title.sh binds the name to
 * this. It is asked by the C++ library's std::filesystem, for the longest
 * path, before it asks for the current folder. */
long ps3_ps5_pathconf(const char* path, int name)
{
    (void)path;
    if (name == _PC_PATH_MAX) return 1024;
    if (name == _PC_NAME_MAX) return 255;
    errno = EINVAL;
    return -1;
}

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

/* libc's heap and the anonymous mappings: the title's flexible memory. */
void ps3_console_heap_budget(size_t* left, size_t* all)
{
    *left = 0; *all = 0;
    (void)sceKernelAvailableFlexibleMemorySize(left);
    (void)sceKernelConfiguredFlexibleMemorySize(all);
}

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

/* A thread's priority, for the THREAD_PRIORITY_* levels of the Win32 shim
 * (win32_compat.c's SetThreadPriority comes here) and the sound's threads.
 * The console's numbers: 256 the highest, 767 the lowest, 700 what a PS4
 * title's threads get (scePthreadSetprio, rtprio_thread under it). A
 * title's threads are real-time: a ready thread runs before every lower one
 * on its processor, with no aging, so only threads that sleep between short
 * bursts are raised (the sound's: PPU_QOS_INTERACTIVE, SPU_QOS_INTERACTIVE,
 * the mixer and the output's feeder). The levels are steps from the priority
 * the title's threads start at, read from the first thread that asks before
 * it changes its own: ABOVE_NORMAL 25 above it, HIGHEST 50 (700 -> 650,
 * where PS4 homebrew ports put their busiest threads), TIME_CRITICAL 300
 * (-> 400, their sound's); below normal the same steps down, IDLE the
 * lowest. Nothing has measured the console's own threads in a title (the
 * driver's, the sound service's): the first line this writes says where a
 * title's threads start, which is what the steps are taken from. Only the
 * calling thread: libkernel takes the target's lock to change another
 * thread's, and a target that starves while holding it stalls the caller.
 * PS3_PS5_PRIORITIES=0 leaves every thread where it started, to compare.
 * A new thread takes its creator's priority, so once a thread has been
 * raised every thread the runtime starts is put back to the others' first
 * (ps3_console_thread_enter): a sound thread that starts a worker does not
 * give it its own place.
 * Returns the priority the thread runs at now, or -1 when nothing changed. */
int scePthreadGetprio(pthread_t thread, int* prio);
int scePthreadSetprio(pthread_t thread, int prio);

#define PS5_PRIO_HIGHEST  256
#define PS5_PRIO_LOWEST   767

static int s_prio_on = -1;   /* PS3_PS5_PRIORITIES, read at the first call */
static int s_prio_base;      /* the threads' own priority, 0 until a thread has asked for one */

int ps3_ps5_thread_priority(int level)
{
    if (s_prio_on < 0) {
        const char* e = getenv("PS3_PS5_PRIORITIES");
        s_prio_on = (e && e[0] == '0') ? 0 : 1;
    }
    if (!s_prio_on) return -1;
    pthread_t self = pthread_self();
    int base = __atomic_load_n(&s_prio_base, __ATOMIC_ACQUIRE);
    if (!base) {
        int now = 0;
        if (scePthreadGetprio(self, &now) != 0 || now < PS5_PRIO_HIGHEST || now > PS5_PRIO_LOWEST) {
            fprintf(stderr, "[ps5-thread] the thread's priority cannot be read: priorities left alone\n");
            s_prio_on = 0;
            return -1;
        }
        int expect = 0;
        if (__atomic_compare_exchange_n(&s_prio_base, &expect, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            fprintf(stderr, "[ps5-thread] threads start at priority %d (256 highest, 767 lowest)\n", now);
        base = __atomic_load_n(&s_prio_base, __ATOMIC_ACQUIRE);
    }
    int prio;
    if      (level >= 15) prio = base - 300;   /* THREAD_PRIORITY_TIME_CRITICAL */
    else if (level >= 2)  prio = base - 50;    /* HIGHEST */
    else if (level == 1)  prio = base - 25;    /* ABOVE_NORMAL */
    else if (level == 0)  prio = base;
    else if (level == -1) prio = base + 25;    /* BELOW_NORMAL */
    else if (level > -15) prio = base + 50;    /* LOWEST */
    else                  prio = PS5_PRIO_LOWEST;   /* IDLE */
    if (prio < PS5_PRIO_HIGHEST) prio = PS5_PRIO_HIGHEST;
    if (prio > PS5_PRIO_LOWEST) prio = PS5_PRIO_LOWEST;
    return scePthreadSetprio(self, prio) == 0 ? prio : -1;
}

void ps3_console_thread_enter(void)
{
    ps5_fp_ieee();
    /* back to the threads' own priority, should its creator have been raised
     * (nothing to do, and no call, before any thread has been) */
    const int base = __atomic_load_n(&s_prio_base, __ATOMIC_ACQUIRE);
    int now = 0;
    if (base && s_prio_on > 0 && scePthreadGetprio(pthread_self(), &now) == 0 && now != base)
        (void)scePthreadSetprio(pthread_self(), base);
}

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
#define VM_RW       (PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE)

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

/* The host's own view of direct memory: a granule of address space that is
 * reserved and stays so, into which memory is mapped to be cleared where no
 * thread of the title can see it. NULL until it is first needed, and again
 * if the kernel would not have the range back. */
static void* s_scratch;

/* Zeros in `bytes` (at most a granule) of direct memory at `start`, whether
 * or not it is also mapped at a guest address. Call with the lock held;
 * system calls only (a commit runs in a fault handler). 0 on success. */
static int vm_direct_clear(int64_t start, size_t bytes)
{
    if (bytes == 0 || bytes > VM_GRANULE) return -1;
    if (!s_scratch) {
        void* base = NULL;
        if (ps5_vrange_reserve(VM_GRANULE, NULL, VM_GRANULE, &base) != 0 || !base) return -1;
        s_scratch = base;
    }
    void* view = s_scratch;
    if (sceKernelMapDirectMemory(&view, bytes, VM_RW, PS5_KERNEL_MAP_FIXED, start, VM_PAGE) != 0) return -1;
    if (view != s_scratch) {                      /* not where it was asked for: not ours to write through */
        sceKernelMunmap(view, bytes);
        return -1;
    }
    memset(view, 0, bytes);
    /* The view goes and the memory stays the title's. The range is taken
     * back so that nothing else is put there. If the kernel will not unmap
     * the view or have the range back, another range is reserved the next
     * time (what is left of this one stays as it is, unused: a view of
     * memory at an address nothing knows). The memory is clear either way. */
    if (sceKernelMunmap(view, bytes) != 0) { s_scratch = NULL; return 0; }
    void* again = s_scratch;
    const int32_t taken = sceKernelReserveVirtualRange(&again, bytes, PS5_KERNEL_MAP_FIXED, VM_PAGE);
    if (taken == 0 && again != s_scratch) sceKernelMunmap(again, bytes);
    if (taken != 0 || again != s_scratch) s_scratch = NULL;
    return 0;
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
            /* Cleared before the guest's side of it exists: what the kernel
             * gave is not clear. (A failure from here on leaves the bytes
             * with the slab: it is the end of the pool.) */
            if (vm_direct_clear(start, hi - lo) != 0) { rc = -1; break; }
            void* mapped = (void*)lo;
            rc = sceKernelMapDirectMemory(&mapped, hi - lo, VM_RW, PS5_KERNEL_MAP_FIXED, start, VM_PAGE);
            if (rc == 0 && mapped != (void*)lo) { sceKernelMunmap(mapped, hi - lo); rc = -1; }
            if (rc != 0) break;
            r->direct[gi] = start;
            /* Nothing of the granule is committed yet. (Between the map and
             * this, a thread that touches one of its units takes no fault:
             * it finds zeros, and what it writes is there when the unit is
             * committed, as if it had written just after.) */
            rc = sceKernelMprotect((void*)lo, hi - lo, 0);
            if (rc != 0) break;
        }
        /* The unit is zero already: from the clearing above, or from its
         * last decommit. Opening it is all there is to do, in one change of
         * protection: no thread finds it open and not yet clear. */
        const int kprot = vm_kprot(prot);
        if (kprot != 0) rc = sceKernelMprotect((void*)u, VM_UNIT, kprot);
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
    /* The granules stay mapped. The units are closed first: from here a
     * touch of them faults, and waits for whoever commits them next. Then
     * they are cleared where no thread sees them, each granule's part
     * through the host's view of its direct memory, so that the commit after
     * this opens zeros. (Should the kernel refuse the second view, a part is
     * cleared in place instead, open for the time that takes: its next
     * commit must find zeros whatever else.) */
    int rc = sceKernelMprotect((void*)a0, bytes, 0) == 0 ? 0 : -1;
    for (uintptr_t u = a0; u < a0 + bytes;) {
        const uint32_t gi = (uint32_t)((u - r->g0) / VM_GRANULE);
        uintptr_t lo, hi;
        vm_granule_span(r, gi, &lo, &hi);
        const uintptr_t end = hi < a0 + bytes ? hi : a0 + bytes;
        if (r->direct[gi] >= 0 && vm_direct_clear(r->direct[gi] + (int64_t)(u - lo), end - u) != 0) {
            if (sceKernelMprotect((void*)u, end - u, VM_RW) == 0) memset((void*)u, 0, end - u);
            else rc = -1;
            if (sceKernelMprotect((void*)u, end - u, 0) != 0) rc = -1;
        }
        u = end;
    }
    vm_unlock();
    return rc;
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
