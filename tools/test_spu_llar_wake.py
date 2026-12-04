#!/usr/bin/env python3
"""A polling GETLLAR is woken by whoever writes the line (runtime/spu/tests/test_spu_llar_wake.c)."""
import os
import shlex
import subprocess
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
for k in ("SPU_GETLLAR_WAKE", "SPU_GETLLAR_BACKOFF"):      # the two that may be asked for
    if k in os.environ:
        env[k] = os.environ[k]

with tempfile.TemporaryDirectory(prefix="spu-llar-wake-") as tmp:
    binary = Path(tmp) / "fixture"
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu17", "-O2", "-UNDEBUG", "-w", "-D_GNU_SOURCE",
                    *shlex.split(os.environ.get("CFLAGS", "")), "-pthread",
                    "-I" + str(root / "include"), "-I" + str(spu), "-I" + str(root / "runtime/platform"),
                    str(spu / "tests/test_spu_llar_wake.c"), *[str(spu / name) for name in common],
                    str(root / "runtime/platform/win32_compat.c"),
                    str(root / "runtime/platform/env_cache.c"),
                    str(root / "runtime/spu/tests/fork_runtime_standins.c"), "-lm",
                    "-o", str(binary)], check=True)
    p = subprocess.run([str(binary)], env=env, cwd=tmp, capture_output=True, text=True, timeout=200)
    print(p.stdout, end="")
    if p.returncode:
        print(p.stderr[-1500:])
        raise SystemExit(p.returncode)
