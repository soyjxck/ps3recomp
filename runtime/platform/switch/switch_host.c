/*
 * ps3recomp - Nintendo Switch homebrew as the host: the process, memory,
 * threads (runtime/platform/host_console.h)
 *
 * A homebrew title built with devkitPro (devkitA64, libnx). What the console
 * does, as far as this file goes:
 *
 *   - a process has about 3.2 GB of the console's 4, and no memory is lazily
 *     backed: the heap (newlib's malloc, every thread's stack) is taken
 *     whole at start, __nx_heap_size of it, and the rest is what the kernel
 *     will map on request;
 *   - the ALIAS REGION, 64 GB of address space, belongs to the process and
 *     holds nothing until it asks: svcMapPhysicalMemory backs a range of it
 *     with zeroed memory and svcUnmapPhysicalMemory gives the memory back.
 *     That is this host's reserve (a range of the region, kept here) and
 *     commit (the kernel call), in 64 KiB units with 4 KiB pages for
 *     protection (svcSetMemoryPermission: none, read, read-write). The call
 *     needs the process to be an installed title whose NPDM grants it and a
 *     system resource size (npdm.json.in); a program started through the
 *     Homebrew Menu's loader has neither, and gets no guest memory here;
 *   - a data abort is handed back to the program on the console
 *     (switch_fault.S), and not by an emulator: see switch_vm.h for what
 *     commits a page then;
 *   - a thread's stack is heap memory, all of it at once;
 *   - standard output has no reader: it goes to a file on the SD card and to
 *     the kernel's debug output.
 */
#if defined(__SWITCH__)

#include "../host_console.h"
#include "../ps3_stdio.h"
#include "../win32_compat.h"
#include "../../../include/ps3emu/vm_watch.h"   /* vm_commit_reserved */
#include "switch_vm.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <switch.h>

/* The clocks libnx asks for when the title starts (its applet setup applies
 * a non-zero entry per performance mode): handheld (mode 0) gets the
 * console's own configuration 0x92220008, CPU 1020 MHz, GPU 460.8 MHz,
 * memory 1331.2 MHz, in place of the default's 307.2 MHz GPU -- a mode the
 * system offers titles, not an overclock (nfsmw-nx asks for the same).
 * Docked (mode 1) keeps the default, GPU 768 MHz. The game is GPU-bound in
 * its heavy scenes on the Switch (24-33 ms a frame at 640x360). */
u32 __nx_applet_PerformanceConfiguration[2] = { 0x92220008u, 0u };

/* ---- the process ------------------------------------------------------------ */

static char  s_title[48] = "ps3recomp";
static char  s_data_dir[96] = "sdmc:/switch/ps3recomp/";
static int   s_log_fd = -1;
static Mutex s_log_mu;
static u64   s_log_synced;

/* Both streams, one writer: the file, and the kernel's debug output (which an
 * emulator writes into its own log). */
static ssize_t log_write(struct _reent* r, void* fd, const char* ptr, size_t len)
{
    (void)r; (void)fd;
    mutexLock(&s_log_mu);
    if (s_log_fd >= 0) {
        write(s_log_fd, ptr, len);
        /* On the card at most a quarter of a second after it was printed: a
         * program the system ends leaves no chance to flush. */
        const u64 now = armGetSystemTick();
        if (armTicksToNs(now - s_log_synced) > 250000000ull) { fsync(s_log_fd); s_log_synced = now; }
    }
    svcOutputDebugString(ptr, len);
    mutexUnlock(&s_log_mu);
    return (ssize_t)len;
}

static const devoptab_t s_log_dev = {
    .name    = "ps3log",
    .write_r = log_write,
};

/* A title has no environment of its own to be started with: <title>.env in
 * its folder gives it one, a KEY=VALUE a line (# starts a comment). It is
 * read before anything here asks for a variable. */
static int read_environment(const char* path)
{
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    char line[1024];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r' || line[len - 1] == ' ')) line[--len] = 0;
        char* eq = strchr(line, '=');
        if (!len || line[0] == '#' || !eq || eq == line) continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        n++;
    }
    fclose(f);
    return n;
}

