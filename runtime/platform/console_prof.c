/*
 * ps3recomp - a sampling profiler for a games console (console_prof.h).
 *
 * One thread wakes every few milliseconds, sends a signal to each thread that
 * has used processor time since the last look (a waiting thread is left
 * alone: a signal would end its wait), and the handler counts where the
 * thread was. An address outside the program (the system's libraries) is
 * counted as the return address into the program nearest the top of its
 * stack, marked as such.
 */
#include "host_console.h"

#if defined(PS3RECOMP_HOST_CONSOLE) && defined(__SWITCH__)

/* The Switch: libnx delivers no signal to another thread, so the runtime's
 * calls do nothing here; switch/switch_thread.c samples by pausing threads
 * instead (PS3_SWITCH_PROFILE, tools/switch_profile.py). */
#include "console_prof.h"

void ps3_console_prof_thread_start(void* start) { (void)start; }
void ps3_console_prof_thread_end(void) {}
void ps3_console_prof_frame(void) {}
__attribute__((weak)) void ps3_console_heap_budget(size_t* left, size_t* all) { *left = 0; *all = 0; }

#elif defined(PS3RECOMP_HOST_CONSOLE)

#include "console_prof.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__linux__)
#  include <sched.h>
#  include <ucontext.h>
#else
#  include <sys/ucontext.h>
/* The console's own, by mask: its headers declare neither. */
int scePthreadSetaffinity(pthread_t thread, uint64_t mask);
int scePthreadGetname(pthread_t thread, char* name);   /* 32 bytes */
#endif

__attribute__((weak)) void ps3_console_heap_budget(size_t* left, size_t* all) { *left = 0; *all = 0; }

#define SLOTS      192
#define KEYS       8192u            /* a power of two */
#define OUTSIDE    1u               /* bit 0 of a key: the nearest caller in the program */
#define PROF_SIG   SIGPROF

typedef struct { uintptr_t key; uint32_t n; uint32_t pad; } prof_count;
typedef struct {
    volatile int live;
    pthread_t    thread;
    uint32_t     serial;
    void*        start;
    uintptr_t    stack_top;         /* an address near it */
    clockid_t    clock; int has_clock;
    uint64_t     cpu_last, cpu_window;
    prof_count* volatile counts;
    volatile uint32_t samples, dropped, sent;
    int          moved;
} prof_slot;

static prof_slot s_slot[SLOTS];
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t s_serial;
static volatile int s_on;
static int s_ms = 2, s_window = 20, s_ab = 0;
static uintptr_t s_lo, s_hi;        /* the program's code is in here */
static volatile long s_rip_at = -1; /* the program counter's place in the handler's third argument */

static uint64_t now_ns(clockid_t c)
{
    struct timespec t;
    if (clock_gettime(c, &t) != 0) return 0;
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* What the addresses in a window file are relative to. */
void ps3_console_prof_frame(void);
static uintptr_t anchor(void) { return (uintptr_t)&ps3_console_prof_frame; }

/* ---- the threads ------------------------------------------------------------ */

void ps3_console_prof_thread_start(void* start)
{
    char here;
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < SLOTS; i++) {
        prof_slot* s = &s_slot[i];
        if (s->live) continue;
        s->thread = pthread_self();
        s->serial = ++s_serial;
        s->start = start;
        s->stack_top = (uintptr_t)&here;
        s->has_clock = pthread_getcpuclockid(pthread_self(), &s->clock) == 0;
        s->cpu_last = s->has_clock ? now_ns(s->clock) : 0;
        s->cpu_window = 0;
        s->samples = s->dropped = s->sent = 0;
        s->moved = 0;
        if (s->counts) memset(s->counts, 0, KEYS * sizeof *s->counts);
        s->live = 1;
        break;
    }
    pthread_mutex_unlock(&s_lock);
}

