/*
 * The SPU halt path clears jmp_buf.Frame so Windows longjmp does not unwind.
 * ucrtbase fail-fasts on that buffer when Control Flow Guard is on for the
 * process (0xc0000409). spu_jmp_buf_prepare must leave Frame set in that
 * case, and the resulting longjmp must land.
 *
 *   test_cfg_longjmp          runs the children below
 *   test_cfg_longjmp plain    no forced mitigation; prepare + longjmp lands
 *   test_cfg_longjmp cfg      CFG forced on; prepare keeps Frame; longjmp lands
 *   test_cfg_longjmp cfg-zero CFG forced on; Frame cleared by hand; must not land
 *   test_cfg_longjmp race     CFG forced on; two threads overlap the real query
 *   test_cfg_longjmp race-shadow  shadow-stack query overlapped; Frame stays set
 *
 * The first thread holds the policy query open. A second thread and a late
 * thread must both enter that same call. A cache published as 0 before the
 * query returns makes them skip it, and the late thread then clears Frame.
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Held at 1, the query stalls until g_release. g_shadow_window makes the CFG
 * query report off and the shadow-stack query report on, so the overlap is
 * the second call, where a placeholder 0 used to stay published. */
static volatile LONG g_hold = 0;
static volatile LONG g_release = 0;
static volatile LONG g_entries = 0;
static int g_shadow_window = 0;

static BOOL WINAPI race_query(HANDLE process, PROCESS_MITIGATION_POLICY policy,
                              PVOID buffer, SIZE_T length)
{
    if (g_shadow_window && policy == ProcessControlFlowGuardPolicy) {
        if (length < sizeof(DWORD)) return FALSE;
        *(DWORD*)buffer = 0;
        return TRUE;
    }
    if (g_hold && (!g_shadow_window || policy == ProcessUserShadowStackPolicy)) {
        InterlockedIncrement(&g_entries);
        while (!g_release) SwitchToThread();
    }
    if (g_shadow_window && policy == ProcessUserShadowStackPolicy) {
        if (length < sizeof(DWORD)) return FALSE;
        *(DWORD*)buffer = 1u;
        return TRUE;
    }
    return GetProcessMitigationPolicy(process, policy, buffer, length);
}

#define SPU_LONGJMP_QUERY_POLICY race_query
#include "spu_longjmp_guard.h"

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

struct late_obs {
    int decision;
    int landed;
    unsigned long long before;
    unsigned long long after;
};

static unsigned __stdcall observe_decision(void* param)
{
    int* decision = (int*)param;
    *decision = spu_longjmp_cfg_needs_unwind();
    return 0;
}

/* Runs while the first thread is inside the policy query. prepare must not
 * clear Frame from a 0 the query has not finished publishing. */
static unsigned __stdcall observe_late(void* param)
{
    struct late_obs* a = (struct late_obs*)param;
    jmp_buf env;
    if (setjmp(env) != 0) {
        a->landed = 1;
        return 0;
    }
    a->before = (unsigned long long)((_JUMP_BUFFER*)env)->Frame;
    spu_jmp_buf_prepare(env, 0);
    a->after = (unsigned long long)((_JUMP_BUFFER*)env)->Frame;
    a->decision = spu_longjmp_cfg_needs_unwind();
    if (a->before != 0 && a->after != 0 && a->decision == 1)
        deep_longjmp(env, 8);
    return 0;
}

static int wait_entries(LONG n, DWORD ms)
{
    DWORD start = GetTickCount();
    while (g_entries < n && (GetTickCount() - start) < ms)
        SwitchToThread();
    return g_entries >= n;
}

static void close_thread(uintptr_t handle)
{
    if (!handle) return;
    WaitForSingleObject((HANDLE)handle, 5000);
    CloseHandle((HANDLE)handle);
}

/* shadow_window == 0: real CFG query, process mitigation forced on.
 * shadow_window == 1: CFG query reports off, shadow-stack query reports on
 * and is the call that overlaps. */
