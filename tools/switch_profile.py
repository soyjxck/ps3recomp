#!/usr/bin/env python3
"""Name what the Switch's sampling profiler counted (PS3_SWITCH_PROFILE, runtime/platform/switch/switch_thread.c).

usage: switch_profile.py <profile file> <symbols> [--top N] [--threads N] [--nm nm]

<symbols>: the build's ELF (aarch64-none-elf-nm is run on it, or --nm), or a text file (.txt) of
what `nm -n -C --defined-only` printed for it. The build must be the one that made the samples.

Per thread, busiest first: its share of the samples, then its hottest functions, with their
callers (from the link register) where a function is at least 1% of the thread. The profiler
samples every 4 ms and skips a thread that did not run since its last look, so a thread's samples
are roughly its running time.
"""
import argparse
import bisect
import collections
import os
import struct
import subprocess
import sys

OUTSIDE = 0xFFFFFFFF


def symbols(path, nm):
    if path.endswith(".txt"):
        text = open(path, encoding="utf-8", errors="replace").read()
    else:
        text = subprocess.run([nm, "--defined-only", "-n", "-C", path], capture_output=True, text=True,
                              errors="replace").stdout
    at, names = [], []
    for line in text.splitlines():
        f = line.split(None, 2)
        if len(f) == 3 and f[1] in "tTwWiI":
            a = int(f[0], 16)
            if at and at[-1] == a:
                continue
            at.append(a)
            names.append(f[2])
    return at, names


def name_of(at, names, off):
    if off == OUTSIDE:
        return "(outside the program)"
    i = bisect.bisect_right(at, off) - 1
    return names[i] if i >= 0 else "?"


def read(path):
    data = open(path, "rb").read()
    if data[:8] != b"DOD3PRF1":
        sys.exit(f"{path}: not a profile (no DOD3PRF1)")
    period_us, base = struct.unpack_from("<IQ", data, 8)
    head = 20
    n = (len(data) - head) // 12
    recs = struct.iter_unpack("<HHII", data[head:head + n * 12])
    names_path = path + ".names"
    tnames = open(names_path, encoding="utf-8", errors="replace").read().splitlines() if os.path.exists(names_path) else []
    return period_us, base, list(recs), tnames


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("profile")
    ap.add_argument("symbols")
    ap.add_argument("--nm", default="aarch64-none-elf-nm")
    ap.add_argument("--top", type=int, default=25)
    ap.add_argument("--threads", type=int, default=12)
    args = ap.parse_args()

    period_us, base, recs, tnames = read(args.profile)
    at, names = symbols(args.symbols, args.nm)
    total = len(recs)
    print(f"{total} samples, one every {period_us / 1000:.0f} ms per running thread; module at 0x{base:x}")
    by_thread = collections.defaultdict(list)
    for t, _flags, pc, lr in recs:
        by_thread[t].append((pc, lr))

    # every thread together, by function
    every = collections.Counter(name_of(at, names, pc) for _t, _f, pc, _lr in recs)
    print(f"\n== all threads: the {args.top} hottest functions")
    for fn, n in every.most_common(args.top):
        print(f"  {100 * n / total:5.1f}%  {n:7d}  {fn}")

    order = sorted(by_thread, key=lambda t: -len(by_thread[t]))
    for t in order[:args.threads]:
        samples = by_thread[t]
        tname = tnames[t] if t < len(tnames) else f"thread {t}"
        if tname.startswith("fn+0x"):
            tname += f" ({name_of(at, names, int(tname[5:], 16))})"
        secs = len(samples) * period_us / 1e6
        print(f"\n== {tname}: {len(samples)} samples ({100 * len(samples) / total:.1f}% of all, ~{secs:.1f} s of running)")
        fns = collections.Counter()
        callers = collections.defaultdict(collections.Counter)
        for pc, lr in samples:
            fn = name_of(at, names, pc)
            fns[fn] += 1
            callers[fn][name_of(at, names, lr)] += 1
        for fn, n in fns.most_common(args.top):
            line = f"  {100 * n / len(samples):5.1f}%  {n:7d}  {fn}"
            c = [(k, v) for k, v in callers[fn].most_common(3) if k != fn]
            if c and n >= len(samples) * 0.01:
                line += "   <- " + ", ".join(f"{k} {100 * v / n:.0f}%" for k, v in c)
            print(line)


if __name__ == "__main__":
    main()
