/*
 * ps3recomp - <pthread.h> for Nintendo Switch homebrew
 *
 * newlib's, with the two things it declares only under feature macros this
 * target does not set, or not at all. Both are defined in
 * runtime/platform/switch (switch_posix.c, switch_thread.c).
 */
#ifndef PS3RECOMP_SWITCH_PTHREAD_H
#define PS3RECOMP_SWITCH_PTHREAD_H

#include_next <pthread.h>
#include <time.h>

/* newlib names no minimum; libnx needs room for the thread's own block. */
#ifndef PTHREAD_STACK_MIN
#  define PTHREAD_STACK_MIN 0x4000
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Polls pthread_mutex_trylock against the absolute CLOCK_REALTIME deadline,
 * as runtime/platform/darwin_compat.h does where macOS lacks it. */
int pthread_mutex_timedlock(pthread_mutex_t* mutex, const struct timespec* abstime);

/* The name is kept for the logs; Horizon's threads have none. */
int pthread_setname_np(pthread_t thread, const char* name);

/* The stack's bounds, which is what its callers want of it (the attribute
 * answers pthread_attr_getstack). The calling thread only: ESRCH otherwise. */
int pthread_getattr_np(pthread_t thread, pthread_attr_t* attr);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SWITCH_PTHREAD_H */
