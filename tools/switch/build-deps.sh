#!/usr/bin/env bash
# ps3recomp - build the libraries a Switch title of this runtime links, for the console.
#
#   tools/switch/build-deps.sh
#
# Into $SWITCH_DEPS (default: switch-deps beside this checkout), as static
# libraries with their CMake packages:
#
#   Vulkan-Headers   what the draw engine is compiled against (the driver, a
#                    Mesa NVK build for the Switch, brings no loader and is
#                    linked into the title: see docs/SWITCH.md)
#   glslang          the Vulkan engine translates guest shaders (HLSL -> SPIR-V)
#                    with it at run time, with SPIRV-Tools for the legalisation
#                    HLSL needs
#
# zlib is devkitPro's (dkp-pacman -S switch-zlib). Each of the others is
# fetched as a release archive, checked against the hash pinned here, and
# built with devkitA64 through cmake/toolchains/switch.cmake. Nothing is
# installed into devkitPro's own folders and nothing touches a console.
#
#   DEVKITPRO     devkitPro's root (/opt/devkitpro)
#   SWITCH_DEPS   where to install
#   BUILD_JOBS    parallel jobs (default 4)
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(cd -- "$here/../.." && pwd)
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
[[ -f $DEVKITPRO/cmake/Switch.cmake ]] || { echo "DEVKITPRO ($DEVKITPRO) has no cmake/Switch.cmake" >&2; exit 1; }
deps=${SWITCH_DEPS:-$(dirname "$root")/switch-deps}
work="$deps/.work"
jobs=${BUILD_JOBS:-4}
toolchain="$root/cmake/toolchains/switch.cmake"
export SWITCH_DEPS="$deps"
mkdir -p "$deps" "$work"

vulkan_headers_version=1.4.309.0
vulkan_headers_hash=2bc1b4127950badc80212abf1edfa5c3b5032f3425edf37255863ba7592c1969
glslang_version=15.1.0
glslang_hash=4bdcd8cdb330313f0d4deed7be527b0ac1c115ff272e492853a6e98add61b4bc
# SPIRV-Tools and SPIRV-Headers at the revisions glslang's known_good.json
# names for that release (checked below against the file itself).
spirv_tools_commit=4d2f0b40bfe290dea6c6904dafdf7fd8328ba346
spirv_tools_hash=41481a45441d92b2404aa06bdecbb0302f22636335be4e19023632c83fa89aa1
spirv_headers_commit=3f17b2af6784bfa2c5aa5dbb8e0e74a607dd8b3b
spirv_headers_hash=2301e11e5c77213258d6863bf4e6c607a8c6431fa8336e98ac6a2131bd6284f8

fetch() {   # url file sha256
    local url=$1 file=$2 hash=$3
    if [[ ! -f $file ]]; then
        curl -fsSL --retry 3 -o "$file.part" "$url"
        mv "$file.part" "$file"
    fi
    local got
    got=$(sha256sum "$file" | cut -d' ' -f1)
    if [[ $got != "$hash" ]]; then
        echo "checksum mismatch for $file: got $got, pinned $hash" >&2
        exit 1
    fi
}

configure() {   # source build [cmake options...]
    local source=$1 build=$2
    shift 2
    cmake -S "$source" -B "$build" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$toolchain" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$deps" -DBUILD_SHARED_LIBS=OFF \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 "$@" > "$build.configure.log" 2>&1 ||
        { tail -30 "$build.configure.log" >&2; exit 1; }
}

build() {   # build
    cmake --build "$1" -j "$jobs" > "$1.build.log" 2>&1 ||
        { grep -E "error|FAILED" "$1.build.log" | head -30 >&2; exit 1; }
    cmake --install "$1" > "$1.install.log" 2>&1 || { tail -20 "$1.install.log" >&2; exit 1; }
}

# ---- Vulkan-Headers -------------------------------------------------------------
if [[ ! -f $deps/include/vulkan/vulkan.h || $(cat "$deps/.vulkan-headers-version" 2> /dev/null) != "$vulkan_headers_version" ]]; then
    echo "==> Vulkan-Headers $vulkan_headers_version"
    fetch "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/vulkan-sdk-$vulkan_headers_version.tar.gz" \
        "$work/vulkan-headers-$vulkan_headers_version.tar.gz" "$vulkan_headers_hash"
    rm -rf "$work/vulkan-headers"
    mkdir -p "$work/vulkan-headers" "$deps/include"
    tar -xzf "$work/vulkan-headers-$vulkan_headers_version.tar.gz" -C "$work/vulkan-headers" --strip-components=1
    rm -rf "$deps/include/vulkan" "$deps/include/vk_video"
    cp -r "$work/vulkan-headers/include/vulkan" "$work/vulkan-headers/include/vk_video" "$deps/include/"
    echo "$vulkan_headers_version" > "$deps/.vulkan-headers-version"
