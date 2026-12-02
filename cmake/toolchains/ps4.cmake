# ps3recomp - CMake toolchain for a PlayStation 4 homebrew title.
#
#   cmake -S . -B build-ps4 -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/ps4.cmake ...
#
# The compiler set-up, the C library and the link recipe are ps4-kit's
# (PS4_KIT names its checkout; its toolchain file takes OPENORBIS, PS4_SYSROOT
# and CLANG_VER from the environment: see docs/PS4.md). This file adds what a
# title of this runtime needs on top:
#
#   - PS3RECOMP_CONSOLE, which the runtime's CMakeLists selects its console
#     paths on;
#   - where the port's dependencies were built for the console (glslang:
#     tools/ps4/build-deps.sh);
#   - for that script only (PS4_DEPS_BUILD in the environment): a system name
#     the libraries' own build files know. The kit configures as "Generic",
#     which glslang and SPIRV-Tools refuse; they are static libraries, nothing
#     of them is linked while they are built, and FreeBSD is what the console
#     is underneath.

if(NOT DEFINED ENV{PS4_KIT} OR NOT EXISTS "$ENV{PS4_KIT}/toolchain/ps4-kit-toolchain.cmake")
    message(FATAL_ERROR "PS4_KIT must name the ps4-kit checkout "
        "(the directory holding toolchain/ps4-kit-toolchain.cmake)")
endif()
if(DEFINED ENV{CLANG_VER} AND NOT DEFINED CLANG_VER)
    set(CLANG_VER $ENV{CLANG_VER})
endif()
include("$ENV{PS4_KIT}/toolchain/ps4-kit-toolchain.cmake")

set(PS3RECOMP_CONSOLE ps4 CACHE STRING "Build for a games console" FORCE)

if(DEFINED ENV{PS4_DEPS_BUILD})
    set(CMAKE_SYSTEM_NAME FreeBSD)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    # A library's build may make a shared variant of itself beside the static
    # one (SPIRV-Tools does, whatever it is asked). Nothing on the console
    # loads one, and the kit has no recipe to link one: an empty file stands
    # in for it.
    set(CMAKE_C_CREATE_SHARED_LIBRARY "\"${CMAKE_COMMAND}\" -E touch <TARGET>")
    set(CMAKE_CXX_CREATE_SHARED_LIBRARY "\"${CMAKE_COMMAND}\" -E touch <TARGET>")
endif()

if(DEFINED ENV{PS4_DEPS})
    list(APPEND CMAKE_FIND_ROOT_PATH "$ENV{PS4_DEPS}")
    list(APPEND CMAKE_PREFIX_PATH "$ENV{PS4_DEPS}")
endif()
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES PS3RECOMP_CONSOLE)
