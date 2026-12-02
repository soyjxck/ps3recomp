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

static void* trampoline(void* p)
{
    sw_thread* t = (sw_thread*)p;
    t_self = t;
    ps3_console_thread_enter();
    void* rc = t->fn(t->arg);
    finish_self();
    return rc;
}

int __wrap_pthread_attr_setstacksize(pthread_attr_t* attr, size_t size)
{
    return __real_pthread_attr_setstacksize(attr, ps3_console_thread_stack(size));
}

int __wrap_pthread_create(pthread_t* out, const pthread_attr_t* attr, void* (*fn)(void*), void* arg)
{
    reap();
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

#else
typedef int ps3_switch_thread_not_built_here;
#endif /* __SWITCH__ */