void ps3_console_prof_thread_end(void)
{
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < SLOTS; i++)
        if (s_slot[i].live && pthread_equal(s_slot[i].thread, pthread_self())) { s_slot[i].live = 0; break; }
    pthread_mutex_unlock(&s_lock);
}

/* ---- a sample ---------------------------------------------------------------- */

static int in_program(uintptr_t a) { return a >= s_lo && a < s_hi; }

/* The layout of the context a handler gets is the kernel's, not the headers':
 * found once, from a signal a thread sends itself. The kernel's frame is rip,
 * cs, rflags, rsp, ss: a user-mode selector, flags with the bits a running
 * thread always has, and a stack pointer a little above the handler's own.
 * (The program counter itself says nothing: the signal arrives in the system
 * library that sent it.) */
static void find_context(const void* context)
{
    uintptr_t here = (uintptr_t)&context;
    const unsigned char* c = (const unsigned char*)context;
#if defined(__linux__)
    (void)c; (void)here;
    s_rip_at = (long)((const char*)&((const ucontext_t*)context)->uc_mcontext.gregs[REG_RIP] - (const char*)context);
#else
    for (long at = 0x10; at <= 0x1C0; at += 8) {
        uint64_t f[5];
        memcpy(f, c + at, sizeof f);
        const uint32_t cs = (uint32_t)(f[1] & 0xFFFF), ss = (uint32_t)(f[4] & 0xFFFF);
        if (f[0] > 0x10000 && (cs & 3) == 3 && cs < 0x100 && (ss & 3) == 3 && ss < 0x100 &&
            (f[2] & 0x202) == 0x202 && f[2] < 0x400000 && f[3] > here && f[3] - here < 65536) { s_rip_at = at; return; }
    }
#endif
}

static void on_sample(int sig, siginfo_t* info, void* context)
{
    (void)sig; (void)info;
    const int saved = errno;
    if (s_rip_at < 0) { find_context(context); errno = saved; return; }
    prof_slot* s = NULL;
    for (int i = 0; i < SLOTS; i++)
        if (s_slot[i].live && pthread_equal(s_slot[i].thread, pthread_self())) { s = &s_slot[i]; break; }
    prof_count* counts = s ? s->counts : NULL;
    if (counts) {
        uintptr_t rip, rsp;
#if defined(__linux__)
        rip = (uintptr_t)((const ucontext_t*)context)->uc_mcontext.gregs[REG_RIP];
        rsp = (uintptr_t)((const ucontext_t*)context)->uc_mcontext.gregs[REG_RSP];
#else
        memcpy(&rip, (const unsigned char*)context + s_rip_at, sizeof rip);
        memcpy(&rsp, (const unsigned char*)context + s_rip_at + 24, sizeof rsp);
#endif
        uintptr_t key = 0;
        if (in_program(rip)) key = (rip & ~(uintptr_t)15) | 2u;      /* 16 bytes of code a key; bit 1 keeps it from 0 */
        else if (rsp > s->stack_top || s->stack_top - rsp > ((uintptr_t)32 << 20)) {
            key = 2u | OUTSIDE;      /* not on this thread's stack: not looked at */
        } else {
            uintptr_t end = rsp + 2048;
            if (end > s->stack_top) end = s->stack_top;
            for (uintptr_t a = rsp & ~(uintptr_t)7; a + 8 <= end && !key; a += 8) {
                const uintptr_t v = *(const uintptr_t*)a;
                if (in_program(v)) key = (v & ~(uintptr_t)15) | 2u | OUTSIDE;
            }
            if (!key) key = 2u | OUTSIDE;
        }
        uint32_t h = (uint32_t)((key >> 4) * 2654435761u) & (KEYS - 1);
        int put = 0;
        for (uint32_t i = 0; i < 64; i++, h = (h + 1) & (KEYS - 1)) {
            if (counts[h].key == key) { counts[h].n++; put = 1; break; }
            if (!counts[h].key) { counts[h].key = key; counts[h].n = 1; put = 1; break; }
        }
        s->samples++;
        if (!put) s->dropped++;
    }
    errno = saved;
}

