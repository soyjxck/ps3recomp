/*
 * ps3recomp - the PlayStation 4 as the host: the process, memory, threads.
 *
 * A homebrew title built with ps4-kit (OpenOrbis' C library and tools, the
 * kit's runtime linked into the title: its heap on direct memory, its
 * pthread_create, its crash log). What the console does, as the kit's ports
 * found it on hardware and its sources record it (nothing here has been run
 * by this project on a console):
 *
 *   - an anonymous mapping comes out of the title's flexible memory, a pool
 *     of a few hundred MiB that the program image also sits in; direct
 *     memory (about 4.5 GiB) is physical memory a title allocates and maps
 *     at an address of its choosing, in 16 KiB pages;
 *   - the system library keeps objects of its own around 0x2'0000'0000, and
 *     an address the kernel picks by itself can land among them: every
 *     mapping here goes inside a range reserved well above that first;
 *   - a read or write of a reserved or protected address raises SIGSEGV or
 *     SIGBUS with that address, and a handler on the thread's signal stack
 *     can return to the instruction; a system call that writes there fails
 *     with EFAULT instead;
 *   - threads of one priority get no time slices: a busy thread keeps its
 *     core until it blocks, and one standing ready behind seven busy ones is
 *     never raised;
 *   - a thread's stack is mapped whole when the thread starts, out of
 *     flexible memory, unless the kit is told to reserve large ones and back
 *     them as they are reached;
 *   - a title ends by asking the shell to close it.
 *
 * Guest memory is committed 64 KiB at a time on first touch (console_vm.c).
 * Direct memory is taken in slabs and mapped a 2 MiB granule at a time, each
 * granule inaccessible until its units are committed, as the PlayStation 5's
 * is (ps5/ps5_host.c). One thing is done otherwise: a granule is cleared
 * before it is mapped where the guest can see it, through a range of its own,
 * and a unit is cleared again when it is decommitted. A commit therefore only
 * opens a unit that is already zero: there is no moment at which a second
 * thread touching the unit finds it open and not yet cleared.
 */
#if defined(__ORBIS__) || defined(__OPENORBIS__)

#include "../host_console.h"
#include "ps4_sys.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <xmmintrin.h>

/* ps4-kit's runtime (runtime/ps4_kit.h, ps4_kit_diag.h), declared here so
 * that the library needs none of the kit's headers. Plain declarations: a
 * weak one nothing defines would become an import the SELF tool refuses. */
void ps4_kit_set_lazy_thread_stacks(size_t from, size_t initial);
void ps4_kit_set_mmap_reserve_prot_none(int on);
void ps4_diag_set_signal_stack_size(size_t bytes);
void ps4_kit_start_starvation_guard(int period_ms, int starve_ms, int boost_priority, int log_fd);
void ps4_kit_name_thread(const char* name);
void ps4_boot_trace(const char* stage);
__attribute__((noreturn)) void ps4_kit_exit(int status);
extern uint64_t ps4_new_thread_cores;

/* The frame a fault handler is given (win32_compat.c reads the registers and
 * the faulting address out of it). On this console the machine context
 * starts 0x40 bytes into the frame, not at 0x10 as FreeBSD's own header has
 * it, and the address is FreeBSD's si_addr; the kit's libc overlay declares
 * both so. A toolchain without the overlay must not build this. */
#ifndef PS3RECOMP_PS4_HOST_TEST   /* the stand-in kernel test builds with Linux's headers */
#include <signal.h>
#include <stddef.h>
#include <ucontext.h>
_Static_assert(offsetof(ucontext_t, uc_mcontext) == 0x40,
               "ucontext_t is not the PlayStation 4's: build with ps4-kit's libc overlay");
_Static_assert(offsetof(ucontext_t, uc_mcontext.mc_rip) == 0x40 + 20 * 8, "mcontext_t is not FreeBSD's amd64 one");
_Static_assert(offsetof(siginfo_t, si_addr) == 24, "siginfo_t is not FreeBSD's");
#endif

