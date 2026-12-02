# ps3recomp - the runtime's own PlayStation 4 titles (tools/ps4/build-titles.sh).
#
#   selftest       the console self-test (tests/console_selftest/selftest.c):
#                  what to run first on a console. RCMP00001
#   selftest_big   the same with its code padded to PS4_BIG_CODE_MB (300): does
#                  an executable the size of a recompiled game load? RCMP00002
#   rsx_replay     the replay tool (runtime/host/rsx_replay.c): captured RSX
#                  frame streams through the Vulkan engine. RCMP00003
#
# Configure with cmake/toolchains/ps4.cmake; <target>_pkg makes the package.
cmake_minimum_required(VERSION 3.20)
project(ps3recomp_ps4_titles C CXX ASM)

if(NOT PS3RECOMP_CONSOLE STREQUAL "ps4")
    message(FATAL_ERROR "configure with -DCMAKE_TOOLCHAIN_FILE=<ps3recomp>/cmake/toolchains/ps4.cmake")
endif()
set(PS4_KIT_NETFS OFF CACHE BOOL "the kit's SMB/NFS file layer (needs libsmb2 and libnfs)")
include($ENV{PS4_KIT}/ps4-kit.cmake)

get_filename_component(PS3RECOMP_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
if(NOT PS3RECOMP_VULKAN_INCLUDE_DIR)
    set(PS3RECOMP_VULKAN_INCLUDE_DIR "${PS4_MESA_SRC}/include" CACHE PATH "the Vulkan headers RADV was built with")
endif()
add_subdirectory(${PS3RECOMP_ROOT} runtime)
include(${PS3RECOMP_ROOT}/tools/ps4/title/ps4-title.cmake)

set(PS4_BIG_CODE_MB 300 CACHE STRING "MiB of code in selftest_big")
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(_selftest_includes ${PS3RECOMP_ROOT}/runtime/platform ${PS3RECOMP_ROOT}/include ${PS3RECOMP_VULKAN_INCLUDE_DIR})

add_executable(selftest ${PS3RECOMP_ROOT}/tests/console_selftest/selftest.c)
target_include_directories(selftest PRIVATE ${_selftest_includes})
ps3recomp_ps4_title(selftest TITLE_ID RCMP00001 NAME "ps3recomp self-test" DATA_NAME selftest)

add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/bigcode.S
    COMMAND ${Python3_EXECUTABLE} -I ${PS3RECOMP_ROOT}/tests/console_selftest/bigcode.py
            ${PS4_BIG_CODE_MB} ${CMAKE_CURRENT_BINARY_DIR}/bigcode.S
    DEPENDS ${PS3RECOMP_ROOT}/tests/console_selftest/bigcode.py
    VERBATIM)
add_executable(selftest_big ${PS3RECOMP_ROOT}/tests/console_selftest/selftest.c
               ${CMAKE_CURRENT_BINARY_DIR}/bigcode.S)
target_compile_definitions(selftest_big PRIVATE SELFTEST_BIG_CODE=1)
target_include_directories(selftest_big PRIVATE ${_selftest_includes})
ps3recomp_ps4_title(selftest_big TITLE_ID RCMP00002 NAME "ps3recomp self-test (large)" DATA_NAME selftest
                    BIG_IMAGE)

add_executable(rsx_replay ${PS3RECOMP_ROOT}/runtime/host/rsx_replay.c
               ${PS3RECOMP_ROOT}/runtime/host/host_stubs.c)
target_include_directories(rsx_replay PRIVATE
    ${PS3RECOMP_ROOT}/include ${PS3RECOMP_ROOT}/libs/video ${PS3RECOMP_ROOT}/runtime/platform)
ps3recomp_ps4_title(rsx_replay TITLE_ID RCMP00003 NAME "ps3recomp RSX replay" DATA_NAME rsx_replay)
