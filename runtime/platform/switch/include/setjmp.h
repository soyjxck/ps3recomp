/*
 * ps3recomp - <setjmp.h> for Nintendo Switch homebrew
 *
 * _setjmp and _longjmp are the BSD spellings of "without the signal mask".
 * newlib's setjmp never saves one, so they are the same thing here.
 */
#ifndef PS3RECOMP_SWITCH_SETJMP_H
#define PS3RECOMP_SWITCH_SETJMP_H

#include_next <setjmp.h>

#ifndef _setjmp
#  define _setjmp(env)       setjmp(env)
#endif
#ifndef _longjmp
#  define _longjmp(env, val) longjmp(env, val)
#endif

#endif /* PS3RECOMP_SWITCH_SETJMP_H */
