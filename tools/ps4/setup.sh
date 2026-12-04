#!/usr/bin/env bash
# ps3recomp - the PlayStation 4 toolchain, from a checkout of ps4-kit to a
# Vulkan driver and glslang built for the console.
#
#   tools/ps4/setup.sh [--trim]
#
# On Linux (or WSL), in this order, each step skipped when its result is
# there already:
#
#   1. the OpenOrbis files from PacBrew's packages, and create-fself from
#      OpenOrbis' own release (fetch_openorbis.sh, fetch_create_fself.sh);
#   2. the kit's libc header overlay and libc++ for the console (the kit's
#      toolchain/build-libcxx.sh; it downloads LLVM's runtime sources);
#   3. OpenOrbis' zlib into the kit's sysroot, where its link of RADV looks;
#   4. Mesa at the kit's tag with the kit's patches (fetch_mesa.sh), and RADV
#      as static libraries (the kit's gpu/build-mesa.sh);
#   5. glslang with SPIRV-Tools (build-deps.sh).
#
# --trim then removes what was only needed to build: LLVM's sources, libc++'s
# and Mesa's build leftovers, and Mesa's tree but for include/ (about 700 MB;
# fetch_mesa.sh fetches it again when the driver has to be rebuilt).
#
# Needs: git, curl, clang with lld and the llvm-* tools (19 or later; the kit
# is written for 21), cmake, ninja, meson 1.4 or later, python3 with mako and
# PyYAML, glslangValidator. And ps4-kit itself in $PS4_KIT (env.sh: ~/ps4/ps4-kit):
#
#   git clone https://github.com/iHaiDeeZ/ps4-kit ~/ps4/ps4-kit
#
# This was written against its commit e06a0151 (2026-11-30).
#
#   JOBS   parallel jobs (default 4)
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source "$here/env.sh"
trim=0
[[ ${1:-} == --trim ]] && trim=1

[[ -f $PS4_KIT/toolchain/ps4-kit-toolchain.cmake ]] ||
    { echo "no ps4-kit in $PS4_KIT: git clone https://github.com/iHaiDeeZ/ps4-kit $PS4_KIT" >&2; exit 1; }
[[ -n ${CLANG_VER:-} ]] || { echo "no clang-21, clang-20 or clang-19 on this machine" >&2; exit 1; }
for tool in git curl cmake ninja meson python3 glslangValidator "clang-$CLANG_VER" "ld.lld-$CLANG_VER" "llvm-ar-$CLANG_VER"; do
    command -v "$tool" > /dev/null || { echo "missing: $tool" >&2; exit 1; }
done
# The kit's scripts call one another by path and are not executable in a
# fresh checkout.
chmod +x "$PS4_KIT"/toolchain/*.sh "$PS4_KIT"/toolchain/bin/* "$PS4_KIT"/gpu/*.sh "$PS4_KIT"/scripts/*.sh
mkdir -p "$PSB/src" "$PSB/build" "$PSB/logs" "$PSB/sysroot/lib" "$PSB/sysroot/include" "$PS4_ROOT/logs"

echo "==> OpenOrbis"
bash "$here/fetch_openorbis.sh" > "$PS4_ROOT/logs/openorbis.log" 2>&1 || { tail -5 "$PS4_ROOT/logs/openorbis.log" >&2; exit 1; }
bash "$here/fetch_create_fself.sh" >> "$PS4_ROOT/logs/openorbis.log" 2>&1 || { tail -5 "$PS4_ROOT/logs/openorbis.log" >&2; exit 1; }

if [[ ! -f $PS4_SYSROOT/lib/libc++.a ]]; then
    echo "==> libc++"
    bash "$PS4_KIT/toolchain/build-libcxx.sh" > "$PS4_ROOT/logs/libcxx.log" 2>&1 || { tail -20 "$PS4_ROOT/logs/libcxx.log" >&2; exit 1; }
fi
[[ -f $PS4_SYSROOT/lib/libz.a ]] || cp "$OPENORBIS/usr/lib/libz.a" "$PS4_SYSROOT/lib/"
[[ -f $PS4_SYSROOT/include/zlib.h ]] || cp "$OPENORBIS/usr/include/zlib.h" "$OPENORBIS/usr/include/zconf.h" "$PS4_SYSROOT/include/"

if [[ ! -f $PS4_MESA_BUILD/src/amd/vulkan/libvulkan_radeon.a ]]; then
    echo "==> Mesa (RADV)"
    bash "$here/fetch_mesa.sh" > "$PS4_ROOT/logs/mesa.log" 2>&1 || { tail -5 "$PS4_ROOT/logs/mesa.log" >&2; exit 1; }
    bash "$PS4_KIT/gpu/build-mesa.sh" >> "$PS4_ROOT/logs/mesa.log" 2>&1 || { tail -30 "$PS4_ROOT/logs/mesa.log" >&2; exit 1; }
fi
# BLAKE3's AVX2 and AVX-512 code out of the driver (the console's processor has neither)
bash "$here/narrow_blake3.sh"

echo "==> glslang"
bash "$here/build-deps.sh" > "$PS4_ROOT/logs/deps.log" 2>&1 || { tail -20 "$PS4_ROOT/logs/deps.log" >&2; exit 1; }

if (( trim )); then
    echo "==> trim"
    rm -rf "${PSB:?}"/src/llvm-project-*.src "${PSB:?}/build/libcxx" "${PSB:?}/src/libdrm"
    if [[ -d $PSB/src/mesa/.git && -d $PSB/src/mesa/include/vulkan ]]; then
        git -C "$PSB/src/mesa" log -1 --format=%H > "$PSB/mesa-head.txt"
        mv "$PSB/src/mesa/include" "$PSB/mesa-include.keep"
        rm -rf "${PSB:?}/src/mesa"
        mkdir -p "$PSB/src/mesa"
        mv "$PSB/mesa-include.keep" "$PSB/src/mesa/include"
    fi
fi

echo "==> ready"
echo "OpenOrbis   $OPENORBIS"
echo "sysroot     $PS4_SYSROOT"
echo "RADV        $PS4_MESA_BUILD"
echo "glslang     $PS4_DEPS"
du -sh "$PS4_ROOT" | cut -f1