static int race_overlap(int shadow_window)
{
    struct late_obs late;
    int d1 = -1;
    int d2 = -1;
    uintptr_t h1 = 0;
    uintptr_t h2 = 0;
    uintptr_t h3 = 0;
    int rc = 0;
    long entries;

    if (!shadow_window) {
        DWORD flags = 0;
        if (!GetProcessMitigationPolicy(GetCurrentProcess(), ProcessControlFlowGuardPolicy,
                                        &flags, sizeof flags) || !(flags & 1u)) {
            fprintf(stderr, "CFG is not on; the overlap would not keep Frame\n");
            return 3;
        }
    }

    memset(&late, 0, sizeof late);
    late.decision = -1;
    g_shadow_window = shadow_window;
    g_entries = 0;
    g_release = 0;
    g_hold = 1;

    h1 = _beginthreadex(NULL, 0, observe_decision, &d1, 0, NULL);
    if (!h1) {
        fprintf(stderr, "could not start the first race thread (%lu)\n", GetLastError());
        return 1;
    }
    if (!wait_entries(1, 3000)) {
        fprintf(stderr, "first thread never entered the mitigation query\n");
        g_release = 1;
        close_thread(h1);
        return 9;
    }
    h2 = _beginthreadex(NULL, 0, observe_decision, &d2, 0, NULL);
    h3 = _beginthreadex(NULL, 0, observe_late, &late, 0, NULL);
    if (!h2 || !h3) {
        fprintf(stderr, "could not start the overlapping race threads (%lu)\n", GetLastError());
        g_release = 1;
        close_thread(h1);
        close_thread(h2);
        close_thread(h3);
        return 1;
    }
    if (!wait_entries(3, 3000)) {
        fprintf(stderr, "threads did not overlap inside the mitigation query (entries=%ld)\n",
                (long)g_entries);
        rc = 9;
    }
    g_release = 1;
    if (WaitForSingleObject((HANDLE)h1, 5000) != WAIT_OBJECT_0 ||
        WaitForSingleObject((HANDLE)h2, 5000) != WAIT_OBJECT_0 ||
        WaitForSingleObject((HANDLE)h3, 5000) != WAIT_OBJECT_0) {
        fprintf(stderr, "race thread did not finish\n");
        if (!rc) rc = 12;
    }
    entries = g_entries;
    printf("race shadow=%d entries=%ld d1=%d d2=%d late=%d landed=%d frame_before=0x%llx frame_after=0x%llx\n",
           shadow_window, entries, d1, d2, late.decision, late.landed, late.before, late.after);
    if (!rc && (d1 != 1 || d2 != 1 || late.decision != 1)) {
        fprintf(stderr, "a thread took a decision other than unwind while the query was in progress\n");
        rc = 10;
    }
    if (!rc && late.before == 0) {
        fprintf(stderr, "setjmp left Frame 0; the unwind path has no target\n");
        rc = 4;
    }
    if (!rc && late.after == 0) {
        fprintf(stderr, "late thread cleared Frame from a published 0\n");
        rc = 11;
    }
    if (!rc && !late.landed) {
        fprintf(stderr, "longjmp did not land with Frame kept\n");
        rc = 6;
    }
    CloseHandle((HANDLE)h1);
    CloseHandle((HANDLE)h2);
    CloseHandle((HANDLE)h3);
    return rc;
}

int main(int argc, char** argv)
{
    wchar_t exe[1024];
    DWORD plain = 1, cfg = 1, zero = 1, race = 1, shadow = 1;

    if (argc >= 2 && strcmp(argv[1], "plain") == 0) return jump_prepared();
    if (argc >= 2 && strcmp(argv[1], "cfg") == 0) return jump_prepared();
    if (argc >= 2 && strcmp(argv[1], "cfg-zero") == 0) return jump_frame_cleared();
    if (argc >= 2 && strcmp(argv[1], "race") == 0) return race_overlap(0);
    if (argc >= 2 && strcmp(argv[1], "race-shadow") == 0) return race_overlap(1);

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
    if (!run_child(exe, L"race", 1, &race)) {
        fprintf(stderr, "could not start the CFG race child (%lu)\n", GetLastError());
        return 1;
    }
    if (!run_child(exe, L"race-shadow", 0, &shadow)) {
        fprintf(stderr, "could not start the shadow-stack race child (%lu)\n", GetLastError());
        return 1;
    }
    printf("plain=0x%lx cfg=0x%lx cfg-zero=0x%lx race=0x%lx race-shadow=0x%lx\n",
           plain, cfg, zero, race, shadow);
    if (plain != 0 || cfg != 0 || zero != 0xC0000409u || race != 0 || shadow != 0) {
        fprintf(stderr, "expected plain=0 cfg=0 cfg-zero=0xc0000409 race=0 race-shadow=0\n");
        return 1;
    }
    printf("PASS\n");
    return 0;
}