static long env_long(const char* name, long fallback)
{
    const char* e = getenv(name);
    return e && *e ? strtol(e, NULL, 10) : fallback;
}

/* ---- the process ------------------------------------------------------------ */

static char s_data_dir[160] = "/data/ps3recomp/";

/* /app0 is the installed package, mounted read-only: the title's own files
 * and whatever was packed with them (a game's files). What a title writes
 * (its settings, saves, caches and log) is in a folder of its name under
 * /data, which FTP reaches and which a new package of the title leaves
 * alone. */
const char* ps3_console_content_dir(void) { return "/app0/"; }
const char* ps3_console_data_dir(void) { return s_data_dir; }

/* Can a file be made in this folder (given with its trailing slash)? */
static int folder_takes_files(const char* dir)
{
    char path[200];
    snprintf(path, sizeof path, "%s.ps3recomp-probe", dir);
    FILE* f = fopen(path, "w");
    if (!f) return 0;
    fclose(f);
    remove(path);
    return 1;
}

void ps3_console_init(const char* title)
{
    static int done;
    if (done) return;
    done = 1;
    const char* name = title && *title ? title : "ps3recomp";
    ps3_console_thread_enter();

    snprintf(s_data_dir, sizeof s_data_dir, "/data/%s/", name);
    { char dir[160];
      snprintf(dir, sizeof dir, "/data/%s", name);
      mkdir(dir, 0777); }
    /* /data is what homebrew on a PlayStation 4 writes to. Where a title is
     * not given it (a PlayStation 5 running the package as a PS4's may be
     * such a place: not known), its download data is the folder the system
     * itself mounts writable, when the package's param.sfo asks for one
     * (DOWNLOAD_DATA_SIZE). Said in the log below. */
    if (!folder_takes_files(s_data_dir) && folder_takes_files("/download0/"))
        snprintf(s_data_dir, sizeof s_data_dir, "/download0/");

    /* Nothing reads a title's standard output, and its standard error is a
     * line in the kernel log among the system's: both into a file that
     * outlives the run. PS3_CONSOLE_LOG=klog leaves them where they are. */
    const char* where = getenv("PS3_CONSOLE_LOG");
    if (!where || strcmp(where, "klog") != 0) {
        char path[200];
        snprintf(path, sizeof path, "%s%s.log", s_data_dir, name);
        /* Tried with a stream of its own first: a freopen that fails closes
         * the stream it was given, and the title would have no output left. */
        FILE* probe = fopen(path, "w");
        if (probe) {
            fclose(probe);
            if (freopen(path, "w", stdout)) setvbuf(stdout, NULL, _IOLBF, 0);
            if (freopen(path, "a", stderr)) setvbuf(stderr, NULL, _IONBF, 0);
        }
    }

    /* A guest thread's host stack is 256 MiB (the lifted code makes a host
     * call for every guest call). From 8 MiB up the kit reserves a stack and
     * backs it with direct memory as the thread reaches down it, the top
     * 1 MiB at once. That happens inside the kit's pthread_create, so it is
     * said to the kit here, and the thread hooks below leave both the size
     * and the placing of a stack alone. */
    ps4_kit_set_lazy_thread_stacks((size_t)env_long("PS3_CONSOLE_LAZY_STACK_MB", 8) << 20, (size_t)1 << 20);
    /* Faults are handled on the thread's signal stack: the write-watch, the
     * guest memory's commit and the runtime's vectored handlers before them.
     * Twice the kit's 128 KiB. Set before any thread starts. */
    ps4_diag_set_signal_stack_size((size_t)env_long("PS3_CONSOLE_SIGNAL_STACK_KB", 256) << 10);
    /* An inaccessible anonymous mapping of 1 MiB and more is address space
     * only (the kit would otherwise put memory behind it). */
    ps4_kit_set_mmap_reserve_prot_none(1);
    /* The loader's trap for guest pointers used as host ones reserves the low
     * 4 GiB at fixed addresses, which this console does not give. */
    setenv("PS3_NO_GUEST_PTR_TRAP", "1", 0);

    /* The runtime has waits that spin, written for schedulers with time
     * slices. The kit's guard reads the kernel's view of the threads every
     * 20 ms and raises one that stood ready with no core for 100 ms to 600
     * (700 is the default priority, lower numbers are stronger) until its
     * next look. PS3_CONSOLE_GUARD=0 leaves it out. */
    ps4_kit_name_thread("ps3-main");
    if (env_long("PS3_CONSOLE_GUARD", 1)) ps4_kit_start_starvation_guard(20, 100, 600, 2);   /* its lines to stderr */

    fprintf(stderr, "[ps4] %s starts: data in %s, %d cores\n", name, s_data_dir, ps3_console_cpu_count());
    /* The program's image is loaded into the title's flexible memory, and on
     * a PlayStation 5 a game-sized one left too little of it for the display
     * to open (docs/PS4.md). What is left of it here, before any thread or
     * driver has taken some: */
    { size_t flexible = 0;
      const int32_t rc = ps4_available_flexible_memory_size(&flexible);
      fprintf(stderr, "[ps4] flexible memory left at the start: %zu MiB (0x%x)\n", flexible >> 20, (unsigned)rc); }
    ps4_boot_trace("ps3_console_init done");
}

