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

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SWITCH_TIME_H */
