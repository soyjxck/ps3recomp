# ps3recomp - CMake toolchain for Nintendo Switch homebrew.
#
#   cmake -S . -B build-switch -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/switch.cmake ...
#
# The compiler, the C library and the platform library are devkitPro's
# (devkitA64, newlib, libnx; DEVKITPRO names its root, /opt/devkitpro as
# installed). This file adds to devkitPro's own toolchain file what a title of
# this runtime needs:
#
#   - PS3RECOMP_CONSOLE, which the runtime's CMakeLists selects its console
#     paths on (runtime/platform/host_console.h; the Switch's side of it is
#     runtime/platform/switch);
#   - where the port's dependencies were built for the console (SWITCH_DEPS:
#     glslang and the Vulkan driver, tools/switch/build-deps.sh).

if(NOT DEFINED ENV{DEVKITPRO} OR NOT EXISTS "$ENV{DEVKITPRO}/cmake/Switch.cmake")
    message(FATAL_ERROR "DEVKITPRO must name devkitPro's root "
        "(the directory holding cmake/Switch.cmake; source /etc/profile.d/devkit-env.sh)")
endif()
include("$ENV{DEVKITPRO}/cmake/Switch.cmake")

set(PS3RECOMP_CONSOLE switch CACHE STRING "Build for a games console" FORCE)

if(DEFINED ENV{SWITCH_DEPS})
    list(APPEND CMAKE_FIND_ROOT_PATH "$ENV{SWITCH_DEPS}")
    list(APPEND CMAKE_PREFIX_PATH "$ENV{SWITCH_DEPS}")
endif()