void ps3_console_exit(int code)
{
    fprintf(stderr, "[ps4] exit status %d: asking the shell to close the title\n", code);
    fflush(NULL);
    ps4_kit_exit(code);
}

/* The cores the kit starts new threads on: six, or seven where the system
 * leaves the title the seventh. */
int ps3_console_cpu_count(void)
{
    const int n = __builtin_popcountll(ps4_new_thread_cores & 0x7Full);
    return n >= 2 ? n : 6;
}

/* ---- threads ---------------------------------------------------------------- */

/* Sizes are left as asked, and stacks are the kit's to place
 * (console_threads.c then hands the size to pthread_create, which is the
 * kit's): a large one is reserved and backed as it is used (ps3_console_init),
 * a small one is mapped whole, and every thread gets 2 MiB at least. The kit
 * keeps an ended thread's stack for the next thread that wants one no larger,
 * and waits for the kernel to say the thread is gone before it does. */
size_t ps3_console_thread_stack(size_t requested) { return requested; }
void*  ps3_console_stack_alloc(size_t bytes) { (void)bytes; return NULL; }
void   ps3_console_stack_free(void* stack, size_t bytes) { (void)stack; (void)bytes; }

void ps3_console_thread_enter(void)
{
    /* MXCSR 0x1F80: every exception masked, round to nearest, flush-to-zero
     * and denormals-are-zero clear. The x87 control word a FreeBSD process
     * starts with: 64-bit mantissa, round to nearest, all masked. */
    _mm_setcsr(0x1F80u);
    const unsigned short cw = 0x037F;
    __asm__ volatile("fldcw %0" : : "m"(cw));
}

/* ---- memory ----------------------------------------------------------------- */

#define VM_PAGE     PS4_PAGE
#define VM_UNIT     ((size_t)0x10000)     /* what console_vm.c commits: 64 KiB */
#define VM_GRANULE  ((size_t)2 << 20)     /* mapped at once */
#define VM_SLAB     ((size_t)32 << 20)    /* direct memory is taken this much at a time */
#define VM_RANGES   600
#define VM_RW       (PS4_PROT_CPU_READ | PS4_PROT_CPU_WRITE)

/* A guest address space is aligned to 4 GiB, so that a host pointer into it
 * truncates to its guest address (as on the PlayStation 5). */
#define VM_ARENA_BYTES  ((size_t)1 << 30)
#define VM_ARENA_ALIGN  ((size_t)1 << 32)
/* Nothing below this is ours: see the note on 0x2'0000'0000 at the top. */
#define VM_LOWEST       ((uintptr_t)0x400000000ull)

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
    return ((prot & PS3_CONSOLE_PROT_READ)  ? PS4_PROT_CPU_READ  : 0) |
           ((prot & PS3_CONSOLE_PROT_WRITE) ? PS4_PROT_CPU_WRITE : 0) |
           ((prot & PS3_CONSOLE_PROT_EXEC)  ? PS4_PROT_CPU_EXEC  : 0);
}

