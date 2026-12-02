/*
 * ps3recomp - <time.h> for Nintendo Switch homebrew
 *
 * newlib's, and timegm, which it does not have (switch_posix.c).
 */
#ifndef PS3RECOMP_SWITCH_TIME_H
#define PS3RECOMP_SWITCH_TIME_H

#include_next <time.h>

#ifdef __cplusplus
extern "C" {
#endif

time_t timegm(struct tm* tm);

/* newlib's clock_gettime here knows the realtime and the monotonic clock. A
 * thread's CPU time is read where it is only reported (a benchmark's
 * figures): the monotonic clock stands in, so those read as wall time. */
#ifndef CLOCK_THREAD_CPUTIME_ID
#  define CLOCK_THREAD_CPUTIME_ID CLOCK_MONOTONIC
#endif

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SWITCH_TIME_H */
