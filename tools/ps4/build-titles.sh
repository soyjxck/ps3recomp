#!/usr/bin/env bash
# ps3recomp - build the runtime's own PlayStation 4 titles and package them.
#
#   tools/ps4/build-titles.sh [selftest] [selftest_big] [rsx_replay]     (default: all three)
#
# tools/ps4/titles/CMakeLists.txt says what each is. The build folder is
# $PS4_BUILD/titles (tools/ps4/env.sh), the packages land in its pkg/ folder:
# install one on a console with GoldHEN's package installer. selftest_big
# writes about 1.3 GB while it is built (a 300 MiB program four times over:
# linked, converted, signed, packaged).
#
#   PS4_BIG_CODE_MB   MiB of code in selftest_big (default 300)
#   JOBS              parallel jobs (default 4)
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(cd -- "$here/../.." && pwd)
source "$here/env.sh"
titles=("$@")
[[ ${#titles[@]} -gt 0 ]] || titles=(selftest selftest_big rsx_replay)
build="$PS4_BUILD/titles"
mkdir -p "$build"

env -u CFLAGS -u CXXFLAGS -u CPPFLAGS -u LDFLAGS -u LIBS \
    cmake -S "$here/titles" -B "$build" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$root/cmake/toolchains/ps4.cmake" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DPS4_BIG_CODE_MB="${PS4_BIG_CODE_MB:-300}" > "$build/configure.log" 2>&1 ||
    { grep -B2 -A12 "CMake Error" "$build/configure.log" | head -60 >&2; exit 1; }

for title in "${titles[@]}"; do
    ninja -C "$build" -j "$JOBS" "${title}_pkg" > "$build/$title.build.log" 2>&1 ||
        { grep -E "^FAILED|rror:|undefined symbol|check-oelf|differs|could not" "$build/$title.build.log" | cut -c1-300 | head -40 >&2
          echo "$title: the build failed ($build/$title.build.log)" >&2; exit 1; }
    grep -E "check-oelf|read back" "$build/$title.build.log" | sed 's/^-- //' | cut -c1-200
done
ls -la "$build"/pkg/*.pkg
