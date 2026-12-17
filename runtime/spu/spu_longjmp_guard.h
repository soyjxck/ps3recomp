/*
 * ps3recomp - whether a Windows SPU longjmp may clear jmp_buf.Frame
 *
 * spu_jmp_no_unwind zeros Frame so longjmp restores registers and does not
 * walk the host frames between the halt and spu_run_with_halt. ucrtbase
 * rejects a jmp_buf whose Frame is 0 when Control Flow Guard is on for the
 * process: longjmp fail-fasts (0xc0000409, FAST_FAIL_INVALID_SET_OF_CONTEXT)
 * and the process ends before the runtime can log it. Exploit protection
 * can force CFG onto an exe that was not linked with /GUARD:CF, which is
 * the launch crash in issue 53. A CET shadow stack breaks the same direct
 * jump (0xc00000ff): Frame 0 does not unwind the shadow stack.
 *
 * Either mitigation has to leave Frame as setjmp wrote it, so longjmp takes
 * the unwind it already takes when SPU_LONGJMP_UNWIND is set.
 */
#ifndef PS3RECOMP_SPU_LONGJMP_GUARD_H
#define PS3RECOMP_SPU_LONGJMP_GUARD_H

#if defined(_WIN64) && defined(_MSC_VER)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <setjmp.h>
#endif

/* 1 when Frame must be left intact. Cached: this runs on every SPU halt. */
static inline int spu_longjmp_cfg_needs_unwind(void)
{
#if defined(_WIN64) && defined(_MSC_VER)
    static int s_need = -1;
    DWORD flags;
    if (s_need >= 0) return s_need;
    s_need = 0;
    flags = 0;
    /* ProcessControlFlowGuardPolicy: EnableControlFlowGuard is bit 0. */
    if (GetProcessMitigationPolicy(GetCurrentProcess(), ProcessControlFlowGuardPolicy,
                                   &flags, sizeof flags) && (flags & 1u))
        s_need = 1;
    /* ProcessUserShadowStackPolicy: EnableUserShadowStack is bit 0.
     * A Windows that does not know the policy returns failure; leave it off. */
    flags = 0;
    if (!s_need &&
        GetProcessMitigationPolicy(GetCurrentProcess(), ProcessUserShadowStackPolicy,
                                   &flags, sizeof flags) && (flags & 1u))
        s_need = 1;
    return s_need;
#else
    return 0;
#endif
}

/* force_unwind is the SPU_LONGJMP_UNWIND override. Otherwise Frame is cleared
 * only when the process is not under CFG or a user shadow stack. */
static inline void spu_jmp_buf_prepare(void* env, int force_unwind)
{
#if defined(_WIN64) && defined(_MSC_VER)
    if (!(force_unwind || spu_longjmp_cfg_needs_unwind()))
        ((_JUMP_BUFFER*)env)->Frame = 0;
#else
    (void)env;
    (void)force_unwind;
#endif
}

#endif
