#!/usr/bin/env bash
# ps3recomp - build the library a PS4 title of this runtime links, for the console.
#
#   tools/ps4/build-deps.sh
#
# Into $PS4_DEPS (tools/ps4/env.sh: ~/ps4/deps), as static libraries with
# their CMake package:
#
#   glslang   the Vulkan engine translates guest shaders (HLSL -> SPIR-V) with
#             it at run time, with SPIRV-Tools for the legalisation HLSL needs
#
# (zlib is OpenOrbis' own, from PacBrew: fetch_openorbis.sh.) The archives and
# their hashes are the ones tools/ps5/build-deps.sh pins: the two consoles
# translate with the same glslang. Built with the kit's toolchain through
# cmake/toolchains/ps4.cmake; nothing is installed on the host.
#
#   JOBS   parallel jobs (default 4)
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(cd -- "$here/../.." && pwd)
source "$here/env.sh"
deps=$PS4_DEPS
work="$deps/.work"
toolchain="$root/cmake/toolchains/ps4.cmake"
export PS4_DEPS_BUILD=1
mkdir -p "$deps" "$work"

pin() { sed -n "s/^$1=//p" "$root/tools/ps5/build-deps.sh"; }
glslang_version=$(pin glslang_version)
glslang_hash=$(pin glslang_hash)
spirv_tools_commit=$(pin spirv_tools_commit)
spirv_tools_hash=$(pin spirv_tools_hash)
spirv_headers_commit=$(pin spirv_headers_commit)
spirv_headers_hash=$(pin spirv_headers_hash)
for v in "$glslang_version" "$glslang_hash" "$spirv_tools_commit" "$spirv_tools_hash" "$spirv_headers_commit" "$spirv_headers_hash"; do
    [[ -n $v ]] || { echo "tools/ps5/build-deps.sh no longer pins what this script reads from it" >&2; exit 1; }
done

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

if [[ ! -f $deps/lib/libglslang.a || $(cat "$deps/.glslang-version" 2> /dev/null) != "$glslang_version" ]]; then
    echo "==> glslang $glslang_version"
    fetch "https://github.com/KhronosGroup/glslang/archive/refs/tags/$glslang_version.tar.gz" \
        "$work/glslang-$glslang_version.tar.gz" "$glslang_hash"
    fetch "https://github.com/KhronosGroup/SPIRV-Tools/archive/$spirv_tools_commit.tar.gz" \
        "$work/spirv-tools-$spirv_tools_commit.tar.gz" "$spirv_tools_hash"
    fetch "https://github.com/KhronosGroup/SPIRV-Headers/archive/$spirv_headers_commit.tar.gz" \
        "$work/spirv-headers-$spirv_headers_commit.tar.gz" "$spirv_headers_hash"
    source_dir="$work/glslang-$glslang_version"
    rm -rf "$source_dir" "$work/glslang-build"
    tar -xzf "$work/glslang-$glslang_version.tar.gz" -C "$work"
    mkdir -p "$source_dir/External/spirv-tools/external/spirv-headers"
    tar -xzf "$work/spirv-tools-$spirv_tools_commit.tar.gz" -C "$source_dir/External/spirv-tools" --strip-components=1
    tar -xzf "$work/spirv-headers-$spirv_headers_commit.tar.gz" \
        -C "$source_dir/External/spirv-tools/external/spirv-headers" --strip-components=1
    env -u CFLAGS -u CXXFLAGS -u CPPFLAGS -u LDFLAGS -u LIBS \
        cmake -S "$source_dir" -B "$work/glslang-build" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$toolchain" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$deps" -DBUILD_SHARED_LIBS=OFF \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DENABLE_OPT=ON -DALLOW_EXTERNAL_SPIRV_TOOLS=OFF -DBUILD_EXTERNAL=ON -DENABLE_HLSL=ON \
        -DENABLE_GLSLANG_BINARIES=OFF -DGLSLANG_TESTS=OFF -DENABLE_GLSLANG_JS=OFF \
        -DSPIRV_SKIP_EXECUTABLES=ON -DSPIRV_SKIP_TESTS=ON -DSPIRV_WERROR=OFF \
        -DSPIRV_TOOLS_BUILD_STATIC=ON \
        -DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG -w" -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG -w" \
        > "$work/glslang-build.configure.log" 2>&1 ||
        { tail -30 "$work/glslang-build.configure.log" >&2; exit 1; }
    # (Not CMAKE_CXX_FLAGS: the kit's toolchain file puts the console's target,
    # C library and libc++ there, and a value given here replaces them: the
    # libraries then compile for the build machine, against its own C++
    # library, without a word, and only fail when a title is linked.)
    cmake --build "$work/glslang-build" -j "$JOBS" > "$work/glslang-build.build.log" 2>&1 ||
        { grep -E "error|FAILED" "$work/glslang-build.build.log" | cut -c1-300 | head -30 >&2; exit 1; }
    cmake --install "$work/glslang-build" > "$work/glslang-build.install.log" 2>&1 ||
        { tail -20 "$work/glslang-build.install.log" >&2; exit 1; }
    # Built against the console's libc++ and no other: its names are in
    # std::__1, the build machine's libstdc++ marks its own with __cxx11.
    nm_tool="$OPENORBIS/bin/llvm-nm"
    ours=$("$nm_tool" "$deps/lib/libglslang.a" 2> /dev/null | grep -c 'NSt3__1' || true)
    theirs=$("$nm_tool" "$deps/lib/libglslang.a" "$deps/lib/libSPIRV-Tools-opt.a" 2> /dev/null | grep -c 'B5cxx11' || true)
    if [[ $ours -eq 0 || $theirs -ne 0 ]]; then
        echo "glslang was not compiled against the console's C++ library ($ours names in std::__1, $theirs of libstdc++)" >&2
        rm -f "$deps/lib/libglslang.a"
        exit 1
    fi
    echo "$glslang_version" > "$deps/.glslang-version"
    # the sources and objects are not needed again: the archives stay
    rm -rf "$source_dir" "$work/glslang-build"
fi

echo "==> $deps"
ls "$deps/lib" | tr '\n' ' '
echo