void ps3_console_init(const char* title)
{
    if (title && *title) snprintf(s_title, sizeof s_title, "%s", title);
    /* sdmc:/switch/<title>/, where homebrew keeps its files */
    snprintf(s_data_dir, sizeof s_data_dir, "sdmc:/switch/%s/", s_title);
    mkdir("sdmc:/switch", 0777);
    { char dir[96]; snprintf(dir, sizeof dir, "sdmc:/switch/%s", s_title); mkdir(dir, 0777); }
    chdir(s_data_dir);
    char env_path[160];
    snprintf(env_path, sizeof env_path, "%s%s.env", s_data_dir, s_title);
    const int env_lines = read_environment(env_path);

    char path[160];
    snprintf(path, sizeof path, "%s%s.log", s_data_dir, s_title);
    s_log_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    devoptab_list[STD_OUT] = &s_log_dev;
    devoptab_list[STD_ERR] = &s_log_dev;
    /* Buffered from here, as a desktop's log is from its main: 64 KiB a
     * stream, written out every 50 ms by a thread of its own, on abort and on
     * a crash (runtime/platform/ps3_stdio.c; switch_posix.c passes a fault on
     * to the handlers that flush), on svcBreak and at exit (below). ppu_run's
     * call used to be the first, and until then every line was a write (and
     * a debug-output call) of its own. log_write's sync to the card stays: at
     * most every 250 ms, now once for many lines. */
    ps3_stdio_init();

    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    const int avail = ps3_switch_vm_available(), faults = ps3_switch_vm_fault_mode();
    fprintf(stderr, "[switch] %s: %llu MB of memory, %llu MB in use at start; %d processors; guest memory %s, %s; "
                    "%d variable(s) from %s.env\n",
            s_title, (unsigned long long)(total >> 20), (unsigned long long)(used >> 20), ps3_console_cpu_count(),
            avail ? "available" : "NOT available (not an installed title with a system resource size)",
            faults ? "committed by faults" : "committed explicitly", env_lines, s_title);
    /* The performance mode now (0 handheld, 1 docked) and each mode's
     * configuration (__nx_applet_PerformanceConfiguration, above). */
    if (R_SUCCEEDED(apmInitialize())) {
        ApmPerformanceMode mode = ApmPerformanceMode_Invalid;
        u32 hand = 0, dock = 0;
        apmGetPerformanceMode(&mode);
        apmGetPerformanceConfiguration(ApmPerformanceMode_Normal, &hand);
        apmGetPerformanceConfiguration(ApmPerformanceMode_Boost, &dock);
        apmExit();
        fprintf(stderr, "[switch] performance: %s; handheld configuration 0x%08X%s, docked 0x%08X\n",
                mode == ApmPerformanceMode_Boost ? "docked" : mode == ApmPerformanceMode_Normal ? "handheld" : "unknown",
                (unsigned)hand, hand == 0x92220008u ? " (GPU 460.8 MHz)" : "", (unsigned)dock);
    }
    /* The texture write watch is made of faults. */
    if (!faults) setenv("RSX_TEX_WATCH", "0", 1);
}

const char* ps3_console_data_dir(void) { return s_data_dir; }
/* One folder for both: a homebrew title's files are on the SD card, which it
 * can write (a title packed with a read-only file system of its own would
 * name that here). */
const char* ps3_console_content_dir(void) { return s_data_dir; }

/* exit(), from anywhere (the guest's sys_process_exit ends in it): libnx's,
 * with the status as the log's last line, which is what a script waits for. */
void __appExit(void);
void NX_NORETURN __nx_exit(Result rc, LoaderReturnFn retaddr);
void NX_NORETURN __libnx_exit(int rc)
{
    fflush(stdout);
    fflush(stderr);
    char line[64];
    const int n = snprintf(line, sizeof line, "[switch] exit %d\n", rc);
    log_write(NULL, NULL, line, (size_t)n);
    mutexLock(&s_log_mu);
    if (s_log_fd >= 0) { fsync(s_log_fd); close(s_log_fd); s_log_fd = -1; }
    mutexUnlock(&s_log_mu);
    __appExit();
    __nx_exit(0, envGetExitFuncPtr());
}

/* svcBreak ends the program: libnx calls it when a lock's kernel call fails
 * (mutexLock, mutexUnlock) and from diagAbortWithResult. An emulator then
 * tries to print the thread's stack the way it would for a title made with
 * Nintendo's tools, and can fail at that itself (Ryujinx 1.3.351 does, for
 * homebrew). So the program says first where the break came from: the
 * caller, a backtrace, and for mutexLock the lock and what it holds. Offsets
 * are from the program's start (__start__), as nm reports them. Linked in
 * with --wrap=svcBreak (this folder's CMakeLists.txt). */
