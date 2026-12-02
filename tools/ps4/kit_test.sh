#!/usr/bin/env bash
# The kit's own sample (a Vulkan test title, PKIT00001) built and packaged:
# the proof that the toolchain, RADV and the package tools work on this host.
#
#   tools/ps4/kit_test.sh
#
# It is the kit's samples/kit-test/build.sh with this tree's paths, the
# compiler found by env.sh, and without the kit's SMB/NFS file layer (which
# needs libsmb2 and libnfs in the sysroot). The package lands in
# $PS4_ROOT/out.
set -euo pipefail
source "$(dirname "$0")/env.sh"
source "$PS4_KIT/toolchain/env.sh"
VERSION="${KIT_TEST_VERSION:-00.01}"
B="$PS4_ROOT/build/kit-test"
OUT="$PS4_ROOT/out"
mkdir -p "$B" "$OUT" "$PS4_ROOT/logs"

ps4_cmake -S "$PS4_KIT/samples/kit-test" -B "$B" -G Ninja -DCLANG_VER="$CLANG_VER" \
    -DPS4_KIT_NETFS=OFF -DKIT_TEST_VERSION="$VERSION" > "$PS4_ROOT/logs/kit-test-configure.log" 2>&1 \
    || { tail -30 "$PS4_ROOT/logs/kit-test-configure.log"; exit 1; }
ninja -C "$B" -j"$JOBS" > "$PS4_ROOT/logs/kit-test-build.log" 2>&1 \
    || { grep -E "error|undefined|missing" "$PS4_ROOT/logs/kit-test-build.log" | head -40; exit 1; }

STAGE="$B/stage"
rm -rf "$STAGE"
mkdir -p "$STAGE/sce_sys"
cp "$B/kit_test_eboot/eboot.bin" "$STAGE/eboot.bin"
cp "$PS4_KIT/samples/kit-test/sce_sys/icon0.png" "$STAGE/sce_sys/"
PKG="$(NO_RIGHT_SPRX=1 bash "$PS4_KIT/scripts/make-pkg.sh" "$STAGE" PKIT00001 "PS4 Kit Test" "$VERSION" PS4KITTEST "$OUT" | tail -1)"
ls -la "$B/kit_test" "$B/kit_test_eboot/eboot.bin" "$PKG"
