/*
 * The SPU halt path clears jmp_buf.Frame so Windows longjmp does not unwind.
 * ucrtbase fail-fasts on that buffer when Control Flow Guard is on for the
 * process (0xc0000409). spu_jmp_buf_prepare must leave Frame set in that
 * case, and the resulting longjmp must land.
 *
 *   test_cfg_longjmp          runs the three children below
 *   test_cfg_longjmp plain    no forced mitigation; prepare + longjmp lands
 *   test_cfg_longjmp cfg      CFG forced on; prepare keeps Frame; longjmp lands
 *   test_cfg_longjmp cfg-zero CFG forced on; Frame cleared by hand; must not land
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "spu_longjmp_guard.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PROCESS_CREATION_MITIGATION_POLICY_CONTROL_FLOW_GUARD_ALWAYS_ON
#define PROCESS_CREATION_MITIGATION_POLICY_CONTROL_FLOW_GUARD_ALWAYS_ON (0x00000001ULL << 40)
#endif

/* Frames between setjmp and longjmp, as a halt has. The call is not in tail
 * position: a tail call would leave nothing for RtlUnwindEx to walk. */
static __declspec(noinline) void deep_longjmp(jmp_buf env, int n)
{
    volatile char pad[32];
    pad[0] = (char)n;
    if (n <= 0) longjmp(env, 1);
    deep_longjmp(env, n - 1);
    pad[0] = (char)(pad[0] + 1);
}

/* What spu_jmp_no_unwind does when SPU_LONGJMP_UNWIND is unset. */
static int jump_prepared(void)
{
    jmp_buf env;
    const int need = spu_longjmp_cfg_needs_unwind();
    if (setjmp(env) == 0) {
        const unsigned long long before = (unsigned long long)((_JUMP_BUFFER*)env)->Frame;
        spu_jmp_buf_prepare(env, 0);
        const unsigned long long after = (unsigned long long)((_JUMP_BUFFER*)env)->Frame;
        printf("need_unwind=%d frame_before=0x%llx frame_after=0x%llx\n",
               need, before, after);
        if (before == 0) {
            fprintf(stderr, "setjmp left Frame 0; the unwind path has no target\n");
            return 4;
        }
        if (need) {
            if (after == 0) {
                fprintf(stderr, "Frame was cleared while CFG or a shadow stack is on\n");
                return 5;
            }
        } else if (after != 0) {
            fprintf(stderr, "Frame was kept with neither mitigation on\n");
            return 5;
        }
        deep_longjmp(env, 8);
        fprintf(stderr, "longjmp returned\n");
        return 6;
    }
    printf("landed\n");
    return 0;
}

/* The jump the game used to take, under CFG. It must not come back.
 * The dynamic UCRT (/MD) is required: its longjmp is the one that fail-fasts.
 * The static UCRT leaves the check pointer as a stub and does not. */
static int jump_frame_cleared(void)
{
    jmp_buf env;
    if (!spu_longjmp_cfg_needs_unwind()) {
        fprintf(stderr, "CFG is not on; the fail-fast would not run\n");
        return 3;
    }
    if (setjmp(env) == 0) {
        ((_JUMP_BUFFER*)env)->Frame = 0;
        deep_longjmp(env, 8);
        fprintf(stderr, "cleared-Frame longjmp returned\n");
        return 6;
    }
    fprintf(stderr, "cleared-Frame longjmp landed; ucrtbase did not reject it\n");
    return 7;
}

