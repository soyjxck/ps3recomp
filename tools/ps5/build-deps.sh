#!/usr/bin/env bash
# ps3recomp - build the libraries a PS5 title of this runtime links, for the console.
#
#   tools/ps5/build-deps.sh
#
# Into $PS5_DEPS (default: ps5-deps beside the payload SDK), as static
# libraries with their CMake packages:
#
#   zlib      frame capture and replay, and whatever of a port reads gzip
#   glslang   the Vulkan engine translates guest shaders (HLSL -> SPIR-V) with
#             it at run time, with SPIRV-Tools for the legalisation HLSL needs
#
# Each is fetched as a release archive, checked against the hash pinned here,
# and built with the payload SDK's compiler (PS5_PAYLOAD_SDK). Nothing is
# installed on the host and nothing touches the console.
#
#   PS5_PAYLOAD_SDK   the PS5 payload SDK (the fork with libps5platform)
#   PS5_DEPS          where to install
#   BUILD_JOBS        parallel jobs (default 8)
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(cd -- "$here/../.." && pwd)
sdk=${PS5_PAYLOAD_SDK:?set PS5_PAYLOAD_SDK to the PS5 payload SDK}
deps=${PS5_DEPS:-$(dirname "$sdk")/ps5-deps}
work="$deps/.work"
jobs=${BUILD_JOBS:-8}
toolchain="$root/cmake/toolchains/ps5.cmake"
export PS5_PAYLOAD_SDK="$sdk" PS5_DEPS="$deps"
mkdir -p "$deps" "$work"

zlib_version=1.3.1
zlib_hash=9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
glslang_version=15.1.0
glslang_hash=4bdcd8cdb330313f0d4deed7be527b0ac1c115ff272e492853a6e98add61b4bc
# SPIRV-Tools and SPIRV-Headers at the revisions glslang's known_good.json
# names for that release (checked below against the file itself).
spirv_tools_commit=4d2f0b40bfe290dea6c6904dafdf7fd8328ba346
spirv_tools_hash=41481a45441d92b2404aa06bdecbb0302f22636335be4e19023632c83fa89aa1
spirv_headers_commit=3f17b2af6784bfa2c5aa5dbb8e0e74a607dd8b3b
spirv_headers_hash=2301e11e5c77213258d6863bf4e6c607a8c6431fa8336e98ac6a2131bd6284f8

fetch() {   # url file sha256 ("" = not pinned: the hash is printed)
    local url=$1 file=$2 hash=$3
    if [[ ! -f $file ]]; then
        curl -fsSL --retry 3 -o "$file.part" "$url"
        mv "$file.part" "$file"
    fi
    local got
    got=$(sha256sum "$file" | cut -d' ' -f1)
    if [[ -n $hash && $got != "$hash" ]]; then
        echo "checksum mismatch for $file: got $got, pinned $hash" >&2
        exit 1
    fi
    [[ -n $hash ]] || echo "  $(basename "$file") sha256 $got"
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

# ---- zlib ---------------------------------------------------------------------
if [[ ! -f $deps/lib/libz.a || $(cat "$deps/.zlib-version" 2> /dev/null) != "$zlib_version" ]]; then
    echo "==> zlib $zlib_version"
    fetch "https://github.com/madler/zlib/releases/download/v$zlib_version/zlib-$zlib_version.tar.gz" \
        "$work/zlib-$zlib_version.tar.gz" "$zlib_hash"
    rm -rf "$work/zlib-$zlib_version" "$work/zlib-build"
    tar -xzf "$work/zlib-$zlib_version.tar.gz" -C "$work"
    configure "$work/zlib-$zlib_version" "$work/zlib-build" -DZLIB_BUILD_EXAMPLES=OFF
    # only the static library: the shared one and the examples would be linked
    cmake --build "$work/zlib-build" -j "$jobs" --target zlibstatic > "$work/zlib-build.build.log" 2>&1 ||
        { grep -E "error|FAILED" "$work/zlib-build.build.log" | head -30 >&2; exit 1; }
    mkdir -p "$deps/lib" "$deps/include"
    cp "$work/zlib-build/libz.a" "$deps/lib/libz.a"
    cp "$work/zlib-$zlib_version/zlib.h" "$work/zlib-build/zconf.h" "$deps/include/"
    echo "$zlib_version" > "$deps/.zlib-version"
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
    configure "$source_dir" "$work/glslang-build" \
        -DENABLE_OPT=ON -DALLOW_EXTERNAL_SPIRV_TOOLS=OFF -DBUILD_EXTERNAL=ON -DENABLE_HLSL=ON \
        -DENABLE_GLSLANG_BINARIES=OFF -DGLSLANG_TESTS=OFF -DENABLE_GLSLANG_JS=OFF \
        -DSPIRV_SKIP_EXECUTABLES=ON -DSPIRV_SKIP_TESTS=ON -DSPIRV_WERROR=OFF \
        -DCMAKE_CXX_FLAGS="-w"
    build "$work/glslang-build"
    # (SPIRV-Tools also installs a shared variant of itself, whatever it is
    # asked. Its CMake package names the file, so it stays; glslang's targets
    # link the static ones.)
    echo "$glslang_version" > "$deps/.glslang-version"
fi

echo "==> $deps"
ls "$deps/lib" | tr '\n' ' '
echo