#include <unwind.h>
Result __real_svcBreak(u32 reason, uintptr_t address, uintptr_t size);
const char* ps3_switch_thread_name(void);   /* switch_thread.c */
extern char __start__[];
typedef struct { uintptr_t pc[24]; int n; } sw_backtrace;
static _Unwind_Reason_Code sw_backtrace_step(struct _Unwind_Context* c, void* p)
{
    sw_backtrace* b = (sw_backtrace*)p;
    if (b->n >= 24) return _URC_END_OF_STACK;
    b->pc[b->n++] = (uintptr_t)_Unwind_GetIP(c);
    return _URC_NO_REASON;
}
static void sw_say(const char* s, int n)
{
    if (n <= 0) return;
    svcOutputDebugString(s, (u64)n);
    if (s_log_fd >= 0) write(s_log_fd, s, (size_t)n);   /* not under s_log_mu: that lock may be the broken one */
}
Result __wrap_svcBreak(u32 reason, uintptr_t address, uintptr_t size)
{
    static int s_in;
    if (!__atomic_exchange_n(&s_in, 1, __ATOMIC_ACQ_REL)) {
        const uintptr_t base = (uintptr_t)__start__;
        const uintptr_t ra = (uintptr_t)__builtin_return_address(0);
        char line[640];
        int n = snprintf(line, sizeof line, "[switch] svcBreak(0x%x) from +0x%lx, thread '%s'\n", reason,
                         (unsigned long)(ra - base), ps3_switch_thread_name());
        sw_say(line, n);
        /* mutexLock keeps the lock's address 24 bytes into its frame when it
         * breaks, and the tag it wanted to store 16 bytes in */
        if (ra - (uintptr_t)&mutexLock < 0xC8) {
            /* mutexLock's frame: the frame pointer saved in this function's frame record */
            const uint8_t* fp = *(const uint8_t* const*)__builtin_frame_address(0);
            u32* lock = NULL;
            u32 tag = 0;
            memcpy(&lock, fp + 24, sizeof lock);
            memcpy(&tag, fp + 16, sizeof tag);
            n = snprintf(line, sizeof line, "[switch]   mutexLock(%p): holds 0x%08x, this thread's handle 0x%08x\n",
                         (void*)lock, lock ? __atomic_load_n(lock, __ATOMIC_RELAXED) : 0u, tag);
            sw_say(line, n);
        }
        sw_backtrace bt = { { 0 }, 0 };
        _Unwind_Backtrace(sw_backtrace_step, &bt);
        n = snprintf(line, sizeof line, "[switch]   backtrace:");
        for (int i = 0; i < bt.n && n < (int)sizeof line - 24; i++)
            n += snprintf(line + n, sizeof line - (size_t)n, " +0x%lx", (unsigned long)(bt.pc[i] - base));
        if (n < (int)sizeof line - 1) line[n++] = '\n';
        sw_say(line, n);
        if (s_log_fd >= 0) fsync(s_log_fd);
        /* Then what the streams still hold, by the flush thread. After the
         * report is on the card: the broken lock may be one the flush takes
         * (a stream's, or the Win32 shim's that wakes the thread). The thread
         * is given a second. */
        ps3_stdio_flush_crash();
        if (s_log_fd >= 0) fsync(s_log_fd);
    }
    return __real_svcBreak(reason, address, size);
}

void ps3_console_exit(int code)
{
    exit(code);
    for (;;) svcSleepThread(100000000);
}

/* The system's messages (focus, the operation mode, a request to end): false
 * from appletMainLoop is that request. */
int ps3_console_pump(void) { return appletMainLoop() ? 0 : 1; }

void ps3_console_first_frame(void) { }

int ps3_console_cpu_count(void)
{
    u64 cores = 0;
    svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    const int n = __builtin_popcountll(cores);
    return n > 0 ? n : 1;
}

/* ---- threads ---------------------------------------------------------------- */

/* A stack is heap memory, all of it at once, and a process has 96 threads at
 * most. The runtime asks for what it would on a desktop, where a stack costs
 * what is touched of it: 256 MB for a guest thread, 64 MB for a shader
 * worker. PS3_SWITCH_STACK_MAX_KB cuts a request (8 MB unless said: a guest
 * thread's host frames are large), and PS3_SWITCH_STACK_KB (512 KB) is what
 * a thread made with no size gets, in place of libnx's 128 KB, and the least
 * any thread gets. The heap has to hold them all: __nx_heap_size. */
size_t ps3_console_thread_stack(size_t requested)
{
    static size_t s_default, s_max;
    if (!s_max) {
        const char* e = getenv("PS3_SWITCH_STACK_KB");
        size_t d = e && *e ? (size_t)strtoul(e, NULL, 0) << 10 : (size_t)512 << 10;
        e = getenv("PS3_SWITCH_STACK_MAX_KB");
        size_t m = e && *e ? (size_t)strtoul(e, NULL, 0) << 10 : (size_t)8 << 20;
        if (d < ((size_t)64 << 10)) d = (size_t)64 << 10;
        if (m < d) m = d;
        s_default = (d + 0xFFF) & ~(size_t)0xFFF;
        s_max = (m + 0xFFF) & ~(size_t)0xFFF;
    }
    if (requested < s_default) return s_default;
    if (requested > s_max) return s_max;
    return (requested + 0xFFF) & ~(size_t)0xFFF;
}

/* libnx places a stack itself, in the heap, and maps it into the region the
 * kernel keeps for stacks, with nothing mapped beside it: an overflow faults
 * rather than writing over a neighbour. */
void* ps3_console_stack_alloc(size_t bytes) { (void)bytes; return NULL; }
void  ps3_console_stack_free(void* stack, size_t bytes) { (void)stack; (void)bytes; }

/* A thread starts in the IEEE state the lifted code expects (FPCR 0: round to
 * nearest, no flush-to-zero). */
void ps3_console_thread_enter(void) { }

/* ---- memory ----------------------------------------------------------------- */

#define SW_PAGE       ((uintptr_t)0x1000)
#define SW_UNIT       ((uintptr_t)0x10000)
#define SW_BIG        ((size_t)256 << 20)                       /* a reservation this large is a guest address space */
#define SW_WIN_SPAN   (((uint64_t)4 << 30) + SW_UNIT)           /* 4 GB and the guard unit after it */
#define SW_WIN_SLOT   ((uint64_t)8 << 30)
#define SW_WIN_MAX    6
#define SW_SMALL_SPAN ((uint64_t)1 << 30)                       /* the small reservations' part of the region */
#define SW_SMALL_UNITS ((unsigned)(SW_SMALL_SPAN / SW_UNIT))
#define SW_SMALL_MAX  256
#define SW_MAP_UNITS  65537u

