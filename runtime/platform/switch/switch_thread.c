/*
 * ps3recomp - threads on Nintendo Switch homebrew
 *
 * newlib's pthreads here are libnx threads, and three things about them are
 * not what code written for a desktop expects:
 *
 *   - A stack is heap memory, committed whole when the thread is made. Every
 *     size asked for goes through ps3_console_thread_stack (switch_host.c),
 *     which cuts a desktop-sized request down, and a thread made with no
 *     size gets that function's default rather than libnx's 128 KB.
 *   - There is no detached thread: pthread_detach fails, and a thread nobody
 *     joins keeps its stack and its slot of the 96 threads a process may
 *     have. A detached thread is joined here instead, by whoever next makes
 *     or detaches a thread, once its routine has returned.
 *   - Threads have no names. They are kept here (ps3_switch_thread_name) for
 *     the logs.
 *   - A thread runs on one core: libnx makes it on the process's default
 *     core with an affinity of that core alone, so every thread of a port
 *     would share one of the three a game has. Each thread made here is
 *     given all of the process's cores, with its preferred core taken in
 *     turn, so the kernel can move it to an idle one
 *     (PS3_SWITCH_CORES=one keeps libnx's way, to compare).
 *   - PS3_SWITCH_CPU_REPORT=<seconds> (10 unless set; 0 turns it off): every
 *     so often the log says how busy the threads made here were, each as a
 *     share of one core, from the kernel's count of each thread's time.
 *   - PS3_SWITCH_PROFILE=<file> (off unless set): a sampling profiler. 250
 *     times a second each thread that ran since the last look is paused, its
 *     pc and lr read (svcGetThreadContext3) and it is let go; the samples go
 *     to <file> as records, the thread names to <file>.names
 *     (tools/switch_profile.py names the functions from the build's ELF).
 *
 * The wrappers are the linker's (--wrap, set in this folder's
 * CMakeLists.txt), so every caller in the image goes through them: the
 * runtime's CreateThread (runtime/platform/win32_compat.c), its direct
 * pthread_create calls, and the C++ library's std::thread.
 */
#if defined(__SWITCH__)

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <switch.h>

#include "../host_console.h"

int  __real_pthread_create(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
int  __real_pthread_join(pthread_t, void**);
int  __real_pthread_attr_setstacksize(pthread_attr_t*, size_t);

typedef struct sw_thread {
    struct sw_thread* next;
    pthread_t         pt;
    void*           (*fn)(void*);
    void*             arg;
    int               detached, finished;   /* under s_mu */
    char              name[32];
    Handle            handle;               /* its own, set when it starts (0 before) */
    u64               ticks_seen;           /* its CPU ticks at the last report */
    u64               prof_ticks;           /* ... at the profiler's last look (PS3_SWITCH_PROFILE) */
} sw_thread;

static Mutex      s_mu;
static sw_thread* s_live;                   /* every thread made here that nobody has joined */
static _Thread_local sw_thread* t_self;
static unsigned   s_made, s_peak, s_now;

/* The threads that are detached and done: unlink them under the lock, join
 * them outside it (the join returns as soon as the thread has left). */
static void reap(void)
{
    sw_thread* dead = NULL;
    mutexLock(&s_mu);
    for (sw_thread** p = &s_live; *p; ) {
        sw_thread* t = *p;
        if (t->detached && t->finished) { *p = t->next; t->next = dead; dead = t; }
        else p = &t->next;
    }
    mutexUnlock(&s_mu);
    while (dead) {
        sw_thread* t = dead;
        dead = t->next;
        __real_pthread_join(t->pt, NULL);
        mutexLock(&s_mu); s_now--; mutexUnlock(&s_mu);
        free(t);
    }
}

static void finish_self(void)
{
    sw_thread* t = t_self;
    if (!t) return;
    t_self = NULL;
    mutexLock(&s_mu);
    t->finished = 1;
    mutexUnlock(&s_mu);
}

/* The process's cores, and the preferred core of the next thread. */
static void spread_self(void)
{
    static int s_mode = -1;   /* 1: spread, 0: libnx's one core */
    static u64 s_mask;
    static unsigned s_turn;
    if (s_mode < 0) {
        const char* e = getenv("PS3_SWITCH_CORES");
        u64 mask = 0;
        s_mode = !(e && !strcmp(e, "one")) && R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) &&
                 mask != 0;
        s_mask = mask;
        fprintf(stderr, "[switch-thread] threads %s (cores 0x%llx)\n",
                s_mode ? "on every core of the process, preferred core in turn" : "each on one core (libnx's)",
                (unsigned long long)mask);
    }
    if (!s_mode) return;
    int cores[4], n = 0;
    for (int c = 0; c < 4; c++)
        if (s_mask & (1ull << c)) cores[n++] = c;
    if (!n) return;
    const int preferred = cores[__atomic_fetch_add(&s_turn, 1, __ATOMIC_RELAXED) % (unsigned)n];
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, preferred, (u32)s_mask);
}

