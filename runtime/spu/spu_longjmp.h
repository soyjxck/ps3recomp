/*
 * The fast Windows longjmp used by an SPU halt and an iret.
 *
 * On 64-bit Windows, longjmp unwinds every host frame between it and its
 * setjmp (RtlUnwindEx: a function-table lookup and a virtual unwind per
 * frame), several microseconds per jump. With the buffer's Frame zeroed it
 * restores the registers directly. These jumps only cross C frames of this
 * runtime and of lifted code, which have no destructors or __finally blocks
 * to run. SPU_LONGJMP_UNWIND=1 keeps the unwinding jump.
 *
 * Frame 0 is also what ucrtbase's longjmp refuses when Control Flow Guard is
 * on for the process. The check fail-fasts (0xc0000409,
 * FAST_FAIL_INVALID_SET_OF_CONTEXT) and Windows ends the process before a
 * crash report can be written. A CFG-linked image gets that from the system
 * default, and Exploit protection can force it on besides. The frame is left
 * as setjmp recorded it then, so longjmp takes the unwind it already accepts.
 */
#ifndef PS3RECOMP_SPU_LONGJMP_H
#define PS3RECOMP_SPU_LONGJMP_H

#include <setjmp.h>
#include <stdlib.h>

#if defined(_WIN64) && defined(_MSC_VER)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

static inline void spu_longjmp_prepare(void* env)
{
#if defined(_WIN64) && defined(_MSC_VER)
    /* Several SPU workers call this together. The decision stays in a local
     * until it is final: a 0 stored before the CFG query returns is visible
     * to another thread, which then skips the query and clears Frame. */
    static int s_unwind = -1;
    int unwind = s_unwind;
    if (unwind < 0) {
        PROCESS_MITIGATION_CONTROL_FLOW_GUARD_POLICY pol = {0};
        unwind = getenv("SPU_LONGJMP_UNWIND") ? 1 : 0;
        if (!unwind &&
            GetProcessMitigationPolicy(GetCurrentProcess(), ProcessControlFlowGuardPolicy,
                                       &pol, sizeof pol) &&
            pol.EnableControlFlowGuard)
            unwind = 1;
        s_unwind = unwind;
    }
    if (!unwind) ((_JUMP_BUFFER*)env)->Frame = 0;
#else
    (void)env;
#endif
}

#endif