typedef struct { uintptr_t base; size_t size; } sw_range;       /* base 0: a free slot */

static sw_range      s_big[SW_WIN_MAX];
static sw_range      s_small[SW_SMALL_MAX];
static uint64_t      s_small_used[SW_SMALL_UNITS / 64];         /* the small part's units that are reserved */
static volatile char s_busy;
static u64           s_alias, s_alias_size;
static uintptr_t     s_big_base, s_small_base;
static int           s_inited, s_avail = -1, s_fault = -1;

/* The units that have been decommitted, by slot of the alias region (a 64 KiB
 * unit each, from s_big_base up; the small part has its own): one committed
 * again is cleared here. The kernel hands out cleared memory, but an
 * emulator's has been seen to hand a unit back as it was left, and a unit
 * whose unmapping failed still holds what it held. */
#define SW_BIG_UNITS ((unsigned)(SW_WIN_MAX * (SW_WIN_SLOT / SW_UNIT)))
static uint64_t*     s_big_stale;                               /* SW_BIG_UNITS bits, made on first use */
static uint64_t      s_small_stale[SW_SMALL_UNITS / 64];

/* The stale bit of the unit at `a`, or NULL where none is kept. */
static uint64_t* stale_word(uintptr_t a, uint64_t* bit)
{
    if (s_small_base && a >= s_small_base && a - s_small_base < SW_SMALL_SPAN) {
        const unsigned u = (unsigned)((a - s_small_base) / SW_UNIT);
        *bit = (uint64_t)1 << (u & 63u);
        return &s_small_stale[u >> 6];
    }
    if (s_big_stale && a >= s_big_base && (a - s_big_base) / SW_UNIT < SW_BIG_UNITS) {
        const unsigned u = (unsigned)((a - s_big_base) / SW_UNIT);
        *bit = (uint64_t)1 << (u & 63u);
        return &s_big_stale[u >> 6];
    }
    return NULL;
}

/* The first guest address space's commit units that are mapped (the explicit
 * mode's test, switch_vm.h). */
static uint64_t      s_map[(SW_MAP_UNITS + 63u) / 64u];
const uint64_t*      g_ps3_switch_vm_map;
static int           s_pages_new;
static uint32_t      s_demand_units = 16;                       /* 1 MiB at a time on demand */
static uint64_t      s_committed_units, s_commit_calls;

extern uint8_t* vm_base;            /* the program's: the address space guest code runs in */
extern int vm_inline_ok __attribute__((weak));   /* runtime/ppu/ppu_loader.cpp, where a program has it */

/* switch_fault.S: naming it here is what links the exception entry in. */
extern const uint32_t ps3_switch_fault_anchor;
const uint32_t* const ps3_switch_fault_entry_linked = &ps3_switch_fault_anchor;

static void sw_lock(void)   { while (__atomic_test_and_set(&s_busy, __ATOMIC_ACQUIRE)) svcSleepThread(-1); }
static void sw_unlock(void) { __atomic_clear(&s_busy, __ATOMIC_RELEASE); }

static inline int  map_get(uint32_t u)
{ return (int)((__atomic_load_n(&s_map[u >> 6], __ATOMIC_ACQUIRE) >> (u & 63u)) & 1u); }
static inline void map_set(uint32_t u)
{ __atomic_or_fetch(&s_map[u >> 6], (uint64_t)1 << (u & 63u), __ATOMIC_RELEASE); }
static inline void map_clr(uint32_t u)
{ __atomic_and_fetch(&s_map[u >> 6], ~((uint64_t)1 << (u & 63u)), __ATOMIC_RELEASE); }

static void sw_init(void)
{
    if (__atomic_load_n(&s_inited, __ATOMIC_ACQUIRE)) return;
    sw_lock();
    if (!s_inited) {
        svcGetInfo(&s_alias, InfoType_AliasRegionAddress, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&s_alias_size, InfoType_AliasRegionSize, CUR_PROCESS_HANDLE, 0);
        /* Guest address spaces from the bottom, 4 GB aligned (the HLE gets a
         * guest address from a host pointer by truncating it); the small
         * reservations in the last gigabyte, under the unit the availability
         * test uses. */
        s_big_base = (uintptr_t)((s_alias + ((uint64_t)4 << 30) - 1) & ~(((uint64_t)4 << 30) - 1));
        if (s_alias_size > SW_SMALL_SPAN + 2 * SW_UNIT)
            s_small_base = (uintptr_t)(((s_alias + s_alias_size) & ~(uint64_t)(SW_UNIT - 1)) - SW_UNIT - SW_SMALL_SPAN);
        s_big_stale = (uint64_t*)calloc(SW_BIG_UNITS / 64, sizeof *s_big_stale);
        const char* e = getenv("PS3_SWITCH_FAULTS");
        s_fault = (e && *e == '1') ? 1 : 0;
        e = getenv("PS3_SWITCH_DEMAND_KB");
        if (e && *e) {
            const unsigned long kb = strtoul(e, NULL, 0);
            if (kb >= 64 && kb <= (64u << 10)) s_demand_units = (uint32_t)(kb / 64u);
        }
        __atomic_store_n(&s_inited, 1, __ATOMIC_RELEASE);
    }
    sw_unlock();
}