fi

# ---- glslang (with SPIRV-Tools) -------------------------------------------------
if [[ ! -f $deps/lib/libglslang.a || $(cat "$deps/.glslang-version" 2> /dev/null) != "$glslang_version" ]]; then
    echo "==> glslang $glslang_version"
    fetch "https://github.com/KhronosGroup/glslang/archive/refs/tags/$glslang_version.tar.gz" \
        "$work/glslang-$glslang_version.tar.gz" "$glslang_hash"
    rm -rf "$work/glslang-$glslang_version" "$work/glslang-build"
    tar -xzf "$work/glslang-$glslang_version.tar.gz" -C "$work"
    source_dir="$work/glslang-$glslang_version"
    # the revisions this release was tested with
    read -r want_tools want_headers < <(python3 -I - "$source_dir/known_good.json" << 'PY'
import json, sys
commits = {c["name"]: c["commit"] for c in json.load(open(sys.argv[1]))["commits"]}
print(commits["spirv-tools"], commits["spirv-tools/external/spirv-headers"])
PY
    )
    if [[ $want_tools != "$spirv_tools_commit" || $want_headers != "$spirv_headers_commit" ]]; then
        echo "glslang $glslang_version names SPIRV-Tools $want_tools and SPIRV-Headers $want_headers;" >&2
        echo "this script pins $spirv_tools_commit and $spirv_headers_commit" >&2
        exit 1
    fi
    fetch "https://github.com/KhronosGroup/SPIRV-Tools/archive/$spirv_tools_commit.tar.gz" \
        "$work/spirv-tools-$spirv_tools_commit.tar.gz" "$spirv_tools_hash"
    fetch "https://github.com/KhronosGroup/SPIRV-Headers/archive/$spirv_headers_commit.tar.gz" \
        "$work/spirv-headers-$spirv_headers_commit.tar.gz" "$spirv_headers_hash"
    mkdir -p "$source_dir/External/spirv-tools"
    tar -xzf "$work/spirv-tools-$spirv_tools_commit.tar.gz" -C "$source_dir/External/spirv-tools" --strip-components=1
    mkdir -p "$source_dir/External/spirv-tools/external/spirv-headers"
    tar -xzf "$work/spirv-headers-$spirv_headers_commit.tar.gz" \
        -C "$source_dir/External/spirv-tools/external/spirv-headers" --strip-components=1
    # UNIX: devkitPro's platform is neither Windows nor a Unix to CMake, and
    # glslang's OS layer for it is the pthreads one. The warnings are silenced
    # in the Release flags and not in CMAKE_CXX_FLAGS: those carry the
    # toolchain's own (-mtp=soft among them, without which thread-local
    # storage is read through a register libnx does not set).
    configure "$source_dir" "$work/glslang-build" -DUNIX=1 \
        -DENABLE_OPT=ON -DALLOW_EXTERNAL_SPIRV_TOOLS=OFF -DBUILD_EXTERNAL=ON -DENABLE_HLSL=ON \
        -DENABLE_GLSLANG_BINARIES=OFF -DGLSLANG_TESTS=OFF -DENABLE_GLSLANG_JS=OFF \
        -DSPIRV_SKIP_EXECUTABLES=ON -DSPIRV_SKIP_TESTS=ON -DSPIRV_WERROR=OFF \
        -DSPIRV_TOOLS_BUILD_STATIC=ON \
        -DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG -w" -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG -w"
    if ! grep -q -- "-mtp=soft" "$work/glslang-build/build.ninja"; then
        echo "the toolchain's flags did not reach the glslang build" >&2
        exit 1
    fi
    build "$work/glslang-build"
    echo "$glslang_version" > "$deps/.glslang-version"
fi

echo "==> $deps"
ls "$deps/lib" 2> /dev/null | tr '\n' ' '
echo
