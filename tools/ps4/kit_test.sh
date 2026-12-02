#!/usr/bin/env bash
# ps3recomp - ps4-kit's own sample (a Vulkan test title, PKIT00001) built and
# packaged: the proof that the toolchain, RADV and the package tools of
# tools/ps4/setup.sh work on this machine, with nothing of this runtime in it.
#
#   tools/ps4/kit_test.sh
#
# It is the kit's samples/kit-test/build.sh with this tree's paths, the
# compiler env.sh finds, and without the kit's SMB/NFS file layer (which
# needs libsmb2 and libnfs in the sysroot). Built in $PS4_BUILD/kit-test; the
# package is packed and checked as a title of the runtime's is
# (title/package.sh).
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source "$here/env.sh"
source "$PS4_KIT/toolchain/env.sh"
version="${KIT_TEST_VERSION:-00.01}"
build="$PS4_BUILD/kit-test"
mkdir -p "$build"

ps4_cmake -S "$PS4_KIT/samples/kit-test" -B "$build" -G Ninja -DCLANG_VER="$CLANG_VER" \
    -DPS4_KIT_NETFS=OFF -DKIT_TEST_VERSION="$version" > "$build/configure.log" 2>&1 ||
    { tail -30 "$build/configure.log" >&2; exit 1; }
ninja -C "$build" -j "$JOBS" > "$build/build.log" 2>&1 ||
    { grep -E "^FAILED|rror:|undefined symbol|check-oelf" "$build/build.log" | cut -c1-300 | head -40 >&2; exit 1; }
grep -h "check-oelf" "$build/build.log" | sed 's/^-- //' | cut -c1-200

bash "$here/title/package.sh" --eboot "$build/kit_test_eboot/eboot.bin" --title-id PKIT00001 \
    --name "PS4 Kit Test" --version "$version" --label PS4KITTEST --out "$build/pkg"