int ps3_switch_vm_fault_mode(void) { sw_init(); return s_fault; }

/* Whether the kernel lets this process commit alias memory: the region's last
 * unit is mapped and unmapped. */
int ps3_switch_vm_available(void)
{
    sw_init();
    if (s_avail >= 0) return s_avail;
    sw_lock();
    if (s_avail < 0) {
        int ok = 0;
        if (s_small_base) {
            void* probe = (void*)(s_small_base + SW_SMALL_SPAN);
            if (R_SUCCEEDED(svcMapPhysicalMemory(probe, SW_UNIT))) {
                svcUnmapPhysicalMemory(probe, SW_UNIT);
                ok = 1;
            }
        }
        s_avail = ok;
    }
    sw_unlock();
    return s_avail;
}

size_t ps3_console_page_size(void)   { return SW_PAGE; }
size_t ps3_console_commit_unit(void) { return SW_UNIT; }

/* The reservation an address is in. Call with the lock held. */
static sw_range* sw_find(uintptr_t a)
{
    for (int i = 0; i < SW_WIN_MAX; i++)
        if (s_big[i].base && a >= s_big[i].base && a - s_big[i].base < s_big[i].size) return &s_big[i];
    for (int i = 0; i < SW_SMALL_MAX; i++)
        if (s_small[i].base && a >= s_small[i].base && a - s_small[i].base < s_small[i].size) return &s_small[i];
    return NULL;
}

void* ps3_console_vm_reserve(void* at, size_t bytes, size_t alignment)
{
    /* No placement: nothing here reserves at an address of its choosing. */
    if (at || bytes == 0 || (bytes & (SW_UNIT - 1)) || !ps3_switch_vm_available()) return NULL;
    void* got = NULL;
    sw_lock();
    if (bytes >= SW_BIG) {
        if (bytes <= SW_WIN_SPAN && alignment <= ((size_t)4 << 30)) {
            for (int i = 0; i < SW_WIN_MAX && !got; i++) {
                const uintptr_t base = s_big_base + (uintptr_t)i * SW_WIN_SLOT;
                if (base + SW_WIN_SPAN > s_small_base) break;
                if (s_big[i].base) continue;
                s_big[i].base = base;
                s_big[i].size = bytes;
                got = (void*)base;
                if (i == 0) {
                    memset(s_map, 0, sizeof s_map);
                    if (!s_fault) {
                        __atomic_store_n(&g_ps3_switch_vm_map, s_map, __ATOMIC_RELEASE);
                        /* Lifted code built without PPU_INLINE_VM tests a span
                         * of addresses inline, not the page table (the lifter's
                         * ppu_recomp.h): it could not find the pages no fault
                         * commits, so its accesses all take the function. */
                        if (&vm_inline_ok) vm_inline_ok = 0;
                    }
                }
            }
        }
    } else {
        /* first fit, in units, at the alignment asked */
        const unsigned n = (unsigned)(bytes / SW_UNIT);
        unsigned step = alignment > SW_UNIT ? (unsigned)(alignment / SW_UNIT) : 1u;
        sw_range* slot = NULL;
        for (int i = 0; i < SW_SMALL_MAX && !slot; i++)
            if (!s_small[i].base) slot = &s_small[i];
        for (unsigned u = 0; slot && !got && u + n <= SW_SMALL_UNITS; u += step) {
            if ((s_small_base + (uintptr_t)u * SW_UNIT) & (alignment ? alignment - 1 : 0)) continue;
            unsigned k = 0;
            while (k < n && !((s_small_used[(u + k) >> 6] >> ((u + k) & 63u)) & 1u)) k++;
            if (k < n) continue;
            for (k = 0; k < n; k++) s_small_used[(u + k) >> 6] |= (uint64_t)1 << ((u + k) & 63u);
            slot->base = s_small_base + (uintptr_t)u * SW_UNIT;
            slot->size = bytes;
            got = (void*)slot->base;
        }
    }
    sw_unlock();
    return got;
}

int ps3_console_vm_release(void* base, size_t bytes)
{
    int rc = -1;
    sw_lock();
    sw_range* r = sw_find((uintptr_t)base);
    if (r && r->base == (uintptr_t)base && r->size == bytes) {
        if (r >= s_small && r < s_small + SW_SMALL_MAX) {
            const unsigned u0 = (unsigned)((r->base - s_small_base) / SW_UNIT), n = (unsigned)(bytes / SW_UNIT);
            for (unsigned k = 0; k < n; k++) s_small_used[(u0 + k) >> 6] &= ~((uint64_t)1 << ((u0 + k) & 63u));
        } else if (r == &s_big[0]) {
            __atomic_store_n(&g_ps3_switch_vm_map, (const uint64_t*)NULL, __ATOMIC_RELEASE);
        }
        r->base = 0; r->size = 0;
        rc = 0;
    }
    sw_unlock();
    return rc;
}

