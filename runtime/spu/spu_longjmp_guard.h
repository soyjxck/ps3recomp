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

/* Test stand-in for GetProcessMitigationPolicy. Production calls the real one. */
#ifndef SPU_LONGJMP_QUERY_POLICY
#define SPU_LONGJMP_QUERY_POLICY GetProcessMitigationPolicy
#endif

/* 1 when Frame must be left intact. Cached: this runs on every SPU halt.
 * The cache stays -1 until both queries have finished, then one store publishes
 * the final value. SPU pool threads call this together from CreateThread. A 0
 * stored first is the answer the others keep: they skip the rest of the query
 * and spu_jmp_buf_prepare clears Frame, so CFG fail-fasts the longjmp
 * (0xc0000409). That 0 would also stay visible through the shadow-stack query. */
static inline int spu_longjmp_cfg_needs_unwind(void)
{
#if defined(_WIN64) && defined(_MSC_VER)
    static volatile int s_need = -1;
    int need;
    int seen;
    DWORD flags;
    /* One snapshot. A second read could observe a value published by another
     * thread after this one decided the cache was already final. */
    seen = s_need;
    if (seen >= 0) return seen;
    need = 0;
    flags = 0;
    /* ProcessControlFlowGuardPolicy: EnableControlFlowGuard is bit 0. */
    if (SPU_LONGJMP_QUERY_POLICY(GetCurrentProcess(), ProcessControlFlowGuardPolicy,
                                 &flags, sizeof flags) && (flags & 1u))
        need = 1;
    /* ProcessUserShadowStackPolicy: EnableUserShadowStack is bit 0.
     * A Windows that does not know the policy returns failure; leave it off. */
    flags = 0;
    if (!need &&
        SPU_LONGJMP_QUERY_POLICY(GetCurrentProcess(), ProcessUserShadowStackPolicy,
                                 &flags, sizeof flags) && (flags & 1u))
        need = 1;
    s_need = need;
    return need;
#else
    return 0;
#endif
}

/* force_unwind is the SPU_LONGJMP_UNWIND override. Otherwise Frame is cleared
 * only from this call's decision. A reload of the cache could still be the 0
 * a racing thread published before the query returned. */
static inline void spu_jmp_buf_prepare(void* env, int force_unwind)
{
#if defined(_WIN64) && defined(_MSC_VER)
    const int need = force_unwind ? 1 : spu_longjmp_cfg_needs_unwind();
    if (!need)
        ((_JUMP_BUFFER*)env)->Frame = 0;
#else
    (void)env;
    (void)force_unwind;
#endif
}

#endif
