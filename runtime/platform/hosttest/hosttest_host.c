/*
 * ps3recomp - a console's rules on a Linux desktop (PS3RECOMP_CONSOLE=hosttest).
 *
 * Not a port: a stand-in for one, so the code a console build takes (the
 * console half of the Win32 shim's memory, the commit-on-fault arena, the
 * Vulkan engine without a window, the console pad and sound back ends) can be
 * built, run and debugged where there is a debugger. It keeps to what a
 * console gives and no more:
 *
 *   - memory is reserved inaccessible and committed in 64 KiB units, with
 *     16 KiB pages for protection (a console's sizes, on a 4 KiB kernel);
 *     nothing is accessible that was not committed;
 *   - a thread's stack is capped as a console's is (PS3_CONSOLE_STACK_MB,
 *     default 32), so code that only survives on a desktop's lazily backed
 *     256 MB stacks shows here;
 *   - no pad, unless a test presses one through a file
 *     (PS3_CONSOLE_PAD_FILE); the sound is a clock that takes samples at
 *     48 kHz.
 *
 * The display is in hosttest_display.c.
 */
#if defined(PS3RECOMP_CONSOLE_HOSTTEST)

#if !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "../host_console.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

/* ---- the process ------------------------------------------------------------ */

static void  ht_stack_report(const char* when);
static void* ht_stack_reporter(void* unused);
static double s_stack_report_every;

void ps3_console_init(const char* title)
{
    fprintf(stderr, "[%s] starts (a console's rules on this host)\n", title && *title ? title : "ps3recomp");
    const char* e = getenv("PS3_CONSOLE_STACK_REPORT");
    const double every = e ? atof(e) : 0.0;
    if (every > 0.0) {
        s_stack_report_every = every < 0.5 ? 0.5 : every;
        pthread_t reporter;
        if (pthread_create(&reporter, NULL, ht_stack_reporter, NULL) == 0) pthread_detach(reporter);
    }
}

static void ht_folder(char* dir, size_t cap, const char* name)
{
    snprintf(dir, cap, "%s", name);
    const size_t n = strlen(dir);
    if (n && n + 1 < cap && dir[n - 1] != '/') { dir[n] = '/'; dir[n + 1] = 0; }
}

const char* ps3_console_data_dir(void)
{
    static char dir[1024];
    if (!dir[0]) {
        const char* e = getenv("PS3_CONSOLE_DATA_DIR");
        ht_folder(dir, sizeof dir, e && *e ? e : "./");
    }
    return dir;
}

/* PS3_CONSOLE_CONTENT_DIR: a content folder of its own, as a console that
 * runs a title from a package or an image has (a test makes it read-only).
 * Unset, the one folder is both. */
const char* ps3_console_content_dir(void)
{
    static char dir[1024];
    if (!dir[0]) {
        const char* e = getenv("PS3_CONSOLE_CONTENT_DIR");
        ht_folder(dir, sizeof dir, e && *e ? e : ps3_console_data_dir());
    }
    return dir;
}

void ps3_console_exit(int code)
{
    if (s_stack_report_every > 0.0) ht_stack_report("as the title ends");
    fflush(NULL);
    _exit(code);
}

void ps3_console_first_frame(void) { }
int  ps3_console_pump(void) { return 0; }

int ps3_console_cpu_count(void)
{
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

/* ---- threads ---------------------------------------------------------------- */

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
    if (requested < ((size_t)2 << 20)) requested = (size_t)2 << 20;
    return requested > cap ? cap : requested;
}

/* The stacks are placed here, as a console's host places them (and so that
 * path of console_threads.c runs here too): each above an inaccessible 64 KiB,
 * so running off the end faults. The kernel backs a stack as it is used, which
 * is what lets this host say how much of each was: the pages ever touched are
 * the ones in memory.
 *
 *   PS3_CONSOLE_STACK_REPORT=<seconds>   every so often, and as the title
 *       ends: the threads that used the most of their stacks, the deepest
 *       first ("[stacks] ..." on standard error), threads that have ended
 *       among them.
 *
 * A stack given back is kept aside for two seconds (its thread is still on
 * it), then emptied and handed to the next thread that asks for its size. */
#define HT_STACK_SLOTS  1024
#define HT_STACK_GUARD  ((size_t)0x10000)
#define HT_STACK_COOL   2.0

typedef struct ht_stack {
    void*     stack;        /* NULL: a free slot */
    size_t    bytes;
    size_t    peak;         /* the most any thread used of it, measured as each ended */
    double    freed_at;
    pthread_t thread;
    int       taken;        /* a thread has it (or is being started on it) */
    int       entered;      /* that thread is running, and `thread` is it */
    char      name[20];     /* the last thread's, noted as it ended */
} ht_stack;