static u32 sw_perm(int prot)
{
    return (prot & PS3_CONSOLE_PROT_WRITE) ? Perm_Rw : (prot & PS3_CONSOLE_PROT_READ) ? Perm_R : Perm_None;
}

int ps3_console_vm_commit(void* address, size_t bytes, int prot)
{
    const uintptr_t a0 = (uintptr_t)address;
    if ((a0 & (SW_UNIT - 1)) || (bytes & (SW_UNIT - 1)) || bytes == 0) return -1;
    const Result rc = svcMapPhysicalMemory(address, bytes);
    if (R_FAILED(rc)) {
        static int said;
        if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
            u64 total = 0, used = 0;
            svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
            svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
            fprintf(stderr, "[switch] commit of %llu KB at %p failed (0x%x): %llu of %llu MB in use, "
                            "%llu MB of it committed here\n",
                    (unsigned long long)(bytes >> 10), address, (unsigned)rc,
                    (unsigned long long)(used >> 20), (unsigned long long)(total >> 20),
                    (unsigned long long)(s_committed_units >> 4));
        }
        return -1;
    }
    /* A unit that was here before is cleared (see s_big_stale). */
    for (uintptr_t u = a0; u < a0 + bytes; u += SW_UNIT) {
        uint64_t bit = 0;
        uint64_t* w = stale_word(u, &bit);
        if (w && (__atomic_fetch_and(w, ~bit, __ATOMIC_ACQ_REL) & bit)) memset((void*)u, 0, SW_UNIT);
    }
    /* New memory is read-write. With faults, a unit committed inaccessible
     * (console_vm.c opens the part of it that was asked for) is closed; with
     * explicit commits it stays open, as nothing could commit the rest of it
     * later (switch_vm.h). Read-only is kept either way. */
    const u32 perm = sw_perm(prot);
    if (perm == Perm_R || (perm == Perm_None && s_fault > 0))
        svcSetMemoryPermission(address, bytes, perm);
    __atomic_add_fetch(&s_committed_units, bytes / SW_UNIT, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_commit_calls, 1, __ATOMIC_RELAXED);
    if (s_big[0].base && a0 >= s_big[0].base && a0 - s_big[0].base < s_big[0].size) {
        const uint32_t u0 = (uint32_t)((a0 - s_big[0].base) / SW_UNIT);
        for (uint32_t k = 0; k < bytes / SW_UNIT; k++) map_set(u0 + k);
        __atomic_store_n(&s_pages_new, 1, __ATOMIC_RELEASE);
    }
    return 0;
}

int ps3_console_vm_decommit(void* address, size_t bytes)
{
    const uintptr_t a0 = (uintptr_t)address;
    if ((a0 & (SW_UNIT - 1)) || (bytes & (SW_UNIT - 1)) || bytes == 0) return -1;
    if (s_big[0].base && a0 >= s_big[0].base && a0 - s_big[0].base < s_big[0].size) {
        const uint32_t u0 = (uint32_t)((a0 - s_big[0].base) / SW_UNIT);
        for (uint32_t k = 0; k < bytes / SW_UNIT; k++) map_clr(u0 + k);
    }
    for (uintptr_t u = a0; u < a0 + bytes; u += SW_UNIT) {
        uint64_t bit = 0;
        uint64_t* w = stale_word(u, &bit);
        if (w) __atomic_or_fetch(w, bit, __ATOMIC_RELEASE);
    }
    svcSetMemoryPermission(address, bytes, Perm_Rw);        /* the kernel unmaps read-write memory */
    const Result rc = svcUnmapPhysicalMemory(address, bytes);
    if (R_FAILED(rc)) {
        static int said;
        if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
            fprintf(stderr, "[switch] %llu KB at %p could not be given back (0x%x)\n",
                    (unsigned long long)(bytes >> 10), address, (unsigned)rc);
        return -1;
    }
    __atomic_sub_fetch(&s_committed_units, bytes / SW_UNIT, __ATOMIC_RELAXED);
    return 0;
}

int ps3_console_vm_protect(void* address, size_t bytes, int prot)
{
    return R_SUCCEEDED(svcSetMemoryPermission(address, bytes, sw_perm(prot))) ? 0 : -1;
}

int ps3_console_vm_query(void* address, void** start, void** end, int* prot)
{
    MemoryInfo mi;
    u32 pageinfo = 0;
    memset(&mi, 0, sizeof mi);
    if (R_FAILED(svcQueryMemory(&mi, &pageinfo, (u64)(uintptr_t)address))) return 0;
    if ((mi.type & MemState_Type) == MemType_Unmapped) return 0;
    *start = (void*)(uintptr_t)mi.addr;
    *end   = (void*)(uintptr_t)(mi.addr + mi.size);
    *prot  = ((mi.perm & Perm_R) ? PS3_CONSOLE_PROT_READ  : 0) |
             ((mi.perm & Perm_W) ? PS3_CONSOLE_PROT_WRITE : 0) |
             ((mi.perm & Perm_X) ? PS3_CONSOLE_PROT_EXEC  : 0);
    return 1;
}

