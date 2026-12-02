# ps3recomp - CMake toolchain for a PlayStation 5 homebrew title.
#
#   cmake -S . -B build-ps5 -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/ps5.cmake ...
#
# The compiler, the C library and the platform layer are the PS5 payload SDK's
# (PS5_PAYLOAD_SDK names its root: the fork with libps5platform, see
# docs/PS5.md). This file adds what a title of this runtime needs on top of
# the SDK's own toolchain file:
#
#   - nothing is linked while configuring: a title's link is a recipe of its
#     own (tools/ps5/link-title.sh: the Vulkan driver whole, the heap and
#     thread wraps, the conversion to the console's executable format), so a
#     compiler check that links a program would say nothing true;
#   - PS3RECOMP_CONSOLE, which the runtime's CMakeLists selects its console
#     paths on.

if(NOT DEFINED ENV{PS5_PAYLOAD_SDK} OR NOT EXISTS "$ENV{PS5_PAYLOAD_SDK}/toolchain/prospero.cmake")
    message(FATAL_ERROR "PS5_PAYLOAD_SDK must name the PS5 payload SDK "
        "(the directory holding toolchain/prospero.cmake)")
endif()
include("$ENV{PS5_PAYLOAD_SDK}/toolchain/prospero.cmake")

set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_VERBOSE_MAKEFILE OFF CACHE BOOL "" FORCE)
set(PS3RECOMP_CONSOLE ps5 CACHE STRING "Build for a games console" FORCE)

# What the port's dependencies were built into for the console (glslang,
# zlib: tools/ps5/build-deps.sh), beside the SDK's own sysroot.
if(DEFINED ENV{PS5_DEPS})
    list(APPEND CMAKE_FIND_ROOT_PATH "$ENV{PS5_DEPS}")
    list(APPEND CMAKE_PREFIX_PATH "$ENV{PS5_DEPS}")
endif()
