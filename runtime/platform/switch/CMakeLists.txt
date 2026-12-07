# Nintendo Switch homebrew (devkitPro: devkitA64 + libnx), added by the root
# CMakeLists.txt when PS3RECOMP_CONSOLE is "switch"
# (cmake/toolchains/switch.cmake sets it):
#
#   cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/switch.cmake ...
#
# The console's side of runtime/platform/host_console.h is the C files of
# this folder, which the root's glob picks up on every platform and which
# compile to nothing off the Switch. What is here is the rest: the headers
# newlib does not have (include/), the assembly, the link options, how a
# program is packaged, and the test titles.
set(_sw "${CMAKE_CURRENT_SOURCE_DIR}")
set(_root "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
set(PS3RECOMP_SWITCH_DIR "${_sw}" CACHE INTERNAL "runtime/platform/switch")

# The headers newlib and libnx lack, ahead of the system's.
target_include_directories(ps3recomp_runtime BEFORE PUBLIC "${_sw}/include")

# cellFiber on the hand-written AArch64 switch: host_fiber_aarch64.c is plain
# C over mmap and pthreads, and switch_fiber.S is its register switch in the
# ELF spelling (host_fiber_aarch64.S is Apple's). switch_fault.S is the
# exception entry. (The root enables ASM: the target is its directory's.)
target_sources(ps3recomp_runtime PRIVATE
    "${_root}/runtime/platform/host_fiber_aarch64.c"
    "${_sw}/switch_fiber.S"
    "${_sw}/switch_fault.S")
target_compile_definitions(ps3recomp_runtime PRIVATE PS3RECOMP_FIBER_HOST_AARCH64=1)

# Threads go through wrappers (switch_thread.c): libnx takes a thread's whole
# stack from the heap at once and has no detached threads. The wrappers are
# link-time so that C++'s std::thread is covered as well.
target_link_options(ps3recomp_runtime INTERFACE
    "LINKER:--wrap=pthread_create"
    "LINKER:--wrap=pthread_join"
    "LINKER:--wrap=pthread_detach"
    "LINKER:--wrap=pthread_attr_setstacksize"
    # a program that breaks says where from first (switch_host.c)
    "LINKER:--wrap=svcBreak"
    # newlib's answers nothing; the file systems keep no modes (switch_posix.c)
    "LINKER:--wrap=pathconf"
    "LINKER:--wrap=chmod"
    "LINKER:--wrap=fchmod")

message(STATUS "  Switch:       libnx behind the console layer (runtime/platform/switch)")

# The Vulkan driver: Mesa's NVK built for the Switch, a static library that a
# title links into itself (PS3RECOMP_SWITCH_VULKAN_LIB names libvulkan.a; its
# headers are PS3RECOMP_VULKAN_INCLUDE_DIR). switch_display.c finds its entry
# point when it is there. PS3RECOMP_SWITCH_VULKAN_DEPS are the libraries that
# build of the driver wants beside it (z; expat and zstd for a current Mesa).
set(PS3RECOMP_SWITCH_VULKAN_LIB "" CACHE FILEPATH "libvulkan.a of a Mesa NVK build for the Switch")
set(PS3RECOMP_SWITCH_VULKAN_DEPS "z" CACHE STRING "Libraries the Vulkan driver is linked with")
if(PS3RECOMP_SWITCH_VULKAN_LIB)
    if(NOT EXISTS "${PS3RECOMP_SWITCH_VULKAN_LIB}")
        message(FATAL_ERROR "PS3RECOMP_SWITCH_VULKAN_LIB: no file ${PS3RECOMP_SWITCH_VULKAN_LIB}")
    endif()
    target_link_libraries(ps3recomp_runtime INTERFACE
        "-Wl,--undefined=vk_icdGetInstanceProcAddr"
        "-Wl,--start-group" "${PS3RECOMP_SWITCH_VULKAN_LIB}" ${PS3RECOMP_SWITCH_VULKAN_DEPS} "-Wl,--end-group")
    message(STATUS "  Switch:       Vulkan driver ${PS3RECOMP_SWITCH_VULKAN_LIB}")
else()
    message(STATUS "  Switch:       no Vulkan driver (PS3RECOMP_SWITCH_VULKAN_LIB): titles have no display")
endif()

# ---------------------------------------------------------------------------
# Programs
# ---------------------------------------------------------------------------
# ps3_switch_program(<executable target> NAME <short name> TITLE_ID <0x...>
#                    [MAIN_SOURCE <file with the program's main()>]
#                    [HEAP_MB <n>] [ARG1 <default argument>]
#                    [MAIN_STACK <0x...>] [SYSTEM_RESOURCE <0x...>])
#
# HEAP_MB is the title's heap (256): malloc's memory, the threads' stacks
# included. The rest of the process's memory is what guest memory is
# committed from.
#
# Packages an executable as an installed title's program files: <target>.nsp
# is a PFS0 holding the NSO ("main") and its NPDM, whose permissions are
# npdm.json.in's -- every system call, a 39-bit address space, and the system
# resource size the commits of guest memory need (switch_host.c). An emulator
# loads the .nsp as it is; a console wants it wrapped into an installable
# title, or laid out as an Atmosphere override.
#
# With MAIN_SOURCE the program is one of this tree's command-line programs:
# its main() is renamed and tests/switch_host_main.c becomes the title's,
# which gives it arguments, an environment and a log in sdmc:/switch/<name>/.
function(ps3_switch_program target)
    cmake_parse_arguments(P "" "NAME;TITLE_ID;MAIN_SOURCE;HEAP_MB;ARG1;MAIN_STACK;SYSTEM_RESOURCE" "" ${ARGN})
    if(NOT P_NAME OR NOT P_TITLE_ID)
        message(FATAL_ERROR "ps3_switch_program(${target}): NAME and TITLE_ID are required")
    endif()
    if(NOT P_MAIN_STACK)
        set(P_MAIN_STACK "0x200000")
    endif()
    if(NOT P_SYSTEM_RESOURCE)
        set(P_SYSTEM_RESOURCE "0x04000000")
    endif()
    # (the definitions are per target: the same files go into several programs)
    target_sources(${target} PRIVATE "${PS3RECOMP_SWITCH_DIR}/tests/switch_heap.c")
    if(P_HEAP_MB)
        target_compile_definitions(${target} PRIVATE "PS3_SWITCH_HEAP_MB=${P_HEAP_MB}")
    endif()
    if(P_MAIN_SOURCE)
        set_property(SOURCE "${P_MAIN_SOURCE}" APPEND PROPERTY
                     COMPILE_DEFINITIONS main=ps3_switch_program_main)
        target_sources(${target} PRIVATE "${PS3RECOMP_SWITCH_DIR}/tests/switch_host_main.c")
        target_compile_definitions(${target} PRIVATE "PS3_SWITCH_NAME=\"${P_NAME}\"")
        if(P_ARG1)
            target_compile_definitions(${target} PRIVATE "PS3_SWITCH_ARG1=\"${P_ARG1}\"")
        endif()
    endif()
    set(PS3_SWITCH_NPDM_NAME "${P_NAME}")
    set(PS3_SWITCH_TITLE_ID "${P_TITLE_ID}")
    set(PS3_SWITCH_MAIN_STACK "${P_MAIN_STACK}")
    set(PS3_SWITCH_SYSTEM_RESOURCE "${P_SYSTEM_RESOURCE}")
    configure_file("${PS3RECOMP_SWITCH_DIR}/npdm.json.in"
                   "${CMAKE_CURRENT_BINARY_DIR}/${target}.npdm.json" @ONLY)
    nx_create_exefs(${target} CONFIG "${CMAKE_CURRENT_BINARY_DIR}/${target}.npdm.json")
endfunction()

# The boot smoke title (runtime/ppu/tests/smoke; the root CMakeLists.txt has
# it for the desktops, which this mirrors): the loader, the NID bridge, the
# lv2 syscalls, a guest thread, the frame clock and three frames through the
# null backend, with the guest deciding the exit status. It reads smoke.elf
# from sdmc:/switch/boot_smoke/, which the build leaves in smoke/smoke.elf.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    set(_smoke "${CMAKE_CURRENT_BINARY_DIR}/smoke")
    add_custom_command(
        OUTPUT "${_smoke}/smoke.elf" "${_smoke}/ppu_recomp.h"
        COMMAND "${Python3_EXECUTABLE}" "${_root}/tools/make_smoke_elf.py"
                --out "${_smoke}/smoke.elf" --header "${_smoke}/ppu_recomp.h"
        DEPENDS "${_root}/tools/make_smoke_elf.py" "${_root}/tools/ppu_lifter.py"
        COMMENT "Generating the smoke title's image and ppu_recomp.h")
    add_custom_command(
        OUTPUT "${_smoke}/ppu_hle_nids.cpp"
        COMMAND "${Python3_EXECUTABLE}" "${_root}/tools/gen_hle_nids.py"
                --out "${_smoke}/ppu_hle_nids.cpp" --all
        DEPENDS "${_root}/tools/gen_hle_nids.py" "${_root}/tools/nid_database.py"
        COMMENT "Generating the HLE NID -> handler table")
    add_executable(ps3recomp_boot_smoke EXCLUDE_FROM_ALL
        "${_root}/runtime/ppu/tests/boot_main.cpp"
        "${_root}/runtime/ppu/tests/smoke/smoke_recomp.c"
        "${_root}/runtime/ppu/ppu_loader.cpp"
        "${_root}/runtime/ppu/ppu_hle.cpp"
        "${_root}/runtime/ppu/ppu_fs.cpp"
        "${_root}/runtime/ppu/ppu_sysprx.cpp"
        "${_smoke}/ppu_hle_nids.cpp"
        "${_smoke}/ppu_recomp.h")
    target_include_directories(ps3recomp_boot_smoke PRIVATE
        "${_smoke}"
        "${_root}/include"
        "${_root}/runtime/ppu"
        "${_root}/runtime/spu"
        "${_root}/runtime/memory"
        "${_root}/runtime/syscalls"
        "${_root}/runtime/platform"
        "${_root}/libs/video")
    target_link_libraries(ps3recomp_boot_smoke PRIVATE ps3recomp_runtime)
    set_target_properties(ps3recomp_boot_smoke PROPERTIES LINKER_LANGUAGE CXX)
    ps3_switch_program(ps3recomp_boot_smoke NAME boot_smoke TITLE_ID 0x0100D0D300010000
        MAIN_SOURCE "${_root}/runtime/ppu/tests/boot_main.cpp"
        ARG1 "smoke.elf")
    message(STATUS "  Switch:       ps3recomp_boot_smoke_nsp + smoke/smoke.elf")
endif()

# The console self-test (tests/console_selftest) as a title: what the runtime
# needs of a console, through the runtime's own doors. It is compiled against
# the Vulkan headers whether or not a driver is linked (its display test says
# when there is none). selftest.env in sdmc:/switch/selftest/ carries its
# switches: SELFTEST_NO_FAULTS=1 where faults are not handed back.
if(PS3RECOMP_VULKAN_INCLUDE_DIR AND EXISTS "${PS3RECOMP_VULKAN_INCLUDE_DIR}/vulkan/vulkan.h")
    add_executable(console_selftest EXCLUDE_FROM_ALL "${_root}/tests/console_selftest/selftest.c")
    target_include_directories(console_selftest PRIVATE
        "${_root}/runtime/platform" "${PS3RECOMP_VULKAN_INCLUDE_DIR}")
    target_link_libraries(console_selftest PRIVATE ps3recomp_runtime)
    set_target_properties(console_selftest PROPERTIES LINKER_LANGUAGE CXX)
    ps3_switch_program(console_selftest NAME selftest TITLE_ID 0x0100D0D300020000 HEAP_MB 768)
    message(STATUS "  Switch:       console_selftest_nsp")
endif()

# The frame replay (runtime/host/rsx_replay.c, its console form) as a title:
# a capture played back through the draw engine and the driver, its
# presented frames written beside it. In sdmc:/switch/rsx_replay/,
# rsx_replay.args is its command line ("<capture> --out <prefix> --every
# 10") and rsx_replay.env its environment. The main thread translates the
# capture's shaders (glslang recurses deeply), and the driver's memory is the
# heap's.
if(PS3RECOMP_CONSOLE_VULKAN AND ZLIB_FOUND)
    add_executable(rsx_replay EXCLUDE_FROM_ALL
        "${_root}/runtime/host/rsx_replay.c"
        "${_root}/runtime/host/host_stubs.c")
    target_include_directories(rsx_replay PRIVATE "${_root}/libs/video" "${_root}/include")
    target_link_libraries(rsx_replay PRIVATE ps3recomp_runtime)
    set_target_properties(rsx_replay PROPERTIES LINKER_LANGUAGE CXX)
    ps3_switch_program(rsx_replay NAME rsx_replay TITLE_ID 0x0100D0D300030000
        HEAP_MB 1536 MAIN_STACK 0x2000000)
    message(STATUS "  Switch:       rsx_replay_nsp")
endif()

# The driver probe (tests/console_vkprobe): the copies and shader reads the
# draw engine depends on, each a check with a known answer. Its exit status
# is the number that failed.
if(PS3RECOMP_CONSOLE_VULKAN)
    add_executable(console_vkprobe EXCLUDE_FROM_ALL "${_root}/tests/console_vkprobe/vkprobe.c")
    target_include_directories(console_vkprobe PRIVATE
        "${_root}/runtime/platform" "${_root}/libs/video" "${_root}/include" "${PS3RECOMP_VULKAN_INCLUDE_DIR}")
    target_link_libraries(console_vkprobe PRIVATE ps3recomp_runtime)
    set_target_properties(console_vkprobe PROPERTIES LINKER_LANGUAGE CXX)
    ps3_switch_program(console_vkprobe NAME vkprobe TITLE_ID 0x0100D0D300040000
        MAIN_SOURCE "${_root}/tests/console_vkprobe/vkprobe.c"
        HEAP_MB 768 MAIN_STACK 0x800000)
    message(STATUS "  Switch:       console_vkprobe_nsp")
endif()