void ps3_switch_vm_stats(uint64_t* committed_bytes, uint64_t* commit_calls)
{
    if (committed_bytes) *committed_bytes = s_committed_units * SW_UNIT;
    if (commit_calls) *commit_calls = s_commit_calls;
}

/* ---- commits without faults (switch_vm.h) ------------------------------------- */

static int guest_space(void)
{
    return s_fault == 0 && vm_base && (uintptr_t)vm_base == s_big[0].base;
}

/* PS3_SWITCH_PRECOMMIT=<from>-<to>[,<from>-<to>...] (guest addresses, hex):
 * ranges committed whole at the first demand, in the explicit mode. Host
 * code reaches guest memory through pointers of its own all over the runtime
 * and a port (the thread-local block, a save's buffers), and where no fault
 * is handed back each such place would have to commit first; a title's main
 * memory committed up front (00010000-10000000) takes most of them away. */
static void precommit_once(void)
{
    static int done;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) return;
    const char* e = getenv("PS3_SWITCH_PRECOMMIT");
    while (e && *e) {
        char* end;
        const unsigned long long a = strtoull(e, &end, 16);
        if (*end != '-') break;
        const unsigned long long b = strtoull(end + 1, &end, 16);
        if (b > a && b <= s_big[0].size) {
            /* (a line before as well: a commit the console ends the program in leaves the one before it) */
            fprintf(stderr, "[switch] guest %08llX-%08llX: committing\n", a, b);
            const u64 t0 = armGetSystemTick();
            const int ok = vm_commit_reserved(vm_base + a, b - a) != 0;
            fprintf(stderr, "[switch] guest %08llX-%08llX committed up front%s (%llu ms)\n", a, b, ok ? "" : ": FAILED",
                    (unsigned long long)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
        }
        e = (*end == ',') ? end + 1 : NULL;
    }
}

/* Commit what is still reserved under guest [ea, ea+n). */
static void demand_commit(uint32_t ea, uint32_t n)
{
    if (!guest_space()) return;
    precommit_once();
    const uint32_t last = (uint32_t)(s_big[0].size / SW_UNIT) - 1;
    uint32_t u0 = ea >> 16;
    uint32_t u1 = (uint32_t)(((uint64_t)ea + (n ? n : 1u) - 1) >> 16);
    if (u0 > last) return;
    if (u1 > last) u1 = last;
    for (uint32_t u = u0; u <= u1; u++) {
        if (map_get(u)) continue;
        /* With it, the run of unmapped units around it, within its megabyte:
         * one kernel call, and one page-table pass in the lifted code's slow
         * path, for what the title is about to walk through anyway. */
        const uint32_t g0 = u - (u % s_demand_units);
        uint32_t g1 = g0 + s_demand_units - 1;
        if (g1 > last) g1 = last;
        uint32_t lo = u, hi = u;
        while (lo > g0 && !map_get(lo - 1)) lo--;
        while (hi < g1 && !map_get(hi + 1)) hi++;
        vm_commit_reserved(vm_base + ((uintptr_t)lo << 16), (uint64_t)(hi - lo + 1) << 16);
        u = hi;
    }
}

int ps3_switch_vm_demand(uint32_t ea, uint32_t n)
{
    demand_commit(ea, n);
    /* Committed here just now, or by host code since the page table was last
     * made (an allocation the runtime handed out, a touch): either way it has
     * pages to open. */
    return __atomic_load_n(&s_pages_new, __ATOMIC_ACQUIRE) &&
           __atomic_exchange_n(&s_pages_new, 0, __ATOMIC_ACQ_REL);
}

void ps3_switch_vm_touch_slow(uint32_t ea) { demand_commit(ea, 1); }

/* Host code about to read or write guest [ea, ea+n) through a pointer of its
 * own (a file read into a guest buffer): the units under it are committed.
 * The lifted code's page table hears of them at its next slow access. */
void ps3_switch_vm_touch_range(uint32_t ea, uint64_t n)
{
    if (!n) return;
    const uint64_t room = 0x100000000ull - ea;
    if (n > room) n = room;
    demand_commit(ea, n > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)n);
}

int ps3_switch_vm_page_ready(uint32_t page)
{
    if (!guest_space()) return 1;      /* faults commit, or guest memory that is not a reservation: all there */
    return page < SW_MAP_UNITS ? map_get(page) : 0;
}

/* A data abort the kernel handed back, at host address `far`: in the fault
 * mode, a page that is still reserved is committed, its whole unit with it.
 * 1 when that was the case and the access can run again. (A title with a
 * commit handler of its own never gets that far; this is for the programs
 * that have none.) */
