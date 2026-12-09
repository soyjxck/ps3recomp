#!/usr/bin/env python3
"""Stress test for the sys_lwmutex lock in runtime/ppu/ppu_sysprx.cpp.

The lock (lwm_kernel .. lwm_release) is static in that file, so this copies
it out as it stands, wraps it in a test program, builds it and runs it:

  1. exclusion: N threads take and release the lock 300,000 times each, odd
     threads with a 50 us timeout, an occasional long hold; the count must
     come out exact and the lock free with nobody queued;
  2. fairness: one thread holds the lock almost all the time and drops it
     briefly (LBP2's loading-frame loop); another locks with a 2 s timeout
     (LBP2's 'bringup' thread) 50 times and must get it every time;
  3. wake latency: a holder lets go for 1 ms at a time; three waiters must
     each get in, and a missed wake-up shows as fewer takes, later.

Each runs with the default lock and again with LWM_KERNEL=1 (the queue
alone). Exit status 0 when every run passes.

  python3 tools/lwm_stress.py [--cxx g++|clang++|cl] [--threads 4]

POSIX builds use runtime/platform/win32_compat.c for the Win32 calls; on
Windows the real ones.
"""
import argparse, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, 'runtime', 'ppu', 'ppu_sysprx.cpp')
PLAT = os.path.join(ROOT, 'runtime', 'platform')

HEAD = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <intrin.h>
#pragma comment(lib, "synchronization.lib")
#else
#include "win32_compat.h"
#endif
struct LwmWaiter { struct LwmWaiter* next; HANDLE ev; volatile long granted; };
struct LwmSlot { volatile long addr; volatile long state; volatile long qlock;
                 struct LwmWaiter* qhead; struct LwmWaiter* qtail; };
static long long lwm_now_us(void)
{
    static LARGE_INTEGER freq = { 0 }; if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (long long)((c.QuadPart / freq.QuadPart) * 1000000ll + (c.QuadPart % freq.QuadPart) * 1000000ll / freq.QuadPart);
}
'''

MAIN = r'''
static LwmSlot S;
static volatile long inside = 0;
static long long counter = 0;
int main(int argc, char** argv)
{
    int bad = 0;
    const int N = argc > 1 ? atoi(argv[1]) : 4, iters = 300000;
    {
        std::vector<std::thread> th; std::atomic<long> timeouts{ 0 };
        for (int t = 0; t < N; t++) th.emplace_back([&, t] {
            for (int i = 0; i < iters; i++) {
                if (!lwm_acquire(&S, (t & 1) ? 50 : 0)) { timeouts++; continue; }
                if (InterlockedExchangeAdd(&inside, 1) != 0) { fprintf(stderr, "exclusion broken\n"); abort(); }
                counter++;
                if ((i & 255) == 0) { volatile int x = 0; for (int k = 0; k < 20000; k++) x += k; }
                InterlockedExchangeAdd(&inside, -1);
                lwm_release(&S);
            }
        });
        for (auto& x : th) x.join();
        const long long want = (long long)N * iters - timeouts.load();
        const bool ok = counter == want && S.state == 0 && !S.qhead;
        printf("  exclusion: %lld of %lld (%ld timed out), state %ld, queue %s  %s\n", counter, want,
               timeouts.load(), S.state, S.qhead ? "not empty" : "empty", ok ? "ok" : "FAIL");
        bad += !ok;
    }
    {
        std::atomic<bool> stop{ false };
        std::thread hog([&] { while (!stop) { lwm_acquire(&S, 0); volatile int x = 0;
                                              for (int k = 0; k < 200000; k++) x += k; lwm_release(&S); } });
        long long worst = 0; int got = 0;
        for (int r = 0; r < 50; r++) {
            const long long t0 = lwm_now_us();
            if (lwm_acquire(&S, 2000000)) { got++; lwm_release(&S); }
            if (lwm_now_us() - t0 > worst) worst = lwm_now_us() - t0;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        stop = true; hog.join();
        printf("  fairness: got the lock %d of 50 times, worst wait %lld us  %s\n", got, worst, got == 50 ? "ok" : "FAIL");
        bad += got != 50;
    }
    {
        std::atomic<long long> rel_at{ 0 }, lat{ 0 }; std::atomic<int> takes{ 0 }; std::atomic<bool> stop{ false };
        std::vector<std::thread> ws;
        for (int k = 0; k < 3; k++) ws.emplace_back([&] { while (!stop) {
            lwm_acquire(&S, 0);
            const long long d = lwm_now_us() - rel_at.load();
            if (d < 3000) { lat += d; takes++; }
            volatile int x = 0; for (int j = 0; j < 2000; j++) x += j;
            lwm_release(&S);
            std::this_thread::sleep_for(std::chrono::microseconds(100)); } });
        for (int r = 0; r < 300; r++) {
            lwm_acquire(&S, 0); std::this_thread::sleep_for(std::chrono::microseconds(300));
            rel_at = lwm_now_us(); lwm_release(&S); std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        stop = true; for (auto& x : ws) x.join();
        /* 300 rounds of ~1.4 ms with three waiters cycling: a lost wake-up
         * costs its waiter the rest of the round */
        const bool ok = takes.load() > 3000;
        printf("  wake-ups: %d takes, %.0f us after a release on average  %s\n", takes.load(),
               takes ? (double)lat / takes : 0.0, ok ? "ok" : "FAIL");
        bad += !ok;
    }
    return bad;
}
'''


def extract():
    s = open(SRC, encoding='utf-8').read()
    a = s.index('#if defined(__linux__) || defined(__APPLE__)\n#define LWM_WORD')
    b = s.index('static void lwm_release(struct LwmSlot* sl)\n{')
    b = s.index('\n}\n', b) + 3
    return s[a:b]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cxx', default=os.environ.get('CXX', 'cl' if os.name == 'nt' else 'g++'))
    ap.add_argument('--threads', default='4')
    a = ap.parse_args()
    d = tempfile.mkdtemp(prefix='lwm_stress')
    cpp = os.path.join(d, 'lwm_stress.cpp')
    open(cpp, 'w').write(HEAD + extract() + MAIN)
    exe = os.path.join(d, 'lwm_stress' + ('.exe' if os.name == 'nt' else ''))
    if os.name == 'nt' and a.cxx == 'cl':
        cmd = ['cl', '/nologo', '/O2', '/EHsc', '/std:c++17', cpp, '/Fe' + exe, '/Fo' + d + '\\']
    else:
        compat = os.path.join(d, 'win32_compat.o')
        cc = 'clang' if 'clang' in a.cxx else 'gcc'
        subprocess.check_call([cc, '-O2', '-c', '-I', PLAT, os.path.join(PLAT, 'win32_compat.c'), '-o', compat])
        cmd = [a.cxx, '-O2', '-std=c++17', '-I', PLAT, cpp, compat, '-o', exe, '-lpthread']
    subprocess.check_call(cmd)
    fails = 0
    for kernel in (False, True):
        env = dict(os.environ)
        env.pop('LWM_KERNEL', None)
        if kernel: env['LWM_KERNEL'] = '1'
        print('LWM_KERNEL=1 (the queue alone):' if kernel else 'default:', flush=True)
        r = subprocess.run([exe, a.threads], env=env, timeout=600)
        fails += r.returncode != 0
    print('PASS' if not fails else 'FAIL')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
