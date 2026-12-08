#!/usr/bin/env bash
# ps3recomp - runtime/ppu/ppu_fma_fast.h against the fma() a PlayStation 4
# title links (musl's, out of the OpenOrbis toolchain's libc.a), bit for bit,
# on this machine (Linux x86-64): runtime/ppu/tests/test_ppu_fma_fast.c.
#
#   tools/ps4/test_fma_fast.sh [random triples per mode, default 2000000]
#
# Built as the console's code is, without FMA (x86-64-v2: the console's own
# btver2 has AMD's SSE4a, which an Intel processor does not run), without
# contraction, and with -frounding-math, since the test changes the rounding
# mode.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(cd -- "$here/../.." && pwd)
source "$here/env.sh"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
ar=llvm-ar-${CLANG_VER}
command -v "$ar" > /dev/null || ar=llvm-ar
( cd "$work" && "$ar" x "$OPENORBIS/lib/libc.a" fma.lo )
"clang-${CLANG_VER}" -std=gnu17 -O2 -march=x86-64-v2 -ffp-contract=off -frounding-math -Wall \
    -I"$root/runtime/ppu" "$root/runtime/ppu/tests/test_ppu_fma_fast.c" "$work/fma.lo" -o "$work/test" -lm
# (no FMA instruction may be in it: the comparison would not be with the console's code)
if llvm-objdump-${CLANG_VER} -d --no-show-raw-insn "$work/test" | grep -qE '\svfn?m(add|sub)'; then
    echo "test_fma_fast: the test was built with an FMA instruction in it" >&2; exit 1
fi
"$work/test" "${1:-2000000}"