/* ---- frames, and the two ways of placing threads -------------------------------- */

static volatile int s_mode;                        /* 1: the busiest two on cores of their own */
static volatile uint64_t s_mode_since;
static double s_frame_ms[2]; static uint32_t s_frames[2];
static double s_seg_ms; static uint32_t s_seg_n;
static pthread_mutex_t s_frame_lock = PTHREAD_MUTEX_INITIALIZER;

static int cmp_count(const void* a, const void* b)
{
    const uint32_t x = ((const prof_count*)a)->n, y = ((const prof_count*)b)->n;
    return x < y ? 1 : x > y ? -1 : 0;
}

static int place(pthread_t t, uint64_t mask)
{
#if defined(__linux__)
    cpu_set_t set; CPU_ZERO(&set);
    for (int i = 0; i < 64; i++) if (mask >> i & 1) CPU_SET(i, &set);
    return pthread_setaffinity_np(t, sizeof set, &set);
#else
    return scePthreadSetaffinity(t, mask);
#endif
}

/* With s_lock held. */
static int set_mode(int mode)
{
    const int cpus = ps3_console_cpu_count();
    const uint64_t all = cpus >= 64 ? ~0ull : (1ull << cpus) - 1;
    int first = -1, second = -1, failed = 0;
    for (int i = 0; i < SLOTS; i++) {
        if (!s_slot[i].live) continue;
        const uint64_t c = s_slot[i].cpu_window;
        if (first < 0 || c > s_slot[first].cpu_window) { second = first; first = i; }
        else if (second < 0 || c > s_slot[second].cpu_window) second = i;
    }
    for (int i = 0; i < SLOTS; i++) {
        if (!s_slot[i].live) continue;
        /* two logical processors a core: 0 and 1, 2 and 3 */
        const uint64_t mask = !mode ? all : i == first ? 1ull : i == second ? 4ull : all & ~15ull;
        if (place(s_slot[i].thread, mask) != 0) failed++;
    }
    return failed;
}

static void name_of(const prof_slot* s, char* out, size_t n)
{
    out[0] = 0;
#if defined(__linux__)
    pthread_getname_np(s->thread, out, n);
#else
    if (n >= 64) (void)scePthreadGetname(s->thread, out);
    out[n - 1] = 0;
#endif
    for (char* p = out; *p; p++) if (*p == ' ' || *p == '\n') *p = '_';
    if (!out[0]) snprintf(out, n, "-");
}