static ht_stack      s_stacks[HT_STACK_SLOTS];
static volatile char s_stacks_busy;
static size_t        s_stack_ended, s_stack_ended_peak;
static char          s_stack_ended_name[20];

static double ht_now(void);

static void ht_stacks_lock(void)   { while (__atomic_test_and_set(&s_stacks_busy, __ATOMIC_ACQUIRE)) sched_yield(); }
static void ht_stacks_unlock(void) { __atomic_clear(&s_stacks_busy, __ATOMIC_RELEASE); }

/* How far down from its top a stack has been touched. */
static size_t ht_stack_used(const ht_stack* s)
{
    enum { CHUNK = 4096 };
    static const size_t page = 4096;
    unsigned char in_core[CHUNK];
    const uintptr_t lo = (uintptr_t)s->stack, hi = lo + s->bytes;
    /* from the low end up: the first page in memory is the deepest one used */
    for (uintptr_t at = lo; at < hi; at += (uintptr_t)CHUNK * page) {
        size_t span = hi - at;
        if (span > (size_t)CHUNK * page) span = (size_t)CHUNK * page;
        if (mincore((void*)at, span, in_core) != 0) return 0;
        for (size_t i = 0; i < span / page; i++)
            if (in_core[i] & 1) return hi - (at + i * page);
    }
    return 0;
}

