# ps3recomp - settings of the PlayStation 4 build (source this).
#
# Everything lives under PS4_ROOT (default ~/ps4):
#
#   $PS4_ROOT/ps4-kit        iHaiDeeZ/ps4-kit (MIT): its runtime, the RADV patches, the presenter,
#                            the package scripts. A checkout of it is the one thing to make by hand.
#   $PS4_ROOT/pacbrew        the OpenOrbis toolchain files (fetch_openorbis.sh, fetch_create_fself.sh)
#   $PS4_ROOT/ps4kit-build   the kit's build tree: sysroot (libc++), Mesa, tools
#   $PS4_ROOT/deps           glslang built for the console (build-deps.sh)
#   $PS4_BUILD               build folders (default $PS4_ROOT/build): a title the size of a game writes
#                            gigabytes there, so point it at a disk with the room
#
# The kit's scripts read PS4_KIT, PSB, OPENORBIS, PS4_SYSROOT, CLANG_VER and JOBS; cmake/toolchains/ps4.cmake
# reads PS4_KIT and PS4_DEPS.
export PS4_ROOT="${PS4_ROOT:-$HOME/ps4}"
export PS4_KIT="${PS4_KIT:-$PS4_ROOT/ps4-kit}"
export PSB="${PSB:-$PS4_ROOT/ps4kit-build}"
export PS4_SYSROOT="${PS4_SYSROOT:-$PSB/sysroot}"
export PS4_MESA_BUILD="${PS4_MESA_BUILD:-$PSB/build/mesa}"
export PS4_DEPS="${PS4_DEPS:-$PS4_ROOT/deps}"
export PS4_BUILD="${PS4_BUILD:-$PS4_ROOT/build}"
export OPENORBIS="${OPENORBIS:-$PS4_ROOT/pacbrew/opt/pacbrew/ps4/openorbis}"
export OO_PS4_TOOLCHAIN="$OPENORBIS"
# The kit is written for clang 21; clang 19 builds it too.
if [ -z "${CLANG_VER:-}" ]; then
    for v in 21 20 19; do
        if command -v "clang-$v" >/dev/null 2>&1; then CLANG_VER=$v; break; fi
    done
fi
export CLANG_VER
export JOBS="${JOBS:-4}"
export DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1
