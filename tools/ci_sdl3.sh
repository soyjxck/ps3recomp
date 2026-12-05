#!/bin/sh
# SDL3 from its release sources, into a prefix: for a Linux without an SDL3
# package (Ubuntu 24.04, the CI runners' image), or to have the static
# library a release links (PS3RECOMP_SDL3_STATIC=ON).
#
#   tools/ci_sdl3.sh <prefix> [cmake arguments for SDL...]
#
# Builds the shared and the static library of the version pinned below, and
# its CMake package and sdl3.pc. Afterwards:
#
#   cmake -DCMAKE_PREFIX_PATH=<prefix> ...          (find_package(SDL3))
#   PKG_CONFIG_PATH=<prefix>/lib/pkgconfig          (the pad tests' pkg-config)
#   LD_LIBRARY_PATH=<prefix>/lib                    (to run what linked the shared one)
#
# SDL finds the window systems and sound servers it is built for from their
# development packages. The Debian/Ubuntu ones, of which it insists on the
# X11 and Wayland ones (or -DSDL_UNIX_CONSOLE_BUILD=ON for none):
#   libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxfixes-dev libxi-dev
#   libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev libdecor-0-dev
#   libdrm-dev libgbm-dev libegl1-mesa-dev libasound2-dev libpulse-dev
#   libpipewire-0.3-dev libudev-dev libdbus-1-dev libibus-1.0-dev libusb-1.0-0-dev
# Its configure summary says which it found.
set -eu
ver=3.4.22
sha256=60311d7eb782ba4db8dcf29c01c25e04071973a464a31dd96016dcdbe3ec9427
prefix=${1:?usage: ci_sdl3.sh <prefix> [cmake arguments for SDL...]}
shift
work=${SDL3_BUILD_DIR:-${TMPDIR:-/tmp}/sdl3-$ver-build}
mkdir -p "$work"
tarball=$work/SDL3-$ver.tar.gz
if [ ! -f "$tarball" ]; then
  curl -fsSL -o "$tarball.part" "https://github.com/libsdl-org/SDL/releases/download/release-$ver/SDL3-$ver.tar.gz"
  mv "$tarball.part" "$tarball"
fi
echo "$sha256  $tarball" | sha256sum -c -
rm -rf "$work/SDL3-$ver"
tar -xzf "$tarball" -C "$work"
cmake -S "$work/SDL3-$ver" -B "$work/build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
  -DSDL_SHARED=ON -DSDL_STATIC=ON -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DSDL_TEST_LIBRARY=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF "$@"
cmake --build "$work/build"
cmake --install "$work/build"
echo "ci_sdl3: SDL $ver in $prefix"