static void write_window(int number, double seconds, double up, const char* segments)
{
    char path[512];
    snprintf(path, sizeof path, "%sprof_%02d.txt", ps3_console_data_dir(), number);
    FILE* f = fopen(path, "w");
    size_t left = 0, all = 0;
    ps3_console_heap_budget(&left, &all);
    pthread_mutex_lock(&s_frame_lock);
    const uint32_t n0 = s_frames[0], n1 = s_frames[1];
    const double m0 = n0 ? s_frame_ms[0] / n0 : 0, m1 = n1 ? s_frame_ms[1] / n1 : 0;
    s_frames[0] = s_frames[1] = 0; s_frame_ms[0] = s_frame_ms[1] = 0;
    pthread_mutex_unlock(&s_frame_lock);
    fprintf(stderr, "[prof] window %d, %.0f s up, %.1f s: %u frames, mean %.2f ms (%u placed, mean %.2f ms); heap %zu of %zu MiB left\n",
            number, up, seconds, n0, m0, n1, m1, left >> 20, all >> 20);
    if (f) {
        fprintf(f, "window %d up %.1f seconds %.2f ms %d frames %u mean %.3f placed_frames %u mean %.3f heap_left %zu heap %zu anchor %llx\n",
                number, up, seconds, s_ms, n0, m0, n1, m1, left, all, (unsigned long long)anchor());
        fputs(segments, f);
    }
    for (int i = 0; i < SLOTS; i++) {
        prof_slot* s = &s_slot[i];
        prof_count* c = s->counts;
        if (!c) continue;
        prof_count* copy = (prof_count*)malloc(KEYS * sizeof *copy);
        pthread_mutex_lock(&s_lock);
        const int live = s->live;
        const uint32_t samples = s->samples, dropped = s->dropped, sent = s->sent;
        const double cpu = (double)s->cpu_window / 1e9 / seconds * 100.0;
        char name[64];
        if (live) name_of(s, name, sizeof name); else snprintf(name, sizeof name, "(ended)");
        const uintptr_t start = (uintptr_t)s->start;
        const uint32_t serial = s->serial;
        if (copy) memcpy(copy, c, KEYS * sizeof *copy);
        memset(c, 0, KEYS * sizeof *c);
        s->samples = s->dropped = s->sent = 0;
        s->cpu_window = 0;
        pthread_mutex_unlock(&s_lock);
        if (f && copy && samples) {
            fprintf(f, "thread %u %s start %lld cpu %.1f samples %u dropped %u sent %u\n", serial, name,
                    (long long)(start - anchor()), cpu, samples, dropped, sent);
            qsort(copy, KEYS, sizeof *copy, cmp_count);
            for (uint32_t k = 0; k < KEYS && copy[k].n && k < 3000; k++)
                fprintf(f, "%c %lld %u\n", copy[k].key & OUTSIDE ? 'o' : 's',
                        copy[k].key > 64 ? (long long)((copy[k].key & ~(uintptr_t)15) - anchor()) : 0ll, copy[k].n);
        }
        free(copy);
    }
    if (f) fclose(f);
}

static void* sampler(void* arg)
{
    (void)arg;
    uint64_t start = now_ns(CLOCK_MONOTONIC), win = start, look = start;
    int number = 0;
    static char segments[16384]; size_t seg_len = 0; segments[0] = 0;
    s_mode_since = start;
    for (;;) {
        const struct timespec nap = { 0, (long)s_ms * 1000000L };
        nanosleep(&nap, NULL);
        const uint64_t t = now_ns(CLOCK_MONOTONIC);
        const uint64_t gap = t - look;
        look = t;
        pthread_mutex_lock(&s_lock);
        for (int i = 0; i < SLOTS; i++) {
            prof_slot* s = &s_slot[i];
            if (!s->live || pthread_equal(s->thread, pthread_self())) continue;
            uint64_t used = gap;
            if (s->has_clock) {
                const uint64_t c = now_ns(s->clock);
                used = c > s->cpu_last ? c - s->cpu_last : 0;
                s->cpu_last = c;
            }
            s->cpu_window += used;
            if (used * 8 < gap) continue;      /* mostly waiting: let it wait */
            if (!s->counts) s->counts = (prof_count*)calloc(KEYS, sizeof *s->counts);
            s->sent++;
            pthread_kill(s->thread, PROF_SIG);
        }
        pthread_mutex_unlock(&s_lock);
        if (s_ab && t - s_mode_since >= (uint64_t)s_ab * 1000000000ull) {
            pthread_mutex_lock(&s_frame_lock);
            if (s_seg_n && seg_len + 80 < sizeof segments)
                seg_len += (size_t)snprintf(segments + seg_len, sizeof segments - seg_len, "segment %d frames %u mean %.3f\n",
                                            s_mode, s_seg_n, s_seg_ms / s_seg_n);
            s_seg_n = 0; s_seg_ms = 0;
            pthread_mutex_unlock(&s_frame_lock);
            pthread_mutex_lock(&s_lock);
            const int failed = set_mode(!s_mode);
            pthread_mutex_unlock(&s_lock);
            static int said;
            if (!said) { said = 1; fprintf(stderr, "[prof] threads placed: %d could not be\n", failed); }
            s_mode = !s_mode; s_mode_since = now_ns(CLOCK_MONOTONIC);
        }
        if (t - win >= (uint64_t)s_window * 1000000000ull) {
            write_window(++number, (double)(t - win) / 1e9, (double)(t - start) / 1e9, segments);
            seg_len = 0; segments[0] = 0;
            win = now_ns(CLOCK_MONOTONIC);
            look = win;
            if (number >= 60) break;
        }
    }
    s_on = 0;
    return NULL;
}

