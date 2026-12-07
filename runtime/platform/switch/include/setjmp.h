/*
 * ps3recomp - <setjmp.h> for Nintendo Switch homebrew
 *
 * _setjmp and _longjmp are the BSD spellings of "without the signal mask",
 * and sigsetjmp, siglongjmp and sigjmp_buf POSIX's spellings of "with it if
 * asked". newlib's setjmp never saves a mask (there are no signals here), so
 * they are all the same thing.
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
#ifndef sigsetjmp
typedef jmp_buf sigjmp_buf;
#  define sigsetjmp(env, savemask) setjmp(env)
#  define siglongjmp(env, val)     longjmp(env, val)
#endif

#endif /* PS3RECOMP_SWITCH_SETJMP_H */
