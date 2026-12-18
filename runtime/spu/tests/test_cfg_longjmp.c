/*
 * The SPU halt jump under Control Flow Guard.
 *
 * Build (from a Visual Studio x64 prompt, clang-cl on PATH):
 *   clang-cl /nologo /O2 /I <repo>/ps3recomp/runtime/spu test_cfg_longjmp.c
 *   clang-cl /nologo /O2 /guard:cf /I <repo>/ps3recomp/runtime/spu test_cfg_longjmp.c /link /guard:cf
 * The first must take the fast jump (frame cleared). The second is what Windows
 * does to a CFG-linked dod3.exe with Control Flow Guard left on: the frame
 * stays, longjmp unwinds, and the process returns 0. `break` on that build
 * clears the frame anyway and exits 0xc0000409, which is the launch crash.
 */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "spu_longjmp.h"

static jmp_buf g_jb;

static void dive(int n)
{
    if (n > 0) dive(n - 1);
    else longjmp(g_jb, 1);
}

static int cfg_on(void)
{
    PROCESS_MITIGATION_CONTROL_FLOW_GUARD_POLICY pol = {0};
    if (!GetProcessMitigationPolicy(GetCurrentProcess(), ProcessControlFlowGuardPolicy,
                                    &pol, sizeof pol))
        return 0;
    return pol.EnableControlFlowGuard ? 1 : 0;
}

int main(int argc, char** argv)
{
    const int cfg = cfg_on();
    const int forced = getenv("SPU_LONGJMP_UNWIND") ? 1 : 0;
    const int keep = cfg || forced;
    const int smash = argc >= 2 && strcmp(argv[1], "break") == 0;
    if (setjmp(g_jb) == 0) {
        unsigned long long before = (unsigned long long)((_JUMP_BUFFER*)g_jb)->Frame;
        if (smash) ((_JUMP_BUFFER*)g_jb)->Frame = 0;
        else spu_longjmp_prepare(g_jb);
        unsigned long long after = (unsigned long long)((_JUMP_BUFFER*)g_jb)->Frame;
        printf("cfg=%d forced=%d frame %llx -> %llx\n", cfg, forced, before, after);
        fflush(stdout);
        if (!smash) {
            if (keep) {
                if (after == 0 || after != before) return 2;
            } else if (after != 0) {
                return 3;
            }
        }
        dive(12);
        return 4;
    }
    printf("longjmp ok\n");
    return 0;
}