static void* trampoline(void* p)
{
    sw_thread* t = (sw_thread*)p;
    t_self = t;
    t->handle = threadGetCurHandle();
    spread_self();
    ps3_console_thread_enter();
    void* rc = t->fn(t->arg);
    finish_self();
    return rc;
}

int __wrap_pthread_attr_setstacksize(pthread_attr_t* attr, size_t size)
{
    return __real_pthread_attr_setstacksize(attr, ps3_console_thread_stack(size));
}

static void cpu_report_start(void);

int __wrap_pthread_create(pthread_t* out, const pthread_attr_t* attr, void* (*fn)(void*), void* arg)
{
    reap();
    cpu_report_start();
    sw_thread* t = (sw_thread*)calloc(1, sizeof *t);
    if (!t) return ENOMEM;
    t->fn = fn;
    t->arg = arg;

    /* The attributes are remade: the stack this host gives for the size asked
     * (none: its default, not libnx's 128 KB), and joinable whatever was
     * asked, since a detached thread is one this file joins. */
    pthread_attr_t own;
    size_t have = 0;
    int detach = PTHREAD_CREATE_JOINABLE;
    if (attr) {
        pthread_attr_getstacksize(attr, &have);
        pthread_attr_getdetachstate(attr, &detach);
    }
    pthread_attr_init(&own);
    __real_pthread_attr_setstacksize(&own, ps3_console_thread_stack(have));
    t->detached = detach == PTHREAD_CREATE_DETACHED;
    /* Held across the create: the new thread's record must be in the list,
     * with its handle, before the thread can finish and be reaped. */
    mutexLock(&s_mu);
    const int rc = __real_pthread_create(&t->pt, &own, trampoline, t);
    if (rc == 0) {
        t->next = s_live;
        s_live = t;
        s_made++;
        if (++s_now > s_peak) s_peak = s_now;
    }
    mutexUnlock(&s_mu);
    pthread_attr_destroy(&own);
    if (rc != 0) {
        static int said;
        if (!said++) fprintf(stderr, "[switch-thread] pthread_create failed (%d) with %u threads alive\n", rc, s_now);
        free(t);
        return rc;
    }
    if (out) *out = t->pt;
    return 0;
}

static sw_thread* unlink_locked(pthread_t pt)
{
    for (sw_thread** p = &s_live; *p; p = &(*p)->next)
        if (pthread_equal((*p)->pt, pt)) { sw_thread* t = *p; *p = t->next; return t; }
    return NULL;
}

int __wrap_pthread_join(pthread_t pt, void** rc)
{
    mutexLock(&s_mu);
    sw_thread* t = unlink_locked(pt);
    mutexUnlock(&s_mu);
    const int r = __real_pthread_join(pt, rc);
    if (t) {
        mutexLock(&s_mu); s_now--; mutexUnlock(&s_mu);
        free(t);
    }
    return r;
}

int __wrap_pthread_detach(pthread_t pt)
{
    int found = 0;
    mutexLock(&s_mu);
    for (sw_thread* t = s_live; t; t = t->next)
        if (pthread_equal(t->pt, pt)) { t->detached = 1; found = 1; break; }
    mutexUnlock(&s_mu);
    if (!found) return ESRCH;       /* not made here (the main thread): nothing to give back */
    reap();
    return 0;
}

