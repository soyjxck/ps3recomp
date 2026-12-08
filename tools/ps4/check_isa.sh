#!/usr/bin/env bash
# ps3recomp - is there an instruction in a PlayStation 4 program that the
# console's processor does not have?
#
#   tools/ps4/check_isa.sh <linked program (ELF, before eboot.bin is made of it)>
#
# The PlayStation 4's processor (AMD Jaguar, -march=btver2) has SSE4.2, AVX,
# F16C, BMI1, MOVBE and LZCNT, and none of: FMA (FMA3 or FMA4), AVX2,
# BMI2, AVX-512, XOP. One of those is an illegal instruction on the console:
# the title dies the first time it is reached. The program's code is
# disassembled and each group is counted; the exit status is 1 when any is
# found, and the first few are printed with their addresses.
#
# AVX2 is an integer operation (a "vp..." instruction) on a 256-bit register,
# or one of the instructions only AVX2 has. AVX's own 256-bit instructions
# (floating point, vptest, vpermilps/pd) are allowed.
#
# Jaguar also has AMD's SSE4a (extrq, insertq, movntsd, movntss), which
# -march=btver2 lets the compiler use and Intel processors do not have: they
# are counted for the record, and allowed. (So a program built for btver2
# cannot be tried on an Intel PC; a console's rules on Linux are tried there
# with x86-64-v2 instead.)
set -euo pipefail
elf=${1:?usage: check_isa.sh <program.elf>}
objdump=${OBJDUMP:-llvm-objdump}
command -v "$objdump" > /dev/null || objdump=llvm-objdump-19
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

fma='\bvfn?m(add|sub)(sub|add)?[0-9a-z]*\b'
avx2_only='\bv(pbroadcast[bwdq]|broadcasti128|perm2i128|permd|permq|permps|permpd|inserti128|extracti128|p?gather[dq]{2}|gather[dq]p[sd]|pmaskmov[dq]|ps[lr]lv[dq]|psravd|pblendd)\b'
avx2_ymm_int='\bvp[a-z0-9]*\b[^#]*%ymm'
avx2_allowed='\bv(permil(ps|pd)|perm2f128|ptest)\b'
bmi2='\b(shlx|shrx|sarx|rorx|mulx|pdep|pext|bzhi)\b'
avx512='%zmm|%k[0-7]\b|\{%k'
xop='\bv(pcmov|prot[bwdq]|pperm|frcz[a-z]*|pcom[a-z]*|psha[bwdq]|pshl[bwdq]|pmacs[a-z]*|pmadcs[a-z]*)\b'
sse4a='\b(extrq|insertq|movntsd|movntss)\b'

# One line per instruction ("address: mnemonic operands", AT&T syntax); only
# the lines any group could match are kept (a game's program is tens of
# millions of instructions).
"$objdump" -d --no-show-raw-insn "$elf" |
  awk -v count="$work/total" '/^ *[0-9a-f]+:[ \t]/ { n++; sub(/^ */, ""); print } END { print n + 0 > count }' |
  grep -E "$fma|$avx2_only|%ymm|$bmi2|$avx512|$xop|$sse4a" > "$work/all.txt" || true
total=$(cat "$work/total")

bad=0
check() {   # name pattern [pattern to leave out]
    if [ -n "${3:-}" ]; then
        grep -E "$2" "$work/all.txt" | grep -vE "$3" > "$work/$1.txt" || true
    else
        grep -E "$2" "$work/all.txt" > "$work/$1.txt" || true
    fi
    local n; n=$(wc -l < "$work/$1.txt")
    printf '%-14s %d\n' "$1" "$n"
    if [ "$n" -gt 0 ]; then
        bad=1
        head -5 "$work/$1.txt" | sed 's/^/    /'
    fi
}
echo "$elf: $total instructions"
check fma "$fma"
check avx2 "$avx2_only"
check avx2-ymm-int "$avx2_ymm_int" "$avx2_allowed"
check bmi2 "$bmi2"
check avx512 "$avx512"
check xop "$xop"
# (for the record: what AVX and SSE4a the program has, which the console runs)
printf '%-14s %d\n' "avx-ymm (ok)" "$(grep -cE '%ymm' "$work/all.txt" || true)"
printf '%-14s %d\n' "sse4a (ok)" "$(grep -cE "$sse4a" "$work/all.txt" || true)"
if [ "$bad" -ne 0 ]; then
    echo "check_isa: instructions the PlayStation 4 does not have: the program would die on the console"
    exit 1
fi
echo "check_isa: nothing the PlayStation 4's processor lacks"
