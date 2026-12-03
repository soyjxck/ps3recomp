#!/usr/bin/env python3
"""SPURS tasks start in order, within their taskset's limit, once each (runtime/spu/tests/test_spu_task_queue.c)."""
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
common = ["spu_channels.c", "spu_drain.c", "spu_lockstep.c", "spu_coherency.c", "spu_workload.c",
          "spurs_policy.c", "spurs_job.c", "spu_tsp_weak.c", "spu_vm_pagemap.c",
          "spurs_policy_blob_weak.c", "spu_interp.c"]
env = {k: v for k, v in os.environ.items()
       if not k.startswith(("SPU_", "SPURS_", "YDKJ_", "LBP_", "GH3_", "PS3"))}
with tempfile.TemporaryDirectory(prefix="spu-task-queue-") as tmp:
    binary = Path(tmp) / "fixture"
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu17", "-O2", "-UNDEBUG", "-w", "-D_GNU_SOURCE",
                    *shlex.split(os.environ.get("CFLAGS", "")), "-pthread",
                    "-I" + str(root / "include"), "-I" + str(spu), "-I" + str(root / "runtime/platform"),
                    str(spu / "tests/test_spu_task_queue.c"), *[str(spu / n) for n in common],
                    str(root / "runtime/platform/win32_compat.c"), str(root / "runtime/platform/env_cache.c"),
                    str(root / "runtime/spu/tests/fork_runtime_standins.c"), "-lm", "-o", str(binary)], check=True)
    rounds = sys.argv[1] if len(sys.argv) > 1 else "1500"
    for what, extra in (("no look-out", {"SPU_TASK_SPIN_US": "0"}), ("look-out", {"SPU_TASK_SPIN_US": "40"}),
                        ("a thread per task", {"SPU_TASK_POOL": "0"})):
        p = subprocess.run([str(binary), rounds if what != "a thread per task" else "200"], env={**env, **extra},
                           cwd=tmp, capture_output=True, text=True, timeout=250)
        print("%-18s %s" % (what, p.stdout.strip().splitlines()[-1] if p.stdout.strip() else "no output"), flush=True)
        if p.returncode:
            print(p.stderr[-2000:])
            raise SystemExit(p.returncode)