/* pthread_exit leaves without returning through the trampoline. */
void ps3_switch_thread_exiting(void) { finish_self(); }

/* A thread that must run the moment it wakes (the sound's): above the
 * others (libnx's default is 0x2C; a lower number runs first). */
void ps3_switch_thread_boost(const char* who)
{
    const Result rc = svcSetThreadPriority(CUR_THREAD_HANDLE, 0x24);
    fprintf(stderr, "[switch-thread] \"%s\" runs at priority 0x24%s\n", who ? who : "",
            R_SUCCEEDED(rc) ? "" : " (refused)");
}

/* The same for a while (an SPU pool thread running the sound's task): the
 * thread's priority before, for ps3_switch_thread_unboost; -1 if unchanged. */
int ps3_switch_thread_boost_quiet(void)
{
    s32 was = -1;
    if (R_FAILED(svcGetThreadPriority(&was, CUR_THREAD_HANDLE)) || was <= 0x24) return -1;
    return R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, 0x24)) ? (int)was : -1;
}
void ps3_switch_thread_unboost(int was)
{
    if (was >= 0) svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)was);
}

int pthread_setname_np(pthread_t pt, const char* name)
{
    mutexLock(&s_mu);
    for (sw_thread* t = s_live; t; t = t->next)
        if (pthread_equal(t->pt, pt)) { snprintf(t->name, sizeof t->name, "%s", name ? name : ""); break; }
    mutexUnlock(&s_mu);
    return 0;
}

int pthread_getattr_np(pthread_t pt, pthread_attr_t* attr)
{
    if (!attr || !pthread_equal(pt, pthread_self())) return ESRCH;
    /* libnx keeps every thread's stack range, the main thread's too. */
    const Thread* t = threadGetSelf();
    if (!t || !t->stack_mirror || !t->stack_sz) return ESRCH;
    pthread_attr_init(attr);
    return pthread_attr_setstack(attr, t->stack_mirror, t->stack_sz);
}

const char* ps3_switch_thread_name(void)
{
    return t_self && t_self->name[0] ? t_self->name : "";
}

void ps3_switch_thread_stats(unsigned* made, unsigned* alive, unsigned* peak)
{
    if (made) *made = s_made;
    if (alive) *alive = s_now;
    if (peak) *peak = s_peak;
}

/* PS3_SWITCH_CPU_REPORT: every so often, how busy each thread made here was
 * since the last report, as a share of one core (the kernel's count of the
 * thread's time), the busiest first; and all of them together, of the
 * process's cores. */
typedef struct { char name[32]; double share; } sw_busy;

/* One thread's share into the report's list, the busiest first (at most 10). */
static void busy_add(sw_busy* top, int* n, const char* name, double share)
{
    int at = *n < 10 ? *n : 10;
    while (at > 0 && top[at - 1].share < share) at--;
    if (at >= 10) return;
    const int last_kept = *n < 10 ? *n : 9;
    for (int i = last_kept; i > at; i--) top[i] = top[i - 1];
    snprintf(top[at].name, sizeof top[at].name, "%s", name);
    top[at].share = share;
    if (*n < 10) (*n)++;
}

