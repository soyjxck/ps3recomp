#!/usr/bin/env python3
"""The short path of plain SPU transfers does what the full path does.

Builds the SPU runtime with runtime/spu/tests/test_spu_dma_fast.c, runs the same
random commands on either path and compares what they leave behind, then races
PUTs against another SPU's atomics. `bench` as an argument prints times instead."""
import os
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

if os.name == "nt":
    print("SKIP: the fixture needs a POSIX C compiler")
    raise SystemExit(0)
root = Path(__file__).resolve().parents[1]
spu = root / "runtime/spu"
common = ["spu_drain.c", "spu_lockstep.c", "spu_coherency.c", "spu_workload.c",
          "spurs_policy.c", "spurs_job.c", "spu_tsp_weak.c", "spu_vm_pagemap.c",
          "spurs_policy_blob_weak.c", "spu_interp.c"]
env = {k: v for k, v in os.environ.items()
       if not k.startswith(("SPU_", "SPURS_", "YDKJ_", "LBP_", "GH3_", "PS3"))}
commands = 60000

with tempfile.TemporaryDirectory(prefix="spu-dma-fast-") as tmp:
    binary = Path(tmp) / "fixture"
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu17", "-O2", "-UNDEBUG", "-w",
                    *shlex.split(os.environ.get("CFLAGS", "")), "-pthread",
                    "-I" + str(root / "include"), "-I" + str(spu), "-I" + str(root / "runtime/platform"),
                    str(spu / "tests/test_spu_dma_fast.c"), *[str(spu / name) for name in common],
                    str(root / "runtime/platform/win32_compat.c"),
                    str(root / "runtime/platform/env_cache.c"),
                    str(root / "runtime/spu/tests/fork_runtime_standins.c"), "-lm",
                    "-o", str(binary)], check=True)

    def run(*args, timeout=240):
        p = subprocess.run([str(binary), *args], env=env, cwd=tmp, capture_output=True, text=True, timeout=timeout)
        if p.returncode:
            print(p.stdout[-1500:], p.stderr[-1500:])
            raise SystemExit(p.returncode)
        return p.stdout

    if len(sys.argv) > 1 and sys.argv[1] == "bench":
        print(run("bench"), end="")
        raise SystemExit(0)
    full, short = (run("trace", path, str(commands)).splitlines() for path in "01")
    if full and full[0].startswith("SKIP"):
        print(full[0])
        raise SystemExit(0)
    assert len(full) == len(short) == commands
    for a, b in zip(full, short):
        if a != b:
            print("FAIL: command, kind, lsa, ea, size, cmd, state:\n  full  %s\n  short %s" % (a, b))
            raise SystemExit(1)
    print("PASS: %d commands leave the same behind on both paths" % commands)
    print(run("race"), end="")