int ps3_switch_vm_fault(uintptr_t far)
{
    if (s_fault <= 0) return 0;
    sw_lock();
    const int ours = sw_find(far) != NULL;
    sw_unlock();
    if (!ours) return 0;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery((LPCVOID)far, &mi, sizeof mi) || mi.State != MEM_RESERVE) return 0;
    return vm_commit_reserved((void*)(far & ~(SW_UNIT - 1)), SW_UNIT) != 0;
}

/* ---- mmap, munmap, mprotect, madvise ------------------------------------------ *
 *
 * newlib has none, and runtime/memory/vm.h and the toolkit's own programs are
 * written against them where the host is not Windows. Anonymous memory only,
 * and all of it the shim's (console_vm.c): a mapping of 256 MB or more is a
 * guest address space, reserved, whose pages are committed as switch_vm.h
 * says; a smaller one is committed at once. mprotect commits what is still
 * reserved of the range before it opens it, which is what vm_commit asks of
 * it. */
static int res_bounds(uintptr_t a, uintptr_t* base, size_t* size)
{
    sw_lock();
    sw_range* r = sw_find(a);
    if (r) { *base = r->base; *size = r->size; }
    sw_unlock();
    return r != NULL;
}

void* mmap(void* addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    (void)offset;
    if (!length || fd != -1 || !(flags & MAP_ANONYMOUS)) { errno = EINVAL; return MAP_FAILED; }
    if (addr) { errno = ENOMEM; return MAP_FAILED; }        /* no placement */
    void* p;
    if (length >= SW_BIG) {
        /* vm.h maps twice the space and trims to a 4 GB-aligned half: an
         * address space here is aligned to begin with, and the trim's munmap
         * finds nothing. */
        const size_t want = length > SW_WIN_SPAN ? (size_t)SW_WIN_SPAN : length;
        p = VirtualAlloc(NULL, want, MEM_RESERVE, PAGE_READWRITE);
    } else {
        p = VirtualAlloc(NULL, length, MEM_RESERVE | MEM_COMMIT,
                         (prot & PROT_WRITE) ? PAGE_READWRITE : (prot & PROT_READ) ? PAGE_READONLY : PAGE_NOACCESS);
    }
    if (!p) { errno = ENOMEM; return MAP_FAILED; }
    return p;
}

int munmap(void* addr, size_t length)
{
    uintptr_t base; size_t size;
    if (res_bounds((uintptr_t)addr, &base, &size)) {
        if (base == (uintptr_t)addr && length >= size) return VirtualFree(addr, 0, MEM_RELEASE) ? 0 : -1;
        return VirtualFree(addr, length, MEM_DECOMMIT) ? 0 : -1;
    }
    /* The tail of an over-sized request that became one address space. */
    for (int i = 0; i < SW_WIN_MAX; i++) {
        const uintptr_t slot = s_big_base + (uintptr_t)i * SW_WIN_SLOT;
        if (s_big_base && (uintptr_t)addr >= slot && (uintptr_t)addr < slot + SW_WIN_SLOT) return 0;
    }
    errno = EINVAL;
    return -1;
}

int mprotect(void* addr, size_t length, int prot)
{
    const uintptr_t a0 = (uintptr_t)addr & ~(SW_PAGE - 1);
    uintptr_t a1 = ((uintptr_t)addr + length + SW_PAGE - 1) & ~(SW_PAGE - 1);
    uintptr_t base; size_t size;
    if (!res_bounds(a0, &base, &size)) {
        /* the program's own memory: a guard page in the heap */
        if (ps3_console_vm_protect((void*)a0, a1 - a0,
                                   ((prot & PROT_READ) ? PS3_CONSOLE_PROT_READ : 0) |
                                   ((prot & PROT_WRITE) ? PS3_CONSOLE_PROT_WRITE : 0)) != 0) { errno = EINVAL; return -1; }
        return 0;
    }
    if (a1 > base + size) a1 = base + size;
    const DWORD want = (prot & PROT_WRITE) ? PAGE_READWRITE : (prot & PROT_READ) ? PAGE_READONLY : PAGE_NOACCESS;
    for (uintptr_t p = a0; p < a1; ) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((LPCVOID)p, &mi, sizeof mi)) { errno = EINVAL; return -1; }
        uintptr_t end = (uintptr_t)mi.BaseAddress + mi.RegionSize;
        if (end > a1) end = a1;
        if (end <= p) { errno = EINVAL; return -1; }
        if (mi.State == MEM_RESERVE) {
            /* Opening commits; closing what was never committed is nothing. */
            if (want != PAGE_NOACCESS && !VirtualAlloc((LPVOID)p, end - p, MEM_COMMIT, want)) { errno = ENOMEM; return -1; }
        } else if (mi.State == MEM_COMMIT && mi.Protect != want) {
            DWORD old;
            if (!VirtualProtect((LPVOID)p, end - p, want, &old)) { errno = EINVAL; return -1; }
        }
        p = end;
    }
    return 0;
}

int madvise(void* addr, size_t length, int advice)
{
    (void)addr; (void)length; (void)advice;
    return 0;
}

#else
typedef int ps3recomp_switch_host_unused;
#endif /* __SWITCH__ */