static vm_range* vm_find(uintptr_t a)
{
    for (int i = 0; i < VM_RANGES; i++)
        if (s_vm[i].base && a >= s_vm[i].base && a - s_vm[i].base < s_vm[i].size) return &s_vm[i];
    return NULL;
}

/* Address space with nothing behind it, somewhere above VM_LOWEST: the
 * kernel is given a place to start looking, never left to choose. */
static void* vm_reserve_anywhere(size_t bytes, size_t alignment)
{
    static const uintptr_t hints[] = { 0x1000000000ull, 0x2000000000ull, 0x4000000000ull, 0x800000000ull };
    for (unsigned i = 0; i < sizeof hints / sizeof hints[0]; i++) {
        void* addr = (void*)hints[i];
        if (ps4_reserve_virtual_range(&addr, bytes, 0, alignment) != 0) continue;
        if ((uintptr_t)addr >= VM_LOWEST && ((uintptr_t)addr & (alignment - 1)) == 0) return addr;
        ps4_munmap(addr, bytes);
    }
    return NULL;
}

/* Direct memory for a granule. Call with the lock held. */
static int64_t vm_direct_take(size_t bytes)
{
    if (bytes > s_slab_left) {
        /* what is left of the old slab is too small for a granule: it stays unused */
        int64_t start = -1;
        size_t slab = VM_SLAB;
        while (ps4_allocate_direct_memory(0, (int64_t)ps4_direct_memory_size(), slab, VM_GRANULE,
                                          PS4_MEMORY_WB_ONION, &start) != 0) {
            if (slab <= VM_GRANULE) return -1;   /* the pool is empty */
            slab >>= 1;                          /* its last pieces, in smaller slabs */
        }
        s_slab_at = start; s_slab_left = slab;
    }
    const int64_t at = s_slab_at;
    s_slab_at += (int64_t)bytes; s_slab_left -= bytes;
    return at;
}

/* Zeros in `bytes` of direct memory at `start`, which is mapped nowhere:
 * through a range reserved for the purpose and given back. 0 on success. */
