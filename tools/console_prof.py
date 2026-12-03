#!/usr/bin/env python3
"""Name what a console's sampling profiler counted (runtime/platform/console_prof.h).

usage: console_prof.py <the title's program, an ELF with symbols> <prof_01.txt>... [--top N] [--threads N] [--nm nm]

Each window: frame times, then the busiest threads with their hottest functions. A function marked with + was
in the system's libraries when it was sampled, called (nearest) from that function.
"""
import argparse
import bisect
import subprocess
import sys


def symbols(elf, nm):
    out = subprocess.run([nm, "--defined-only", "-n", elf], capture_output=True, text=True, errors="replace").stdout
    names, at = [], []
    for line in out.splitlines():
        f = line.split(None, 2)
        if len(f) == 3 and f[1] in "tTwWiI":
            a = int(f[0], 16)
            if at and at[-1] == a:
                continue
            at.append(a)
            names.append(f[2])
    return at, names


def read(path):
    head, segments, threads = None, [], []
    for line in open(path, encoding="utf-8", errors="replace"):
        f = line.split()
        if not f:
            continue
        if f[0] == "window":
            head = dict(number=int(f[1]), up=float(f[3]), seconds=float(f[5]), frames=int(f[9]), mean=float(f[11]),
                        pframes=int(f[13]), pmean=float(f[15]), left=int(f[17]), heap=int(f[19]))
        elif f[0] == "segment":
            segments.append((int(f[1]), int(f[3]), float(f[5])))
        elif f[0] == "thread":
            threads.append(dict(serial=int(f[1]), name=f[2], start=int(f[4]), cpu=float(f[6]), samples=int(f[8]),
                                dropped=int(f[10]), sent=int(f[12]), at=[]))
        elif f[0] in "so":
            threads[-1]["at"].append((f[0], int(f[1]), int(f[2])))
    return head, segments, threads


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("windows", nargs="+")
    ap.add_argument("--top", type=int, default=25)
    ap.add_argument("--threads", type=int, default=6)
    ap.add_argument("--nm", default="nm")
    a = ap.parse_args()
    at, names = symbols(a.elf, a.nm)
    anchor = [at[i] for i, n in enumerate(names) if n == "ps3_console_prof_frame"]
    if not anchor:
        sys.exit("no ps3_console_prof_frame in the program")

    def name(delta):
        i = bisect.bisect_right(at, anchor[0] + delta + 15) - 1
        return names[i] if i >= 0 else "?"

    for path in a.windows:
        head, segments, threads = read(path)
        print("== %s: up %.0f s, %.0f s long: %d frames %.2f ms; placed %d frames %.2f ms; heap %d of %d MiB left" %
              (path, head["up"], head["seconds"], head["frames"], head["mean"], head["pframes"], head["pmean"],
               head["left"] >> 20, head["heap"] >> 20))
        threads.sort(key=lambda t: -t["cpu"])
        print("   cpu: " + ", ".join("%s/%d %.0f%%" % (t["name"], t["serial"], t["cpu"]) for t in threads[:16]))
        for t in threads[:a.threads]:
            count = {}
            for kind, delta, n in t["at"]:
                key = name(delta) + ("  +" if kind == "o" else "") if delta else "(system, caller not found)"
                count[key] = count.get(key, 0) + n
            total = t["samples"] or 1
            print("-- %s/%d (started at %s): %.0f%% of a processor, %d samples (%d sent, %d dropped)" %
                  (t["name"], t["serial"], name(t["start"]), t["cpu"], t["samples"], t["sent"], t["dropped"]))
            for key, n in sorted(count.items(), key=lambda kv: -kv[1])[:a.top]:
                print("   %5.1f%%  %s" % (100.0 * n / total, key[:110]))


main()