static void cpu_report_loop(void* arg)
{
    const u64 every = (u64)(uintptr_t)arg;
    u64 mask = 0;
    svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    const int cores = __builtin_popcountll(mask);
    u64 last = armGetSystemTick();
    int failed_said = 0;
    for (;;) {
        svcSleepThread((s64)every * 1000000000LL);
        const u64 now = armGetSystemTick();
        const double span = (double)(now - last);
        last = now;
        sw_busy top[10];
        int n = 0, failed = 0;
        unsigned counted = 0;
        double all = 0;
        mutexLock(&s_mu);
        for (sw_thread* t = s_live; t; t = t->next) {
            if (!t->handle || t->finished) continue;
            u64 ticks = 0;
            if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, t->handle, UINT64_MAX))) { failed++; continue; }
            const double share = span > 0 && ticks >= t->ticks_seen ? (double)(ticks - t->ticks_seen) / span : 0;
            t->ticks_seen = ticks;
            all += share;
            counted++;
            busy_add(top, &n, t->name[0] ? t->name : "(no name)", share);
        }
        mutexUnlock(&s_mu);
        /* The process's main thread: libnx made it, not this file, so it is
         * not in the list above; the game's own first thread may run there. */
        { static u64 main_seen;
          u64 ticks = 0;
          if (R_SUCCEEDED(svcGetInfo(&ticks, InfoType_ThreadTickCount, envGetMainThreadHandle(), UINT64_MAX))) {
              const double share = span > 0 && ticks >= main_seen && main_seen ? (double)(ticks - main_seen) / span : 0;
              main_seen = ticks;
              all += share;
              counted++;
              busy_add(top, &n, "main", share);
          } }
        if (!counted) {
            if (failed && !failed_said++) fprintf(stderr, "[switch-cpu] the kernel gives no thread times here\n");
            continue;
        }
        char line[768];
        int len = snprintf(line, sizeof line, "[switch-cpu] %llus: %.2f of %d cores busy over %u threads;",
                           (unsigned long long)every, all, cores, counted);
        for (int i = 0; i < n && len < (int)sizeof line - 48; i++)
            len += snprintf(line + len, sizeof line - (size_t)len, " %s %.0f%%%s", top[i].name, top[i].share * 100,
                            i + 1 < n ? "," : "");
        fprintf(stderr, "%s\n", line);
    }
}

/* PS3_SWITCH_PROFILE=<file>: the sampling profiler (see the top of the file).
 * A record is 12 bytes, little-endian: the thread's name (an index into
 * <file>.names, one name a line, rewritten as names come), a flag word (1:
 * the libnx main thread), then pc and lr as offsets into this module (0xFFFFFFFF
 * outside it). The file starts with "DOD3PRF1", the sampling period in
 * microseconds and the module's base. A thread with no name is named by its
 * routine ("fn+<offset>"). */
typedef struct { u16 name, flags; u32 pc, lr; } prof_rec;
#define PROF_NAMES  192
#define PROF_BUF    8192
static char     s_prof_names[PROF_NAMES][40];
static int      s_prof_n_names;
static u64      s_prof_base, s_prof_size;
static FILE*    s_prof_file;
static char     s_prof_names_path[256];
static prof_rec s_prof_buf[PROF_BUF];
static int      s_prof_n;
static int      s_prof_names_dirty;

static u16 prof_name(const char* name)
{
    for (int i = 0; i < s_prof_n_names; i++)
        if (!strcmp(s_prof_names[i], name)) return (u16)i;
    if (s_prof_n_names == PROF_NAMES) return PROF_NAMES - 1;   /* the last slot takes the rest */
    snprintf(s_prof_names[s_prof_n_names], sizeof s_prof_names[0], "%s",
             s_prof_n_names == PROF_NAMES - 1 ? "(more threads)" : name);
    s_prof_names_dirty = 1;
    return (u16)s_prof_n_names++;
}
static u32 prof_off(u64 a) { return a >= s_prof_base && a - s_prof_base < s_prof_size ? (u32)(a - s_prof_base) : 0xFFFFFFFFu; }

/* One thread looked at: 1 if it was sampled. Under s_mu (the name and the record are the sampler's alone). */
static int prof_sample(Handle h, const char* name, u16 flags)
{
    if (R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused))) return 0;
    ThreadContext c;
    const Result rc = svcGetThreadContext3(&c, h);
    svcSetThreadActivity(h, ThreadActivity_Runnable);
    if (R_FAILED(rc) || s_prof_n == PROF_BUF) return 0;
    prof_rec* r = &s_prof_buf[s_prof_n++];
    r->name = prof_name(name);
    r->flags = flags;
    r->pc = prof_off(c.pc.x);
    r->lr = prof_off(c.lr);
    return 1;
}

/* The names are the sampler's alone, so no lock. */
static void prof_flush(void)
{
    fflush(s_prof_file);
    if (s_prof_names_dirty) {
        s_prof_names_dirty = 0;
        FILE* f = fopen(s_prof_names_path, "w");
        if (f) {
            for (int i = 0; i < s_prof_n_names; i++) fprintf(f, "%s\n", s_prof_names[i]);
            fclose(f);
        }
    }
}