static int vm_direct_clear(int64_t start, size_t bytes)
{
    void* scratch = vm_reserve_anywhere(bytes, VM_PAGE);
    if (!scratch) return -1;
    void* at = scratch;
    int rc = ps4_map_direct_memory(&at, bytes, VM_RW, PS4_MAP_FIXED, start, VM_PAGE);
    if (rc == 0 && at != scratch) rc = -1;
    if (rc == 0) memset(scratch, 0, bytes);
    ps4_munmap(at, bytes);           /* the mapping goes; the memory stays the title's */
    if (rc != 0 && at != scratch) ps4_munmap(scratch, bytes);
    return rc == 0 ? 0 : -1;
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
    if (alignment < VM_UNIT) alignment = VM_UNIT;
    if (alignment & (alignment - 1)) return NULL;
    void* base = NULL;
    if (at) {
        /* As a hint, not fixed: a fixed reservation would replace whatever
         * is mapped there. An occupied range answers with another address. */
        base = at;
        if (ps4_reserve_virtual_range(&base, bytes, 0, VM_PAGE) != 0) return NULL;
        if (base != at) { ps4_munmap(base, bytes); return NULL; }
    } else {
        if (bytes >= VM_ARENA_BYTES && alignment < VM_ARENA_ALIGN) alignment = VM_ARENA_ALIGN;
        base = vm_reserve_anywhere(bytes, alignment);
        if (!base && alignment > VM_UNIT) {
            /* The kernel takes alignments up to a size it does not say: a
             * larger one is made by reserving more and giving the ends back. */
            uint8_t* raw = (uint8_t*)vm_reserve_anywhere(bytes + alignment, VM_UNIT);
            if (raw) {
                const uintptr_t a = ((uintptr_t)raw + alignment - 1) & ~(uintptr_t)(alignment - 1);
                const uintptr_t raw_end = (uintptr_t)raw + bytes + alignment;
                if (a > (uintptr_t)raw) ps4_munmap(raw, a - (uintptr_t)raw);
                if (raw_end > a + bytes) ps4_munmap((void*)(a + bytes), raw_end - (a + bytes));
                base = (void*)a;
            }
        }
        if (!base) return NULL;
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
        ps4_munmap(base, bytes);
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
    const int rc = ps4_munmap(base, bytes);
    for (uint32_t gi = 0; gi < gone.granules; gi++) {
        if (gone.direct[gi] < 0) continue;
        uintptr_t lo, hi;
        vm_granule_span(&gone, gi, &lo, &hi);
        ps4_release_direct_memory(gone.direct[gi], hi - lo);
    }
    free(gone.direct);
    return rc == 0 ? 0 : -1;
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
            /* Cleared before the guest's side of it exists. A failure from
             * here on leaves the bytes with the slab: it is the pool's end. */
            if (vm_direct_clear(start, hi - lo) != 0) { rc = -1; break; }
            void* mapped = (void*)lo;
            rc = ps4_map_direct_memory(&mapped, hi - lo, VM_RW, PS4_MAP_FIXED, start, VM_PAGE);
            if (rc == 0 && mapped != (void*)lo) { ps4_munmap(mapped, hi - lo); rc = -1; }
            if (rc != 0) break;
            r->direct[gi] = start;
            /* Nothing of the granule is committed yet. (Until this call
             * returns a thread could touch one of its units without a
             * fault: it finds zeros, and what it writes is there when the
             * unit is committed, as if it had written just after.) */
            if (ps4_mprotect((void*)lo, hi - lo, 0) != 0) {
                /* Not known from a console: that the kernel lets direct
                 * memory be closed altogether. If it does not, the granule
                 * stays open: the title runs, and first touches of the
                 * granule's other units go unseen (they read zeros, and the
                 * unit is still committed properly when someone asks). Said
                 * once, on the kernel's log: this may be a fault handler. */
                static volatile char said;
                if (!__atomic_test_and_set(&said, __ATOMIC_RELAXED))
                    ps4_debug_out_text(0, "[ps4] direct memory cannot be made inaccessible: granules stay open\n");
            }
        }
        /* The unit is zero already: new from the clearing above, or cleared
         * when it was last decommitted. Opening it is all there is to do. */
        const int kprot = vm_kprot(prot);
        if (kprot != 0) rc = ps4_mprotect((void*)u, VM_UNIT, kprot);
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
    const int inside = r && a0 + bytes <= r->base + r->size;
    vm_unlock();
    if (!inside) return -1;
    /* The granule stays mapped. The units are cleared on their way out, so
     * that the next commit of them has nothing to do but open them, and
     * closed. */
    int rc = ps4_mprotect((void*)a0, bytes, VM_RW);
    if (rc == 0) memset((void*)a0, 0, bytes);
    if (ps4_mprotect((void*)a0, bytes, 0) != 0) rc = -1;
    return rc == 0 ? 0 : -1;
}

int ps3_console_vm_protect(void* address, size_t bytes, int prot)
{
    return ps4_mprotect(address, bytes, vm_kprot(prot)) == 0 ? 0 : -1;
}

int ps3_console_vm_query(void* address, void** start, void** end, int* prot)
{
    uint32_t kprot = 0;
    if (ps4_query_memory_protection(address, start, end, &kprot) != 0) return 0;
    *prot = ((kprot & PS4_PROT_CPU_READ)  ? PS3_CONSOLE_PROT_READ  : 0) |
            ((kprot & PS4_PROT_CPU_WRITE) ? PS3_CONSOLE_PROT_WRITE : 0) |
            ((kprot & PS4_PROT_CPU_EXEC)  ? PS3_CONSOLE_PROT_EXEC  : 0);
    return 1;
}

#else
typedef int ps3recomp_ps4_host_unused;
#endif /* __ORBIS__ */
