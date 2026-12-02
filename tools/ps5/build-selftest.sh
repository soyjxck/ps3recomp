#!/usr/bin/env bash
# ps3recomp - build the console self-test as a PlayStation 5 title.
#
#   tools/ps5/build-selftest.sh --runtime BUILD_DIR --out DIR [--big-code MEGABYTES]
#
# BUILD_DIR is a build of this runtime for the console (cmake with
# cmake/toolchains/ps5.cmake; it holds libps3recomp_runtime.a). The title is
# DIR/PPSA93101/, or DIR/PPSA93102/ with --big-code, which pads the program's
# code out to that many MiB to show that an executable the size of a
# recompiled game loads (tests/console_selftest/bigcode.py).
#
# What the title checks and how to read its screen: tests/console_selftest/selftest.c.
#
#   PS5_PAYLOAD_SDK, PS5_VULKAN_DIR   as tools/ps5/link-title.sh
#   PS5_DEPS                          where tools/ps5/build-deps.sh installed
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(cd -- "$here/../.." && pwd)
runtime= out= big=0
while [[ $# -gt 0 ]]; do
    case $1 in
        --runtime) runtime=$2; shift 2 ;;
        --out) out=$2; shift 2 ;;
        --big-code) big=$2; shift 2 ;;
        *) sed -n '3,4p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2; exit 2 ;;
    esac
done
[[ -n $runtime && -n $out ]] || { sed -n '3,4p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2; exit 2; }
sdk=${PS5_PAYLOAD_SDK:?set PS5_PAYLOAD_SDK to the PS5 payload SDK}
vulkan=${PS5_VULKAN_DIR:?set PS5_VULKAN_DIR to a PS5_Vulkan checkout}
deps=${PS5_DEPS:-$(dirname "$sdk")/ps5-deps}
library="$runtime/libps3recomp_runtime.a"
[[ -f $library ]] || { echo "missing: $library" >&2; exit 2; }

if (( big )); then title_id=PPSA93102 name="ps3recomp self-test (large)"; else title_id=PPSA93101 name="ps3recomp self-test"; fi
work="$out/.selftest-$title_id"
mkdir -p "$work"
cc=("$sdk/bin/prospero-clang" -std=c17 -O2 -ffp-contract=off -fno-strict-aliasing -Wall -Wextra
    -include "$root/runtime/platform/console_threads.h"
    -I"$root/runtime/platform" -I"$root/include" -isystem "$vulkan/.deps/native/radv-release/include")
objects=("$work/selftest.o")
if (( big )); then
    python3 -I "$root/tests/console_selftest/bigcode.py" "$big" "$work/bigcode.S"
    "$sdk/bin/prospero-clang" -c "$work/bigcode.S" -o "$work/bigcode.o"
    rm -f "$work/bigcode.S"
    cc+=(-DSELFTEST_BIG_CODE=1)
    objects+=("$work/bigcode.o")
fi
"${cc[@]}" -c "$root/tests/console_selftest/selftest.c" -o "$work/selftest.o"

# The runtime, and what it was built against for the console.
archives=("$library")
for archive in "$deps"/lib/*.a; do archives+=("$archive"); done

bash "$here/link-title.sh" --out "$out" --title-id "$title_id" --name "$name" --work "$work/link" \
    -- "${objects[@]}" "${archives[@]}"