void* ps3_console_stack_alloc(size_t bytes)
{
    bytes = (bytes + 0xFFFF) & ~(size_t)0xFFFF;
    const double now = ht_now();
    int slot = -1;
    ht_stacks_lock();
    for (int i = 0; i < HT_STACK_SLOTS; i++) {
        ht_stack* s = &s_stacks[i];
        if (s->stack && !s->taken && s->bytes == bytes && now - s->freed_at >= HT_STACK_COOL) {
            s->taken = 1; s->entered = 0;
            void* stack = s->stack;
            ht_stacks_unlock();
            madvise(stack, bytes, MADV_DONTNEED);   /* the next thread's use is measured from nothing */
            return stack;
        }
        if (slot < 0 && !s->stack && !s->taken) slot = i;
    }
    if (slot >= 0) s_stacks[slot].taken = 1;
    ht_stacks_unlock();
    if (slot < 0) return NULL;

    uint8_t* base = (uint8_t*)mmap(NULL, bytes + HT_STACK_GUARD, PROT_NONE,
                                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    void* stack = NULL;
    if (base != MAP_FAILED) {
        if (mprotect(base + HT_STACK_GUARD, bytes, PROT_READ | PROT_WRITE) == 0) stack = base + HT_STACK_GUARD;
        else munmap(base, bytes + HT_STACK_GUARD);
    }
    ht_stacks_lock();
    if (stack) { s_stacks[slot].stack = stack; s_stacks[slot].bytes = bytes; s_stacks[slot].entered = 0; }
    else s_stacks[slot].taken = 0;
    ht_stacks_unlock();
    return stack;
}

void ps3_console_stack_free(void* stack, size_t bytes)
{
    (void)bytes;
    /* on the thread that is ending, still on this stack */
    char name[20] = "";
    pthread_getname_np(pthread_self(), name, sizeof name);
    ht_stacks_lock();
    for (int i = 0; i < HT_STACK_SLOTS; i++) {
        ht_stack* s = &s_stacks[i];
        if (s->stack != stack) continue;
        const size_t used = ht_stack_used(s);
        if (used > s->peak) { s->peak = used; snprintf(s->name, sizeof s->name, "%s", name); }
        if (used > s_stack_ended_peak) {
            s_stack_ended_peak = used; snprintf(s_stack_ended_name, sizeof s_stack_ended_name, "%s", name);
        }
        s_stack_ended++;
        s->freed_at = ht_now(); s->taken = 0; s->entered = 0;
        break;
    }
    ht_stacks_unlock();
}

/* The threads on placed stacks, by how much of the stack each has used. */
static void ht_stack_report(const char* when)
{
    typedef struct row { size_t used, bytes; char name[20]; int live; } row;
    enum { TOP = 12 };
    row top[TOP];
    int rows = 0, live = 0, slots = 0;
    size_t total_used = 0;
    memset(top, 0, sizeof top);
    ht_stacks_lock();
    for (int i = 0; i < HT_STACK_SLOTS; i++) {
        ht_stack* s = &s_stacks[i];
        if (!s->stack) continue;
        slots++;
        row r;
        memset(&r, 0, sizeof r);
        r.bytes = s->bytes;
        if (s->taken && s->entered) {
            r.used = ht_stack_used(s); r.live = 1;
            pthread_getname_np(s->thread, r.name, sizeof r.name);
            live++;
            total_used += r.used;
        } else {
            r.used = s->peak;
            snprintf(r.name, sizeof r.name, "%s", s->name);
        }
        if (r.used == 0) continue;
        int at = rows < TOP ? rows++ : TOP - 1;
        if (at == TOP - 1 && rows == TOP && top[at].used >= r.used) continue;
        top[at] = r;
        while (at > 0 && top[at - 1].used < top[at].used) { row t = top[at - 1]; top[at - 1] = top[at]; top[at] = t; at--; }
    }
    const size_t ended = s_stack_ended, ended_peak = s_stack_ended_peak;
    char ended_name[20];
    snprintf(ended_name, sizeof ended_name, "%s", s_stack_ended_name);
    ht_stacks_unlock();
    fprintf(stderr, "[stacks] %s: %d threads on placed stacks use %.1f MiB of them; %d stacks made; %zu threads have "
            "ended, the deepest of them %.0f KiB (%s)\n", when, live, (double)total_used / 1048576.0, slots, ended,
            (double)ended_peak / 1024.0, ended_name[0] ? ended_name : "-");
    for (int i = 0; i < rows; i++)
        fprintf(stderr, "[stacks]   %-16s %8.0f KiB of %4zu MiB%s\n", top[i].name[0] ? top[i].name : "?",
                (double)top[i].used / 1024.0, top[i].bytes >> 20, top[i].live ? "" : "  (ended)");
    fflush(stderr);
}

static void* ht_stack_reporter(void* unused)
{
    (void)unused;
    pthread_setname_np(pthread_self(), "stack report");
    for (;;) {
        struct timespec t = { (time_t)s_stack_report_every, (long)((s_stack_report_every - (double)(time_t)s_stack_report_every) * 1e9) };
        nanosleep(&t, NULL);
        ht_stack_report("now");
    }
    return NULL;
}

void ps3_console_thread_enter(void)
{
#if defined(__x86_64__)
    _mm_setcsr(0x1F80u);
#endif
    /* which placed stack this thread is on, for the report */
    const uintptr_t here = (uintptr_t)__builtin_frame_address(0);
    ht_stacks_lock();
    for (int i = 0; i < HT_STACK_SLOTS; i++) {
        ht_stack* s = &s_stacks[i];
        if (s->stack && here >= (uintptr_t)s->stack && here - (uintptr_t)s->stack < s->bytes) {
            s->thread = pthread_self(); s->entered = 1;
            break;
        }
    }
    ht_stacks_unlock();
}

/* ---- memory ----------------------------------------------------------------- */

#define HT_PAGE ((size_t)0x4000)
#define HT_UNIT ((size_t)0x10000)

size_t ps3_console_page_size(void)   { return HT_PAGE; }
size_t ps3_console_commit_unit(void) { return HT_UNIT; }

static int ht_prot(int prot)
{
    return ((prot & PS3_CONSOLE_PROT_READ)  ? PROT_READ  : 0) |
           ((prot & PS3_CONSOLE_PROT_WRITE) ? PROT_WRITE : 0) |
           ((prot & PS3_CONSOLE_PROT_EXEC)  ? PROT_EXEC  : 0);
}

void* ps3_console_vm_reserve(void* at, size_t bytes, size_t alignment)
{
    if (bytes == 0 || (bytes & (HT_UNIT - 1))) return NULL;
    if (at) {
        void* p = mmap(at, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) return NULL;
        if (p != at) { munmap(p, bytes); return NULL; }
        return p;
    }
    /* as a console's host does: a guest address space on a 4 GiB boundary */
    if (bytes >= ((size_t)1 << 30) && alignment < ((size_t)1 << 32)) alignment = (size_t)1 << 32;
    if (alignment < HT_UNIT) alignment = HT_UNIT;
    uint8_t* raw = (uint8_t*)mmap(NULL, bytes + alignment, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (raw == MAP_FAILED) return NULL;
    uint8_t* base = (uint8_t*)(((uintptr_t)raw + alignment - 1) & ~(uintptr_t)(alignment - 1));
    if (base > raw) munmap(raw, (size_t)(base - raw));
    if (raw + bytes + alignment > base + bytes) munmap(base + bytes, (size_t)((raw + bytes + alignment) - (base + bytes)));
    return base;
}

int ps3_console_vm_release(void* base, size_t bytes) { return munmap(base, bytes); }

int ps3_console_vm_commit(void* address, size_t bytes, int prot)
{
    if (((uintptr_t)address & (HT_UNIT - 1)) || (bytes & (HT_UNIT - 1)) || bytes == 0) return -1;
    /* a decommit dropped the pages, so they read zero again */
    return mprotect(address, bytes, ht_prot(prot));
}

int ps3_console_vm_decommit(void* address, size_t bytes)
{
    if (((uintptr_t)address & (HT_UNIT - 1)) || (bytes & (HT_UNIT - 1)) || bytes == 0) return -1;
    if (mprotect(address, bytes, PROT_NONE) != 0) return -1;
    return madvise(address, bytes, MADV_DONTNEED);
}

int ps3_console_vm_protect(void* address, size_t bytes, int prot)
{
    if (((uintptr_t)address & (HT_PAGE - 1)) || (bytes & (HT_PAGE - 1))) return -1;
    return mprotect(address, bytes, ht_prot(prot));
}

int ps3_console_vm_query(void* address, void** start, void** end, int* prot)
{
    /* /proc/self/maps is sorted by address */
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
        if ((uintptr_t)address < (uintptr_t)lo) break;
        if ((uintptr_t)address >= (uintptr_t)hi) continue;
        *start = (void*)(uintptr_t)lo; *end = (void*)(uintptr_t)hi;
        *prot = (perms[0] == 'r' ? PS3_CONSOLE_PROT_READ : 0) | (perms[1] == 'w' ? PS3_CONSOLE_PROT_WRITE : 0) |
                (perms[2] == 'x' ? PS3_CONSOLE_PROT_EXEC : 0);
        found = 1;
    }
    fclose(f);
    return found;
}

/* ---- the pad and the sound ------------------------------------------------------ */

/* No pad, unless a test brings one: PS3_CONSOLE_PAD_FILE=<path>. Port 0 is
 * then a pad at rest, and a line in that file presses its buttons:
 *
 *   echo 0x4000 > pad.txt       # Cross (the PS3_CONSOLE_PAD_* bits) for 4 reads
 *   echo 0x0040 12 > pad.txt    # Down for 12 reads
 *
 * The file is emptied when its line is taken, which tells whoever wrote it
 * that the press went in; the buttons are let go for two reads before the
 * next line is looked for, so what reads the pad sees every press end. This
 * is the pad a title's own pages read (a launcher on the console's display);
 * cellPad's PAD_FILE presses the guest's pad without going through here. */
int ps3_console_pad_read(int port, ps3_console_pad* pad)
{
    static int s_on = -1, s_held, s_rest;
    static char s_path[512];
    static unsigned s_mask;
    memset(pad, 0, sizeof *pad);
    pad->lx = pad->ly = pad->rx = pad->ry = 128;
    if (s_on < 0) {
        const char* e = getenv("PS3_CONSOLE_PAD_FILE");
        s_on = e && *e && strlen(e) < sizeof s_path;
        if (s_on) strcpy(s_path, e);
    }
    if (!s_on || port != 0) return 0;
    if (s_held > 0) {
        if (--s_held == 0) s_rest = 2;
    } else if (s_rest > 0) {
        s_rest--;
        s_mask = 0;
    } else {
        s_mask = 0;
        FILE* f = fopen(s_path, "r");
        if (f) {
            unsigned mask = 0;
            int reads = 4;
            const int n = fscanf(f, "%i %d", (int*)&mask, &reads);
            fclose(f);
            if (n >= 1 && mask) {
                s_mask = mask & 0xFFFFu;
                s_held = reads > 0 ? reads : 4;
                f = fopen(s_path, "w");   /* taken */
                if (f) fclose(f);
            }
        }
    }
    pad->connected = 1;
    pad->buttons = (uint16_t)s_mask;
    return 1;
}

void ps3_console_pad_rumble(int port, int small_on, uint8_t large) { (void)port; (void)small_on; (void)large; }

/* A device that plays what it is given at 48 kHz and keeps at most a sixth of
 * a second: what is queued is what was submitted less what the clock has
 * played since. */
static int      s_audio_open;
static double   s_audio_t0;
static uint64_t s_audio_submitted, s_audio_dropped_before;

static double ht_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

int ps3_console_audio_open(void)
{
    s_audio_open = 1; s_audio_t0 = ht_now(); s_audio_submitted = 0; s_audio_dropped_before = 0;
    return 0;
}

void ps3_console_audio_close(void) { s_audio_open = 0; }

uint32_t ps3_console_audio_queued(void)
{
    if (!s_audio_open) return 0;
    const uint64_t played = (uint64_t)((ht_now() - s_audio_t0) * 48000.0);
    /* a device that ran dry does not catch up: what it could have played while empty is gone */
    if (played > s_audio_submitted + s_audio_dropped_before) s_audio_dropped_before = played - s_audio_submitted;
    const uint64_t done = played - s_audio_dropped_before;
    return (uint32_t)(s_audio_submitted > done ? s_audio_submitted - done : 0);
}

void ps3_console_audio_submit(const float* samples, uint32_t frames)
{
    (void)samples;
    if (!s_audio_open) return;
    const uint32_t queued = ps3_console_audio_queued();
    const uint32_t room = queued < 8192u ? 8192u - queued : 0;
    s_audio_submitted += frames > room ? room : frames;
}

#else
typedef int ps3recomp_hosttest_host_unused;
#endif /* PS3RECOMP_CONSOLE_HOSTTEST */
