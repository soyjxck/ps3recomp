#!/usr/bin/env python3
"""What lifted SPU code does in line (SPU_CALLS_IN_LINE) is what the runtime's functions do."""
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
common = ["spu_channels.c", "spu_drain.c", "spu_lockstep.c", "spu_coherency.c", "spu_workload.c",
          "spurs_policy.c", "spurs_job.c", "spu_tsp_weak.c", "spu_vm_pagemap.c",
          "spurs_policy_blob_weak.c", "spu_interp.c"]
env = {k: v for k, v in os.environ.items()
       if not k.startswith(("SPU_", "SPURS_", "YDKJ_", "LBP_", "GH3_", "PS3"))}
out = {}
with tempfile.TemporaryDirectory(prefix="spu-calls-in-line-") as tmp:
    for tramp in (["-DPS3RECOMP_SPU_TLS_TRAMPOLINE=1"], ["-DPS3RECOMP_CTX_TRAMPOLINE=1"]):
        for name, flags in (("calls", []), ("in line", ["-DSPU_CALLS_IN_LINE=1"])):
            binary = Path(tmp) / "fixture"
            base = [os.environ.get("CC", "cc"), "-std=gnu17", "-O2", "-UNDEBUG", "-w",
                    *shlex.split(os.environ.get("CFLAGS", "")), "-pthread", *tramp,
                    "-I" + str(root / "include"), "-I" + str(spu), "-I" + str(root / "runtime/platform")]
            obj = Path(tmp) / "fixture.o"
            subprocess.run([*base, *flags, "-c", str(spu / "tests/test_spu_calls_in_line.c"), "-o", str(obj)], check=True)
            if flags:   # nothing of the latches and the tag status is left to the runtime
                assert b"spu_wrch_in_line" not in obj.read_bytes()
            subprocess.run([*base, str(obj), *[str(spu / n) for n in common],
                            str(root / "runtime/platform/win32_compat.c"),
                            str(root / "runtime/platform/env_cache.c"),
                            str(root / "runtime/spu/tests/fork_runtime_standins.c"), "-lm", "-o", str(binary)], check=True)
            p = subprocess.run([str(binary)], env=env, cwd=tmp, capture_output=True, text=True, timeout=120)
            assert p.returncode == 0, p.stderr[-1500:]
            out[name] = p.stdout.splitlines()
        assert len(out["calls"]) == 400
        for a, b in zip(out["calls"], out["in line"]):
            assert a == b, "round, state, transfers:\n  calls   %s\n  in line %s" % (a, b)
        sums = [sum(int(l.split()[k]) for l in out["calls"]) for k in (2, 3, 4)]
        assert all(sums), sums     # every kind of transfer has been taken
        print("PASS: 400 rounds the same (%s; %d tail calls, %d trampolines, %d returns by branch)"
              % ("the context's trampoline" if "CTX" in tramp[0] else "the thread's trampoline", *sums))
