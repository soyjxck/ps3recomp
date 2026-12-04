#!/usr/bin/env bash
# ps3recomp - Mesa's BLAKE3 without its AVX2 and AVX-512 code, for the
# PlayStation 4.
#
#   tools/ps4/narrow_blake3.sh        (after the kit's Mesa build; setup.sh runs it)
#
# Mesa hashes with BLAKE3, whose library has hand-written AVX2 and AVX-512
# versions next to the SSE2, SSE4.1 and portable ones, and picks one by what
# the processor reports. The PlayStation 4's processor has neither, so those
# versions are never called there. But the kit links the library whole, so
# their instructions are in the program, and tools/ps4/check_isa.sh finds
# them (3,200 of them: the only ones in a game-sized title).
#
# This takes the two objects out of the kit's libblake3.a and puts in one
# whose functions of those names do the portable version's work with the same
# arguments (blake3_xof_many_avx512 has no portable twin and stops the
# program: it is only ever called where AVX-512 is reported). The original is
# kept beside it as libblake3.a.wide. Running it again changes nothing.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source "$here/env.sh"
lib="$PS4_MESA_BUILD/src/util/blake3/libblake3.a"
[ -f "$lib" ] || { echo "narrow_blake3: no $lib (build Mesa first: setup.sh)" >&2; exit 1; }
ar=llvm-ar-${CLANG_VER}
command -v "$ar" > /dev/null || ar=llvm-ar
nm=llvm-nm-${CLANG_VER}
command -v "$nm" > /dev/null || nm=llvm-nm

if ! "$ar" t "$lib" | grep -qE 'blake3_avx(2|512)_'; then
    echo "narrow_blake3: $lib has no AVX2 or AVX-512 objects (done before)"
    exit 0
fi
[ -f "$lib.wide" ] || cp -p "$lib" "$lib.wide"

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cat > "$work/blake3_narrow.S" << 'EOF'
# Same arguments as the portable functions: a jump keeps them where they are.
        .text
        .p2align 4
        .globl blake3_hash_many_avx2
        .type blake3_hash_many_avx2, @function
blake3_hash_many_avx2:
        jmp blake3_hash_many_portable
        .size blake3_hash_many_avx2, .-blake3_hash_many_avx2

        .p2align 4
        .globl blake3_hash_many_avx512
        .type blake3_hash_many_avx512, @function
blake3_hash_many_avx512:
        jmp blake3_hash_many_portable
        .size blake3_hash_many_avx512, .-blake3_hash_many_avx512

        .p2align 4
        .globl blake3_compress_in_place_avx512
        .type blake3_compress_in_place_avx512, @function
blake3_compress_in_place_avx512:
        jmp blake3_compress_in_place_portable
        .size blake3_compress_in_place_avx512, .-blake3_compress_in_place_avx512

        .p2align 4
        .globl blake3_compress_xof_avx512
        .type blake3_compress_xof_avx512, @function
blake3_compress_xof_avx512:
        jmp blake3_compress_xof_portable
        .size blake3_compress_xof_avx512, .-blake3_compress_xof_avx512

# Never called without AVX-512, which this processor does not report.
        .p2align 4
        .globl blake3_xof_many_avx512
        .type blake3_xof_many_avx512, @function
blake3_xof_many_avx512:
        ud2
        .size blake3_xof_many_avx512, .-blake3_xof_many_avx512

        .section .note.GNU-stack,"",@progbits
EOF
"clang-${CLANG_VER}" -target x86_64-pc-freebsd12-elf -c "$work/blake3_narrow.S" -o "$work/blake3_narrow.S.o"

# Meson writes a thin archive (members named by their paths beside it): the
# new one is an ordinary archive of those files but the two, and the stub.
members=()
while IFS= read -r m; do
    case $m in /*) members+=("$m") ;; *) members+=("$(dirname "$lib")/$m") ;; esac
done < <(cd "$(dirname "$lib")" && "$ar" t "$lib.wide" | grep -vE 'blake3_avx(2|512)_')
"$ar" rcs "$work/libblake3.a" "${members[@]}" "$work/blake3_narrow.S.o"

# The same functions are defined as before, and nothing else is missing.
want=$("$nm" --defined-only "$lib.wide" 2> /dev/null | awk '$2 == "T" && $3 !~ /^_/ { print $3 }' | sort -u)
have=$("$nm" --defined-only "$work/libblake3.a" 2> /dev/null | awk '$2 == "T" && $3 !~ /^_/ { print $3 }' | sort -u)
if [ "$want" != "$have" ]; then
    echo "narrow_blake3: the new library does not define the same functions:" >&2
    diff <(echo "$want") <(echo "$have") >&2 || true
    exit 1
fi
cp "$work/libblake3.a" "$lib"
echo "narrow_blake3: $lib holds no AVX2 or AVX-512 code (the original: $lib.wide)"