static void prof_loop(void* arg)
{
    (void)arg;
    const Handle main_thread = envGetMainThreadHandle();
    u64 main_ticks = 0;
    u64 last_flush = armGetSystemTick();
    char name[40];
    for (;;) {
        svcSleepThread(4000000);   /* 250 a second */
        /* a copy of what is needed under the lock, the records too: the file is written outside it */
        static prof_rec out[PROF_BUF];
        int n_out = 0;
        mutexLock(&s_mu);
        for (sw_thread* t = s_live; t; t = t->next) {
            if (!t->handle || t->finished) continue;
            u64 ticks = 0;
            if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, t->handle, UINT64_MAX)) || ticks == t->prof_ticks)
                continue;   /* it did not run since the last look */
            t->prof_ticks = ticks;
            if (t->name[0]) snprintf(name, sizeof name, "%s", t->name);
            else snprintf(name, sizeof name, "fn+0x%x", (unsigned)prof_off((u64)(uintptr_t)t->fn));
            (void)prof_sample(t->handle, name, 0);
        }
        u64 ticks = 0;
        if (main_thread && R_SUCCEEDED(svcGetInfo(&ticks, InfoType_ThreadTickCount, main_thread, UINT64_MAX)) &&
            ticks != main_ticks) {
            main_ticks = ticks;
            (void)prof_sample(main_thread, "main (libnx)", 1);
        }
        if (s_prof_n) { memcpy(out, s_prof_buf, (size_t)s_prof_n * sizeof out[0]); n_out = s_prof_n; s_prof_n = 0; }
        mutexUnlock(&s_mu);
        if (n_out) fwrite(out, sizeof out[0], (size_t)n_out, s_prof_file);
        const u64 now = armGetSystemTick();
        if (armTicksToNs(now - last_flush) >= 2000000000ull) {
            last_flush = now;
            prof_flush();
        }
    }
}

static void prof_start(void)
{
    const char* path = getenv("PS3_SWITCH_PROFILE");
    if (!path || !*path || !strcmp(path, "0")) return;
    MemoryInfo mi;
    u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&prof_start))) return;
    s_prof_base = mi.addr;
    /* the module: its code, then its read-only data and data, one after another */
    u64 end = mi.addr + mi.size;
    for (int i = 0; i < 2 && R_SUCCEEDED(svcQueryMemory(&mi, &pi, end)) && mi.type != MemType_Unmapped; i++) end = mi.addr + mi.size;
    s_prof_size = end - s_prof_base;
    s_prof_file = fopen(path, "wb");
    if (!s_prof_file) { fprintf(stderr, "[switch-profile] %s could not be made\n", path); return; }
    snprintf(s_prof_names_path, sizeof s_prof_names_path, "%s.names", path);
    const u32 period_us = 4000;
    fwrite("DOD3PRF1", 1, 8, s_prof_file);
    fwrite(&period_us, 4, 1, s_prof_file);
    fwrite(&s_prof_base, 8, 1, s_prof_file);
    static Thread sampler;
    /* above everything it samples, as the CPU report; it sleeps nearly always */
    if (R_SUCCEEDED(threadCreate(&sampler, prof_loop, NULL, NULL, 0x10000, 0x20, -2)) && R_SUCCEEDED(threadStart(&sampler)))
        fprintf(stderr, "[switch-profile] sampling every 4 ms into %s (module at 0x%llx, 0x%llx bytes)\n", path,
                (unsigned long long)s_prof_base, (unsigned long long)s_prof_size);
}

static void cpu_report_start(void)
{
    static int started;
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
    prof_start();
    const char* e = getenv("PS3_SWITCH_CPU_REPORT");
    const long every = e ? strtol(e, NULL, 10) : 10;
    if (every <= 0) return;
    static Thread reporter;
    /* above the threads it counts (0x2C), so that a busy process still gets its line; it sleeps nearly always */
    if (R_SUCCEEDED(threadCreate(&reporter, cpu_report_loop, (void*)(uintptr_t)every, NULL, 0x10000, 0x20, -2)))
        threadStart(&reporter);
}

#else
typedef int ps3_switch_thread_not_built_here;
#endif /* __SWITCH__ */
