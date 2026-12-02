/*
 * ps3recomp - thread creation on a games console (console_threads.h).
 */
#define PS3RECOMP_CONSOLE_THREADS_IMPLEMENTATION
#include "host_console.h"

#ifdef PS3RECOMP_HOST_CONSOLE

#include "console_threads.h"
#include "console_prof.h"

#include <errno.h>
#include <stdlib.h>

/* The build includes console_threads.h ahead of this file's first line, where
 * the define above has not been seen yet: here pthread_create is the C
 * library's. */
#undef pthread_create

#if defined(__ORBIS__)
/* PlayStation 4: OpenOrbis' <pthread.h> leaves this one out; the console's
 * kernel library has it. */
int pthread_attr_getstackaddr(const pthread_attr_t* attributes, void** address);
#endif

typedef struct console_thread {
    void* (*start)(void*);
    void*  argument;
    void*  stack;         /* the console's, or NULL when the C library placed it */
    size_t stack_bytes;
} console_thread;

/* Runs as the thread ends, however it ends (a return or pthread_exit). The
 * thread is still on the stack it gives back: the console keeps a returned
 * stack aside for a while before anything else is given it. */
static void console_thread_done(void* p)
{
    console_thread* t = (console_thread*)p;
    ps3_console_prof_thread_end();
    if (t->stack) ps3_console_stack_free(t->stack, t->stack_bytes);
    free(t);
}

static void* console_thread_main(void* p)
{
    console_thread* t = (console_thread*)p;
    void* result = NULL;
    ps3_console_thread_enter();
    ps3_console_prof_thread_start((void*)(uintptr_t)t->start);
    pthread_cleanup_push(console_thread_done, t);
    result = t->start(t->argument);
    pthread_cleanup_pop(1);
    return result;
}

int ps3_console_pthread_create(pthread_t* thread, const pthread_attr_t* attributes,
                               void* (*start)(void*), void* argument)
{
    console_thread* t = (console_thread*)calloc(1, sizeof *t);
    if (!t) return EAGAIN;
    t->start = start; t->argument = argument;

    /* What the caller asked for. A caller that placed a stack itself keeps it. */
    size_t asked = 0;
    void* placed = NULL;
    int detach = PTHREAD_CREATE_JOINABLE;
    if (attributes) {
        pthread_attr_getstacksize(attributes, &asked);
        /* The address by itself, not pthread_attr_getstack: glibc's getstack
         * answers with an address for attributes that place no stack (the
         * size taken off nothing), and every sized request then looked like
         * a stack the caller had placed and went through uncut. */
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
        pthread_attr_getstackaddr(attributes, &placed);
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
        pthread_attr_getdetachstate(attributes, &detach);
    }
    if (placed) {
        const int rc = pthread_create(thread, attributes, console_thread_main, t);
        if (rc != 0) free(t);
        return rc;
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, detach);
    /* A size the caller never set reads back as the C library's default,
     * which is no request: the console's default applies. */
    size_t library_default = 0;
    { pthread_attr_t fresh; pthread_attr_init(&fresh); pthread_attr_getstacksize(&fresh, &library_default);
      pthread_attr_destroy(&fresh); }
    const size_t bytes = ps3_console_thread_stack(attributes && asked != library_default ? asked : 0);
    if (bytes) {
        t->stack = ps3_console_stack_alloc(bytes);
        if (t->stack) { t->stack_bytes = bytes; pthread_attr_setstack(&attr, t->stack, bytes); }
        else pthread_attr_setstacksize(&attr, bytes);
    }
    int rc = pthread_create(thread, &attr, console_thread_main, t);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        if (t->stack) ps3_console_stack_free(t->stack, t->stack_bytes);
        free(t);
    }
    return rc;
}

#else
typedef int ps3recomp_console_threads_unused;
#endif /* PS3RECOMP_HOST_CONSOLE */