static int run_child(const wchar_t* exe, const wchar_t* mode, int force_cfg, DWORD* exit_code)
{
    DWORD64 policy[2];
    SIZE_T bytes = 0;
    void* attrs = NULL;
    STARTUPINFOEXW si;
    PROCESS_INFORMATION pi;
    wchar_t cmd[2048];
    DWORD flags = 0;

    policy[0] = PROCESS_CREATION_MITIGATION_POLICY_CONTROL_FLOW_GUARD_ALWAYS_ON;
    policy[1] = 0;
    ZeroMemory(&si, sizeof si);
    ZeroMemory(&pi, sizeof pi);
    _snwprintf_s(cmd, 2048, _TRUNCATE, L"\"%s\" %s", exe, mode);

    if (force_cfg) {
        if (!InitializeProcThreadAttributeList(NULL, 1, 0, &bytes) && GetLastError() != ERROR_INSUFFICIENT_BUFFER)
            return 0;
        attrs = malloc(bytes);
        if (!attrs || !InitializeProcThreadAttributeList(attrs, 1, 0, &bytes)) {
            free(attrs);
            return 0;
        }
        if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY,
                                       policy, sizeof policy, NULL, NULL)) {
            DeleteProcThreadAttributeList(attrs);
            free(attrs);
            return 0;
        }
        si.lpAttributeList = attrs;
        flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED;
    }
    si.StartupInfo.cb = force_cfg ? (DWORD)sizeof si : (DWORD)sizeof(STARTUPINFOW);

    if (!CreateProcessW(exe, cmd, NULL, NULL, TRUE, flags, NULL, NULL,
                        (LPSTARTUPINFOW)&si, &pi)) {
        if (attrs) DeleteProcThreadAttributeList(attrs);
        free(attrs);
        return 0;
    }
    if (force_cfg) {
        DWORD cfg = 0;
        const int on = GetProcessMitigationPolicy(pi.hProcess, ProcessControlFlowGuardPolicy,
                                                   &cfg, sizeof cfg) && (cfg & 1u);
        if (!on) {
            TerminateProcess(pi.hProcess, 2);
            WaitForSingleObject(pi.hProcess, 5000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            DeleteProcThreadAttributeList(attrs);
            free(attrs);
            fprintf(stderr, "CFG was not applied to the child\n");
            *exit_code = 2;
            return 1;
        }
        ResumeThread(pi.hThread);
    }
    if (WaitForSingleObject(pi.hProcess, 15000) != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (attrs) DeleteProcThreadAttributeList(attrs);
        free(attrs);
        return 0;
    }
    if (!GetExitCodeProcess(pi.hProcess, exit_code)) *exit_code = 1;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (attrs) DeleteProcThreadAttributeList(attrs);
    free(attrs);
    return 1;
}

int main(int argc, char** argv)
{
    wchar_t exe[1024];
    DWORD plain = 1, cfg = 1, zero = 1;

    if (argc >= 2 && strcmp(argv[1], "plain") == 0) return jump_prepared();
    if (argc >= 2 && strcmp(argv[1], "cfg") == 0) return jump_prepared();
    if (argc >= 2 && strcmp(argv[1], "cfg-zero") == 0) return jump_frame_cleared();

    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    if (!GetModuleFileNameW(NULL, exe, 1024)) {
        fprintf(stderr, "GetModuleFileNameW failed\n");
        return 1;
    }
    printf("parent cfg_needs_unwind=%d\n", spu_longjmp_cfg_needs_unwind());
    if (!run_child(exe, L"plain", 0, &plain)) {
        fprintf(stderr, "could not start the plain child (%lu)\n", GetLastError());
        return 1;
    }
    if (!run_child(exe, L"cfg", 1, &cfg)) {
        fprintf(stderr, "could not start the CFG child (%lu)\n", GetLastError());
        return 1;
    }
    if (!run_child(exe, L"cfg-zero", 1, &zero)) {
        fprintf(stderr, "could not start the cleared-Frame child (%lu)\n", GetLastError());
        return 1;
    }
    printf("plain=0x%lx cfg=0x%lx cfg-zero=0x%lx\n", plain, cfg, zero);
    if (plain != 0 || cfg != 0 || zero != 0xC0000409u) {
        fprintf(stderr, "expected plain=0 cfg=0 cfg-zero=0xc0000409\n");
        return 1;
    }
    printf("PASS\n");
    return 0;
}