/* Spins until the handler has found the context's layout, or gives up. */
__attribute__((noinline)) static int find_layout(void)
{
    volatile uint32_t n = 0;
    pthread_kill(pthread_self(), PROF_SIG);
    while (s_rip_at < 0 && n < 50000000u) n++;
    return s_rip_at >= 0;
}

static void start_profiler(void)
{
    char path[512];
    snprintf(path, sizeof path, "%sprof.txt", ps3_console_data_dir());
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        int v;
        if (sscanf(line, " ms = %d", &v) == 1 || sscanf(line, "ms=%d", &v) == 1) s_ms = v;
        else if (sscanf(line, "window=%d", &v) == 1) s_window = v;
        else if (sscanf(line, "ab=%d", &v) == 1) s_ab = v;
    }
    fclose(f);
    if (s_ms < 1) s_ms = 1;
    if (s_window < 5) s_window = 5;
    /* the program's code: the mapping this function is in, and those that touch it and can run */
    { void *a, *b; int prot = 0;
      if (!ps3_console_vm_query((void*)anchor(), &a, &b, &prot)) {
          fprintf(stderr, "[prof] no samples here: the program's own mapping is not known\n");
          return;
      }
      s_lo = (uintptr_t)a; s_hi = (uintptr_t)b;
      for (int i = 0; i < 256 && ps3_console_vm_query((void*)(s_lo - 1), &a, &b, &prot) && (prot & PS3_CONSOLE_PROT_EXEC) && (uintptr_t)a < s_lo; i++)
          s_lo = (uintptr_t)a;
      for (int i = 0; i < 256 && ps3_console_vm_query((void*)s_hi, &a, &b, &prot) && (prot & PS3_CONSOLE_PROT_EXEC) && (uintptr_t)b > s_hi; i++)
          s_hi = (uintptr_t)b; }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_sample;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(PROF_SIG, &sa, NULL) != 0 || !find_layout()) {
        fprintf(stderr, "[prof] no samples here: the signal or its context (%s)\n", strerror(errno));
        return;
    }
    pthread_t th;
    s_on = 1;
    if (pthread_create(&th, NULL, sampler, NULL) == 0) pthread_detach(th);
    fprintf(stderr, "[prof] sampling every %d ms, windows of %d s, placing turns of %d s, context at %ld, %zu MiB of code\n",
            s_ms, s_window, s_ab, s_rip_at, (size_t)(s_hi - s_lo) >> 20);
}

void ps3_console_prof_frame(void)
{
    static int begun;
    static uint64_t last;
    if (!begun) { begun = 1; start_profiler(); }
    if (!s_on) return;
    const uint64_t t = now_ns(CLOCK_MONOTONIC);
    if (last) {
        const double ms = (double)(t - last) / 1e6;
        const int m = s_mode;
        if (ms < 250.0 && t - s_mode_since > 150000000ull) {    /* a load is not a frame; the turn has settled */
            pthread_mutex_lock(&s_frame_lock);
            s_frame_ms[m] += ms; s_frames[m]++;
            s_seg_ms += ms; s_seg_n++;
            pthread_mutex_unlock(&s_frame_lock);
        }
    }
    last = t;
}

#else
typedef int ps3recomp_console_prof_unused;
#endif /* PS3RECOMP_HOST_CONSOLE */
