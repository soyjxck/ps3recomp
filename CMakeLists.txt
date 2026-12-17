cmake_minimum_required(VERSION 3.20)
# Keep in step with the changelog in README.md. This sat at 0.3.0 until August
# 2026 while the project shipped 0.6.x through 0.8.0, so every build printed
# "ps3recomp runtime v0.3.0" and was believed. v0.9.0 is the first TAGGED one.
project(ps3recomp_runtime
    VERSION 0.20.0
    LANGUAGES C CXX
    DESCRIPTION "ps3recomp - Static recompilation runtime for PS3 games"
)

# ---------------------------------------------------------------------------
# Standards
# ---------------------------------------------------------------------------
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(PS3RECOMP_BUILD_TESTS "Build unit tests" OFF)

# A games console as the host (runtime/platform/host_console.h): memory that is
# reserved and committed by hand, one display instead of a window, the
# console's own pad and sound. "ps5" is a homebrew title built with the PS5
# payload SDK (cmake/toolchains/ps5.cmake sets it); "ps4" is one built with
# ps4-kit on OpenOrbis (cmake/toolchains/ps4.cmake); "switch" is Nintendo
# Switch homebrew built with devkitPro (cmake/toolchains/switch.cmake);
# "hosttest" is a console's rules on a Linux desktop (runtime/platform/hosttest:
# the same code paths where there is a debugger, a headless surface for a
# display); empty is a desktop.
set(PS3RECOMP_CONSOLE "" CACHE STRING "Build for a games console: ps5, ps4, switch, hosttest, or empty for a desktop")
set_property(CACHE PS3RECOMP_CONSOLE PROPERTY STRINGS "" ps5 ps4 switch hosttest)
if(PS3RECOMP_CONSOLE AND NOT PS3RECOMP_CONSOLE MATCHES "^(ps5|ps4|switch|hosttest)$")
    message(FATAL_ERROR "Unknown PS3RECOMP_CONSOLE: ${PS3RECOMP_CONSOLE} (expected ps5, ps4, switch or hosttest)")
endif()
if(PS3RECOMP_CONSOLE STREQUAL "hosttest" AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "PS3RECOMP_CONSOLE=hosttest is a Linux build")
endif()
# The draw engine on the console's display wants the driver's headers and
# glslang built for the console. OFF builds the runtime without it (the
# engine's entry points then say so): the headless tests of a new console.
option(PS3RECOMP_CONSOLE_VULKAN "A console build has the Vulkan draw engine" ON)

# cellFiber switches host contexts with Windows fibers on Windows and the
# ucontext routines everywhere else. AArch64 has a third option: a
# hand-written register switch that skips swapcontext's signal-mask work, and
# unlike ucontext it exists in every Apple process. Opt-in on Apple arm64 and
# Linux arm64; on Android, whose C library has no makecontext/swapcontext, it
# is the default. host_fiber_aarch64.S is AAPCS64 only, as Mach-O or ELF.
set(_ps3_fiber_arm64 OFF)
if(APPLE AND (CMAKE_OSX_ARCHITECTURES STREQUAL "arm64" OR
   (NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")))
    set(_ps3_fiber_arm64 ON)
elseif((ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "Linux") AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
    set(_ps3_fiber_arm64 ON)
endif()
if(ANDROID)
    set(_ps3_fiber_default "aarch64")
else()
    set(_ps3_fiber_default "ucontext")
endif()
set(PS3RECOMP_FIBER_BACKEND "${_ps3_fiber_default}" CACHE STRING
    "cellFiber host context switch: ucontext (default; not on Android) or aarch64 (arm64)")
set_property(CACHE PS3RECOMP_FIBER_BACKEND PROPERTY STRINGS ucontext aarch64)
if(PS3RECOMP_FIBER_BACKEND STREQUAL "aarch64")
    if(NOT _ps3_fiber_arm64)
        message(FATAL_ERROR
            "PS3RECOMP_FIBER_BACKEND=aarch64 requires a single-arch arm64 build "
            "(Apple: -DCMAKE_OSX_ARCHITECTURES=arm64; Linux or Android on aarch64): "
            "host_fiber_aarch64.S is AAPCS64 only, and a universal binary would need a second one.")
    endif()
    enable_language(ASM)
elseif(NOT PS3RECOMP_FIBER_BACKEND STREQUAL "ucontext")
    message(FATAL_ERROR "Unknown PS3RECOMP_FIBER_BACKEND: ${PS3RECOMP_FIBER_BACKEND} "
        "(expected ucontext or aarch64)")
endif()

# ---------------------------------------------------------------------------
# Collect source files
# ---------------------------------------------------------------------------

# HLE library sources
file(GLOB_RECURSE HLE_SOURCES
    "libs/system/*.c"
    "libs/filesystem/*.c"
    "libs/input/*.c"
    "libs/audio/*.c"
    "libs/video/*.c"
    "libs/network/*.c"
    "libs/spurs/*.c"
    "libs/sync/*.c"
    "libs/codec/*.c"
    "libs/font/*.c"
    "libs/misc/*.c"
    "libs/hardware/*.c"
    "runtime/diag/*.c"      # yz_frontier_trace, used by the live draw engine
)
# Exclude test harnesses (e.g. libs/video/tests/*): they define their own main().
list(FILTER HLE_SOURCES EXCLUDE REGEX "/tests/")

# The dynamic-resolution controller (libs/video/rsx_dynres.c: RSX_DYNRES, the
# scale the Vulkan engine's eng_read_scale takes). The glob above takes it on a
# configure; naming it here too is what a build tree made before the file
# existed sees, and CMake reduces the two to the one object either way.
list(APPEND HLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_dynres.c")

# The AArch64 switch is two files that only make sense together: the assembly
# implements the ABI, the C file maps stacks and states onto it.
if(PS3RECOMP_FIBER_BACKEND STREQUAL "aarch64")
    list(APPEND HLE_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/platform/host_fiber_aarch64.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/platform/host_fiber_aarch64.S")
endif()

# The Vulkan RSX backend is opt-in. It loads libvulkan at run time, so
# building needs only the Vulkan headers -- no target-architecture libvulkan,
# which keeps cross-compiling simple. It shares the HLSL -> SPIR-V translator
# and its binding plan (libs/video/rsx_shader_spirv.*) with the draw-engine
# Vulkan engine (libs/video/rsx_vulkan_engine.c), which is listed below for
# every build; nothing is added twice here.
option(PS3RECOMP_RSX_VULKAN "Build the Vulkan RSX backend (Linux; opt-in on Windows)" OFF)
list(FILTER HLE_SOURCES EXCLUDE REGEX "rsx_vulkan_backend\\.c$")
if(PS3RECOMP_RSX_VULKAN)
    # Windows: a Win32 window and vulkan-1.dll loaded at run time. The D3D12
    # backend is still built and stays the Windows default; a port selects
    # Vulkan by calling rsx_vulkan_backend_init.
    if(APPLE)
        message(FATAL_ERROR "PS3RECOMP_RSX_VULKAN is not available on macOS")
    endif()
    # VULKAN_SDK: the LunarG SDK on Windows sets it (Include/vulkan/vulkan.h).
    find_path(PS3RECOMP_VULKAN_INCLUDE_DIR vulkan/vulkan.h
        HINTS "$ENV{VULKAN_SDK}/Include" "$ENV{VULKAN_SDK}/include")
    if(NOT PS3RECOMP_VULKAN_INCLUDE_DIR)
        message(FATAL_ERROR "Vulkan headers not found. Debian/Ubuntu: "
            "libvulkan-dev, Fedora: vulkan-headers -- or pass "
            "-DPS3RECOMP_VULKAN_INCLUDE_DIR=<dir containing vulkan/vulkan.h>")
    endif()
    list(APPEND HLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_vulkan_backend.c")
endif()

# The Metal backend is Objective-C and Apple-only, so it is added explicitly
# rather than globbed. It needs no platform #ifdef of its own as a result.
if(APPLE)
    enable_language(OBJC)
    list(APPEND HLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_metal_backend.m")
endif()
# The HLSL -> MSL translator is C++ (it drives glslang's C++ API) and compiles
# to a stub wherever the shader tools are absent, so it is part of the
# library everywhere. See the "Guest shaders on Metal" section below.
list(APPEND HLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_shader_msl.cpp")
# HLSL -> SPIR-V for the Vulkan backend; a stub without glslang. See "Vulkan"
# below.
list(APPEND HLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_shader_spirv.cpp")
# The vendors' temporal upscalers for the Direct3D 12 engine (FSR, XeSS, DLSS:
# libs/video/rsx_upscalers.h); empty off Windows. See "Upscalers" below.
list(APPEND HLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_upscalers_d3d12.cpp")
# NVIDIA Streamline for it: DLSS Frame Generation and Reflex (rsx_upscalers.h); a stub
# without its headers. See "Upscalers" below.
list(APPEND HLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_streamline_d3d12.cpp")
# This fork holds no ATRAC3plus decoder. cellAtrac parses the file and keeps its bookkeeping, and calls the
# decoder through third_party/at3_stub/at3_bridge.h; the stub beside it fails every open, so a title that
# calls cellAtrac sees an ATRAC error.
list(APPEND HLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/third_party/at3_stub/at3_stub.c")

# Runtime core (syscalls, PPU, SPU, memory)
file(GLOB_RECURSE RUNTIME_SOURCES
    "runtime/*.c"
    "runtime/*.cpp"
)
# Exclude:
#  - test harnesses (runtime/*/tests/*): they have their own main() and #include
#    per-game generated headers (spu_recomp.h) that a plain library build lacks.
#  - the PPU boot scaffold (runtime/ppu/, runtime/host/): these are compiled
#    per-game against the lifter-generated ppu_recomp.h (and the game's RSX/D3D12
#    backend), not as part of the game-agnostic runtime library. See
#    docs/PPU_RECOMP.md.
#  - spu_dispatch_mt.c: the musttail SPU indirect-branch fast path. It uses
#    __attribute__((musttail)), which MSVC cannot parse, and it must be compiled
#    *inside the game build* by clang so the tail call is guaranteed -- a plain
#    call leaks one resolver frame per guest loop iteration. A port adds it to
#    its own target; see templates/project/CMakeLists.txt.
list(FILTER RUNTIME_SOURCES EXCLUDE REGEX "/tests/|/runtime/ppu/|/runtime/host/|/spu_dispatch_mt\.c$")
# Selected as a pair with its assembly above, never globbed: the .c alone has
# no ps3_host_ctx_switch to link against.
list(FILTER RUNTIME_SOURCES EXCLUDE REGEX "/host_fiber_aarch64\\.c$")
# runtime/memory/vm_watch.c is the opt-in page write watch (vm_watch_enable,
# PS3RECOMP_VM_WRITE_WATCH=1). Nothing in the runtime calls it and its hooks
# (vm_watch_hooks.h) are inert without it. It defines vm_watch_stats, and so
# does runtime/platform/vm_watch.c -- the texture write-watch the draw
# engines arm -- with another signature: one archive cannot hold both. Its
# tests below compile it themselves.
list(FILTER RUNTIME_SOURCES EXCLUDE REGEX "/runtime/memory/vm_watch\\.c$")

# ---------------------------------------------------------------------------
# Static library
# ---------------------------------------------------------------------------
add_library(ps3recomp_runtime STATIC
    ${HLE_SOURCES}
    ${RUNTIME_SOURCES}
)
# AMD FSR 3.1 for the Vulkan engine (RSX_UPSCALE=fsr3; libs/video/rsx_vulkan_fsr3.cpp):
# the FidelityFX SDK 1.1.4's upscaler and its Vulkan backend (third_party/fidelityfx_vk,
# MIT), compiled in wherever the engine is -- no DLL, no Vulkan loader -- with its
# shaders as SPIR-V made ahead of time (third_party/fidelityfx_vk/gen_ffx_shaders.py).
# The SDK's own sources are built as they are, with ffx_compat.h forced in front of
# them. Called by each block below that builds the engine, with the directory of the
# Vulkan headers it uses. PS3RECOMP_VK_FSR3=OFF leaves it out: RSX_UPSCALE=fsr3 is the
# engine's own accumulation then.
option(PS3RECOMP_VK_FSR3 "Build AMD FSR 3.1 into the Vulkan engine (RSX_UPSCALE=fsr3)" ON)
function(ps3recomp_vk_fsr3 vk_include)
    get_property(_done GLOBAL PROPERTY PS3RECOMP_VK_FSR3_ADDED)
    if(NOT PS3RECOMP_VK_FSR3 OR _done)
        return()
    endif()
    set_property(GLOBAL PROPERTY PS3RECOMP_VK_FSR3_ADDED ON)
    set(_x "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fidelityfx_vk")
    set(_sdk
        "${_x}/sdk/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp"
        "${_x}/sdk/src/backends/vk/ffx_vk.cpp"
        "${_x}/sdk/src/shared/ffx_assert.cpp"
        "${_x}/sdk/src/shared/ffx_message.cpp"
        "${_x}/sdk/src/shared/ffx_object_management.cpp"
        "${_x}/sdk/src/shared/ffx_breadcrumbs_list.cpp")
    set(_glue "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_vulkan_fsr3.cpp")
    target_sources(ps3recomp_runtime PRIVATE ${_sdk} ${_glue})
    set(_inc "${_x}/sdk/include" "${_x}/sdk/src/backends/shared" "${_x}/sdk/src/shared" "${_x}/spirv" "${_x}")
    # Not a folder the compiler searches already: on Linux the Vulkan headers'
    # folder is /usr/include, which as -isystem breaks libstdc++'s
    # #include_next <math.h> (cmath: math.h not found).
    if(vk_include AND NOT vk_include IN_LIST CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES)
        list(APPEND _inc "${vk_include}")
    endif()
    set_property(SOURCE ${_sdk} ${_glue} APPEND PROPERTY INCLUDE_DIRECTORIES ${_inc})
    if(MSVC OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        set_property(SOURCE ${_sdk} APPEND PROPERTY COMPILE_OPTIONS "/FI${_x}/ffx_compat.h" /w)
    else()
        set_property(SOURCE ${_sdk} APPEND PROPERTY COMPILE_OPTIONS -include "${_x}/ffx_compat.h" -w)
        # (the SDK's headers, in the one file of ours that includes them)
        set_property(SOURCE ${_glue} APPEND PROPERTY COMPILE_OPTIONS
            -Wno-missing-braces -Wno-unknown-pragmas -Wno-missing-field-initializers)
    endif()
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_vulkan_engine.c"
                 APPEND PROPERTY COMPILE_DEFINITIONS PS3RECOMP_VK_FSR3=1)
    # PUBLIC: a port's settings offer it
    target_compile_definitions(ps3recomp_runtime PUBLIC PS3RECOMP_VK_FSR3=1)
    message(STATUS "  Vulkan:       AMD FSR 3.1 built in (third_party/fidelityfx_vk)")
endfunction()

# cellFiber picks its host context path on this; nothing else reads it.
if(PS3RECOMP_FIBER_BACKEND STREQUAL "aarch64")
    target_compile_definitions(ps3recomp_runtime PRIVATE PS3RECOMP_FIBER_HOST_AARCH64=1)
endif()

target_include_directories(ps3recomp_runtime PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

# HLE modules include their own headers
target_include_directories(ps3recomp_runtime PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/system"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/filesystem"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/input"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/audio"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/network"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/spurs"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/sync"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/codec"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/font"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/misc"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/spu"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

# Platform-specific link libraries
if(WIN32)
    target_link_libraries(ps3recomp_runtime PRIVATE
        ws2_32      # Winsock for network modules
        ole32       # COM for WASAPI audio
        bcrypt      # BCryptGenRandom for SSL RNG
    )
endif()

# cellPad and cellAudio select their SDL backends unconditionally off Windows
# (see PAD_BACKEND_SDL / AUDIO_BACKEND_SDL), so SDL3 is required there --
# docs/BUILDING.md lists it as the Linux/macOS dependency. On Windows the pad
# reads XInput unless PS3RECOMP_PAD_SDL3 asks for SDL3 there too, for the pads
# XInput never sees (DualShock 4, DualSense, Switch Pro, ...); audio stays on
# WASAPI.
option(PS3RECOMP_PAD_SDL3 "Windows: read controllers through SDL3 instead of XInput" OFF)
if(PS3RECOMP_PAD_SDL2 AND NOT DEFINED PS3RECOMP_PAD_SDL3)
    message(FATAL_ERROR "PS3RECOMP_PAD_SDL2 is PS3RECOMP_PAD_SDL3 now: the pad backend is SDL3's.")
endif()
if(WIN32 AND PS3RECOMP_PAD_SDL3)
    target_compile_definitions(ps3recomp_runtime PRIVATE PS3RECOMP_PAD_USE_SDL3)
endif()
# Which SDL3 library the runtime links: the shared one (SDL3::SDL3, which is
# what a system's or vcpkg's package gives), or with PS3RECOMP_SDL3_STATIC=ON
# the static one (SDL3::SDL3-static: an SDL3 built with SDL_STATIC=ON, found
# through CMAKE_PREFIX_PATH), for a release that must not depend on the
# player's SDL3.
option(PS3RECOMP_SDL3_STATIC "Link SDL3 statically (SDL3::SDL3-static)" OFF)
if(PS3RECOMP_CONSOLE)
    # The console's own services (PAD_BACKEND_CONSOLE, AUDIO_BACKEND_CONSOLE):
    # no SDL. PUBLIC: a port selects its console paths on it.
    target_compile_definitions(ps3recomp_runtime PUBLIC PS3RECOMP_HOST_CONSOLE=1)
    # A pending tail call lives in the guest context, not in a thread-local: a
    # console's compiler may emulate thread-locals (the PlayStation 5's does),
    # and lifted code looks at this one after every call it makes.
    target_compile_definitions(ps3recomp_runtime PUBLIC PS3RECOMP_CTX_TRAMPOLINE=1)
    # Every pthread_create, the runtime's and a port's, through the console's
    # one (runtime/platform/console_threads.h says why).
    target_compile_options(ps3recomp_runtime PUBLIC
        "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/runtime/platform/console_threads.h")
    if(PS3RECOMP_CONSOLE STREQUAL "hosttest")
        # what selects runtime/platform/hosttest, which no compiler macro names
        target_compile_definitions(ps3recomp_runtime PUBLIC PS3RECOMP_CONSOLE_HOSTTEST=1)
        find_package(Threads REQUIRED)
        target_link_libraries(ps3recomp_runtime PUBLIC Threads::Threads ${CMAKE_DL_LIBS} m)
        if(NOT PS3RECOMP_VULKAN_INCLUDE_DIR)
            find_path(PS3RECOMP_VULKAN_INCLUDE_DIR vulkan/vulkan.h)
        endif()
    endif()
    message(STATUS "  Console:      ${PS3RECOMP_CONSOLE} (pad, sound and memory through runtime/platform/${PS3RECOMP_CONSOLE})")
elseif(NOT WIN32 OR PS3RECOMP_PAD_SDL3)
    # SDL's own package files (SDL3Config.cmake): every SDL3 installs them.
    find_package(SDL3 CONFIG QUIET)
    if(NOT SDL3_FOUND)
        message(FATAL_ERROR
            "SDL3 not found. It provides the cellPad and cellAudio backends on "
            "non-Windows hosts, and cellPad on Windows with PS3RECOMP_PAD_SDL3.\n"
            "  macOS:   brew install sdl3\n"
            "  Debian:  apt install libsdl3-dev (Debian 13 / Ubuntu 25.04 and newer; "
            "older ones: build SDL3 from source)\n"
            "  Windows: vcpkg install sdl3:x64-windows, or SDL's own "
            "SDL3-devel-<version>-VC.zip\n"
            "If SDL3 is installed in a non-standard prefix, pass "
            "-DCMAKE_PREFIX_PATH=<prefix> (or set SDL3_ROOT).")
    endif()
    if(PS3RECOMP_SDL3_STATIC)
        if(NOT TARGET SDL3::SDL3-static)
            message(FATAL_ERROR
                "PS3RECOMP_SDL3_STATIC=ON, but the SDL3 found (${SDL3_DIR}) has no static "
                "library (SDL3::SDL3-static): build SDL3 with -DSDL_STATIC=ON and point "
                "CMAKE_PREFIX_PATH at its prefix.")
        endif()
        set(PS3RECOMP_SDL3_TARGET SDL3::SDL3-static)
    else()
        # SDL3::SDL3 is the shared library when the package has one, else
        # its static one.
        set(PS3RECOMP_SDL3_TARGET SDL3::SDL3)
    endif()
    # The headers are <SDL3/SDL.h> under the target's include directory.
    target_link_libraries(ps3recomp_runtime PRIVATE ${PS3RECOMP_SDL3_TARGET})
    if(WIN32)
        message(STATUS "  SDL3:         ${SDL3_VERSION} (input backend)")
    elseif(PS3RECOMP_SDL3_STATIC)
        message(STATUS "  SDL3:         ${SDL3_VERSION}, static (input + audio backends enabled)")
    else()
        message(STATUS "  SDL3:         ${SDL3_VERSION} (input + audio backends enabled)")
    endif()
endif()

if(NOT WIN32 AND NOT PS3RECOMP_CONSOLE)   # a console title's link recipe brings its threads
    find_package(Threads REQUIRED)
    target_link_libraries(ps3recomp_runtime PRIVATE Threads::Threads)
endif()

# Frame capture (libs/video/rsx_capture.c) writes gzip and the replay
# harness reads it. Without zlib on the host (a bare Windows runner) the
# capture is compiled out and rsx_replay is not built; the game is unaffected.
find_package(ZLIB)
if(ZLIB_FOUND)
    target_link_libraries(ps3recomp_runtime PUBLIC ZLIB::ZLIB)
    target_compile_definitions(ps3recomp_runtime PUBLIC PS3RECOMP_HAVE_ZLIB=1)
else()
    message(STATUS "  zlib:         not found; frame capture/replay off")
endif()

# PS3RECOMP_DEBUG_INFO: debug records in the runtime's objects (clang-cl /Z7,
# -g elsewhere) so a host profiler or crash handler can name its functions.
# Codegen is unchanged; only the objects and the final PDB grow.
option(PS3RECOMP_DEBUG_INFO "Compile the runtime with debug info" OFF)
if(PS3RECOMP_DEBUG_INFO)
    if(MSVC)
        target_compile_options(ps3recomp_runtime PRIVATE /Z7)
    else()
        target_compile_options(ps3recomp_runtime PRIVATE -g)
    endif()
    message(STATUS "  Debug info:   on")
endif()

# Upscalers (libs/video/rsx_upscalers_d3d12.cpp, Windows). FSR and XeSS need
# nothing at build time: their API headers are in third_party/fidelityfx and
# third_party/xess, and their libraries are loaded at run time if they are
# beside the executable. DLSS is NVIDIA's NGX, whose SDK may not be kept in
# this repository: PS3RECOMP_DLSS_SDK=<a checkout of github.com/NVIDIA/DLSS>
# compiles the DLSS path against it and links its stub library; without it
# RSX_UPSCALE=dlss says the build has no DLSS and another upscaler is used.
set(PS3RECOMP_DLSS_SDK "" CACHE PATH "A checkout of the NVIDIA DLSS SDK (Windows): builds DLSS support")
if(WIN32 AND PS3RECOMP_DLSS_SDK AND EXISTS "${PS3RECOMP_DLSS_SDK}/include/nvsdk_ngx.h")
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_upscalers_d3d12.cpp"
                 APPEND PROPERTY COMPILE_DEFINITIONS PS3RECOMP_DLSS=1)
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_upscalers_d3d12.cpp"
                 APPEND PROPERTY INCLUDE_DIRECTORIES "${PS3RECOMP_DLSS_SDK}/include")
    # the stub for the dynamic C runtime (/MD), which is what this is built with
    target_link_libraries(ps3recomp_runtime PUBLIC
        "${PS3RECOMP_DLSS_SDK}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib")
    message(STATUS "  DLSS:         SDK at ${PS3RECOMP_DLSS_SDK}")
elseif(WIN32)
    message(STATUS "  DLSS:         not built (PS3RECOMP_DLSS_SDK is not set)")
endif()
# DLSS Frame Generation and Reflex: NVIDIA Streamline, whose headers are MIT but
# kept out of this repository with the rest of its SDK:
# PS3RECOMP_STREAMLINE_SDK=<the Streamline SDK, github.com/NVIDIA-RTX/Streamline>
# compiles libs/video/rsx_streamline_d3d12.cpp against its include folder.
# Nothing is linked: sl.interposer.dll is loaded at run time from beside the
# executable, its signature checked first.
set(PS3RECOMP_STREAMLINE_SDK "" CACHE PATH "The NVIDIA Streamline SDK (Windows): builds DLSS Frame Generation and Reflex")
if(WIN32 AND PS3RECOMP_STREAMLINE_SDK AND EXISTS "${PS3RECOMP_STREAMLINE_SDK}/include/sl.h")
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_streamline_d3d12.cpp"
                 APPEND PROPERTY COMPILE_DEFINITIONS PS3RECOMP_STREAMLINE=1)
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_streamline_d3d12.cpp"
                 APPEND PROPERTY INCLUDE_DIRECTORIES "${PS3RECOMP_STREAMLINE_SDK}/include")
    message(STATUS "  Streamline:   SDK at ${PS3RECOMP_STREAMLINE_SDK}")
elseif(WIN32)
    message(STATUS "  Streamline:   not built (PS3RECOMP_STREAMLINE_SDK is not set)")
endif()

if(APPLE)
    target_link_libraries(ps3recomp_runtime PUBLIC
        "-framework Metal"
        "-framework QuartzCore"
        "-framework Foundation"
        "-framework AppKit"
        "-framework ApplicationServices"
    )
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_metal_backend.m"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    message(STATUS "  Metal:        RSX backend enabled (rsx_metal_backend.m)")
endif()

if(PS3RECOMP_RSX_VULKAN)
    target_include_directories(ps3recomp_runtime PRIVATE "${PS3RECOMP_VULKAN_INCLUDE_DIR}")
    # PUBLIC: ps3recomp_host selects its backend on this definition.
    target_compile_definitions(ps3recomp_runtime PUBLIC PS3RECOMP_RSX_VULKAN)
    target_link_libraries(ps3recomp_runtime PUBLIC ${CMAKE_DL_LIBS})
    message(STATUS "  Vulkan:       RSX backend enabled (rsx_vulkan_backend.c, headers in ${PS3RECOMP_VULKAN_INCLUDE_DIR})")
endif()

# cellVdec decodes H.264 / MPEG-2 through FFmpeg when this is on. libavcodec
# is loaded at run time (dlopen / LoadLibrary), never linked, so building needs
# only the FFmpeg headers, and a binary run where FFmpeg is absent -- or with
# PS3RECOMP_FFMPEG=0 -- keeps the callback-only decoders. FFmpeg stays a
# separate, user-supplied LGPL library. See libs/codec/ffmpeg_runtime.h.
option(PS3RECOMP_FFMPEG_RUNTIME "Decode media through FFmpeg loaded at run time (needs the FFmpeg headers)" OFF)
if(PS3RECOMP_FFMPEG_RUNTIME)
    find_path(PS3RECOMP_FFMPEG_INCLUDE_DIR libavcodec/avcodec.h)
    if(NOT PS3RECOMP_FFMPEG_INCLUDE_DIR)
        message(FATAL_ERROR "FFmpeg headers not found. Debian/Ubuntu: "
            "libavcodec-dev, Fedora: ffmpeg-free-devel, MSYS2: mingw-w64-x86_64-ffmpeg "
            "-- or pass -DPS3RECOMP_FFMPEG_INCLUDE_DIR=<dir containing libavcodec/avcodec.h>")
    endif()
    target_include_directories(ps3recomp_runtime PRIVATE "${PS3RECOMP_FFMPEG_INCLUDE_DIR}")
    target_compile_definitions(ps3recomp_runtime PRIVATE PS3RECOMP_FFMPEG_RUNTIME)
    target_link_libraries(ps3recomp_runtime PUBLIC ${CMAKE_DL_LIBS})
    message(STATUS "  FFmpeg:       run-time loaded (headers in ${PS3RECOMP_FFMPEG_INCLUDE_DIR})")
endif()

# Native on-screen keyboard hosts for cellOskDialog (libs/misc/osk_native.h).
# All are off by default; without one the legacy cellOskDialog stub is used.
if(NOT WIN32 AND NOT APPLE)
    # No toolkit dialog: a dialog opens with its initial text and is confirmed
    # only through OSK_NATIVE_CONTROL_FILE (libs/misc/osk_headless.c).
    option(PS3RECOMP_NATIVE_OSK_HEADLESS "Build the headless native OSK host (mailbox-confirmed)" OFF)
    if(PS3RECOMP_NATIVE_OSK_HEADLESS)
        target_compile_definitions(ps3recomp_runtime PRIVATE PS3RECOMP_NATIVE_OSK_HEADLESS=1)
        message(STATUS "  OSK:          headless native host")
    endif()
endif()

# ---------------------------------------------------------------------------
# Guest shaders on Metal: HLSL -> SPIR-V -> MSL
# ---------------------------------------------------------------------------
# The RSX decompilers emit HLSL for the D3D12 backend. Metal cannot compile
# that, so libs/video/rsx_shader_msl.cpp lowers it with glslang (HLSL ->
# SPIR-V) and spirv-cross (SPIR-V -> MSL). Both are optional: without them the
# module compiles to a stub, rsx_hlsl_to_msl_available() says so, and the
# Metal backend stays on its fixed-function path. The translation has no GPU
# in it, so it is built and tested on Linux as well -- that is where the
# decompilers' HLSL meets glslang's front end on every push.
#
#   macOS:  brew install glslang spirv-cross
#   Debian: apt install glslang-dev glslang-tools spirv-tools \
#                       libspirv-cross-c-shared-dev
#           (glslang-tools only because the packaged CMake config declares
#           the standalone binary as an imported target and fails to load
#           without it)
# PS3RECOMP_MSL=OFF leaves it out where nothing presents through Metal: a
# Linux port's release, which would otherwise carry libspirv-cross for it.
option(PS3RECOMP_MSL "Build the HLSL -> MSL translator (Metal; on Linux for its tests)" ON)
set(PS3RECOMP_MSL_TRANSLATION OFF)
if(UNIX)
    find_package(glslang CONFIG QUIET)

    # spirv-cross's C API. Debian ships it as a shared library and Homebrew as
    # a static one, under different pkg-config names -- and pkg-config itself
    # is not a given on a Mac, so fall back to a plain header + library search.
    set(SPVC_OK OFF)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(SPVC QUIET spirv-cross-c-shared)
        if(NOT SPVC_FOUND)
            pkg_check_modules(SPVC QUIET spirv-cross-c)
        endif()
        if(SPVC_FOUND)
            set(SPVC_INC     ${SPVC_INCLUDE_DIRS})
            set(SPVC_LIBS    ${SPVC_LINK_LIBRARIES})
            set(SPVC_LIBDIRS ${SPVC_LIBRARY_DIRS})
            set(SPVC_OK ON)
        endif()
    endif()
    if(NOT SPVC_OK)
        find_path(SPVC_INC_DIR spirv_cross_c.h PATH_SUFFIXES spirv_cross)
        find_library(SPVC_LIB NAMES spirv-cross-c-shared spirv-cross-c)
        if(SPVC_INC_DIR AND SPVC_LIB)
            set(SPVC_INC  ${SPVC_INC_DIR})
            set(SPVC_LIBS ${SPVC_LIB})
            get_filename_component(SPVC_LIBDIRS "${SPVC_LIB}" DIRECTORY)
            set(SPVC_OK ON)
        endif()
    endif()

    if(PS3RECOMP_MSL AND glslang_FOUND AND SPVC_OK
       AND TARGET glslang::glslang AND TARGET glslang::SPIRV)
        add_library(ps3recomp_msl_translation INTERFACE)
        target_compile_definitions(ps3recomp_msl_translation INTERFACE
            PS3RECOMP_HAVE_MSL_TRANSLATION=1)
        target_include_directories(ps3recomp_msl_translation INTERFACE ${SPVC_INC})
        target_link_libraries(ps3recomp_msl_translation INTERFACE
            glslang::glslang glslang::SPIRV ${SPVC_LIBS})
        if(TARGET glslang::glslang-default-resource-limits)
            target_link_libraries(ps3recomp_msl_translation INTERFACE
                glslang::glslang-default-resource-limits)
        endif()
        # A static spirv-cross C API (Homebrew's) needs the backends it was
        # built from, and neither pkg-config nor the library name says so:
        # pick up the static siblings next to it. The shared one carries
        # its own.
        if(SPVC_LIBS MATCHES "\\.a$")
            foreach(part msl glsl hlsl cpp reflect util core)
                find_library(SPVC_PART_${part} NAMES spirv-cross-${part}
                    HINTS ${SPVC_LIBDIRS} NO_DEFAULT_PATH)
                if(SPVC_PART_${part})
                    target_link_libraries(ps3recomp_msl_translation INTERFACE
                        ${SPVC_PART_${part}})
                endif()
            endforeach()
        endif()
        # The translator's identity in the MSL translation cache: a hash of its
        # sources, so a rebuild that changes nothing keeps the cached files and
        # an edit to the translator retires them. (Its build time did the
        # latter too, and threw the whole cache away on every rebuild.)
        set(_msl_sources libs/video/rsx_shader_msl.cpp libs/video/rsx_shader_msl.h)
        set(_msl_text "")
        foreach(f IN LISTS _msl_sources)
            file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/${f}" _h)
            string(APPEND _msl_text "${_h}")
        endforeach()
        string(SHA256 _msl_id "${_msl_text}")
        string(SUBSTRING "${_msl_id}" 0 23 _msl_id)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_msl_sources})
        target_compile_definitions(ps3recomp_msl_translation INTERFACE
            "PS3RECOMP_MSL_TRANSLATOR_ID=\"${_msl_id}\"")
        target_link_libraries(ps3recomp_runtime PRIVATE ps3recomp_msl_translation)
        set(PS3RECOMP_MSL_TRANSLATION ON)
        message(STATUS "  Shaders:      guest programs translated to MSL (glslang ${glslang_VERSION}, ${SPVC_LIBS})")
    else()
        message(STATUS "  Shaders:      glslang/spirv-cross not found; Metal backend stays fixed-function")
    endif()
endif()

# Guest shaders on Vulkan: HLSL -> SPIR-V. glslang only -- Vulkan consumes
# SPIR-V, so spirv-cross is not needed. Without glslang
# libs/video/rsx_shader_spirv.cpp is a stub and the Vulkan backend stays on
# its fixed-function path.
if(PS3RECOMP_RSX_VULKAN)
    # The lookup above is POSIX-only (it also serves the Metal translation);
    # the opt-in Windows Vulkan backend looks glslang up on its own.
    if(WIN32 AND NOT glslang_FOUND)
        find_package(glslang CONFIG QUIET)
    endif()
    if(glslang_FOUND AND TARGET glslang::glslang AND TARGET glslang::SPIRV)
        # PS3RECOMP_HAVE_GLSLANG_SPIRV is the define rsx_shader_spirv.cpp
        # is built on (the Windows Vulkan engine's block below sets the same).
        set_source_files_properties(
            "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_shader_spirv.cpp"
            PROPERTIES COMPILE_DEFINITIONS PS3RECOMP_HAVE_GLSLANG_SPIRV=1)
        target_link_libraries(ps3recomp_runtime PRIVATE glslang::glslang glslang::SPIRV)
        if(TARGET glslang::glslang-default-resource-limits)
            target_link_libraries(ps3recomp_runtime PRIVATE
                glslang::glslang-default-resource-limits)
        endif()
        set(PS3RECOMP_SPIRV_TRANSLATION ON)
        message(STATUS "  Vulkan:       guest programs available (glslang ${glslang_VERSION}); "
                       "opt in with PS3RECOMP_VK_GUEST_PROGRAMS=1")
        # The draw engine over Vulkan 1.3 (rsx_vulkan_engine.c), the one the
        # Windows build runs with RSX_BACKEND=vulkan, in an SDL3 window: what a
        # port boots on Linux (rsx_vulkan_engine_init). It brings the mouse
        # (rsx_host_mouse.h) with its window, so rsx_host_mouse.c stands down.
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID)
            set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_vulkan_engine.c"
                         APPEND PROPERTY COMPILE_DEFINITIONS PS3RECOMP_HAVE_VULKAN=1)
            set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_vulkan_engine.c"
                         APPEND PROPERTY INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/runtime/platform")
            set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_host_mouse.c"
                         APPEND PROPERTY COMPILE_DEFINITIONS PS3RECOMP_VULKAN_ENGINE_SDL=1)
            # PUBLIC: a port selects its renderer on it
            target_compile_definitions(ps3recomp_runtime PUBLIC PS3RECOMP_VULKAN_ENGINE_SDL=1)
            message(STATUS "  Vulkan:       draw engine (rsx_vulkan_engine.c) in an SDL3 window")
            ps3recomp_vk_fsr3("${PS3RECOMP_VULKAN_INCLUDE_DIR}")
        endif()
    else()
        message(STATUS "  Vulkan:       glslang not found; guest programs unavailable")
    endif()
endif()

# The draw engine over Vulkan on a console (rsx_vulkan_engine.c with
# PS3RECOMP_VULKAN_ENGINE_CONSOLE): the driver is the console's, linked into
# the title or loaded by the platform, and the platform makes the surface
# (runtime/platform/<console>/). Guest shaders are translated on the console
# as everywhere else, so glslang built for it is required: pass its prefix in
# CMAKE_FIND_ROOT_PATH (or glslang_DIR), and the directory of the Vulkan
# headers the driver was built with in PS3RECOMP_VULKAN_INCLUDE_DIR.
if(PS3RECOMP_CONSOLE AND PS3RECOMP_CONSOLE_VULKAN)
    if(NOT PS3RECOMP_VULKAN_INCLUDE_DIR OR NOT EXISTS "${PS3RECOMP_VULKAN_INCLUDE_DIR}/vulkan/vulkan.h")
        message(FATAL_ERROR "PS3RECOMP_VULKAN_INCLUDE_DIR must name the directory holding "
            "vulkan/vulkan.h of the console's Vulkan driver")
    endif()
    if(NOT glslang_FOUND)   # the lookup above is for UNIX: a console's platform need not be one to CMake
        find_package(glslang CONFIG QUIET)
    endif()
    if(NOT (glslang_FOUND AND TARGET glslang::glslang AND TARGET glslang::SPIRV))
        message(FATAL_ERROR "glslang built for the console was not found (the Vulkan engine "
            "translates guest shaders with it): add its prefix to CMAKE_FIND_ROOT_PATH")
    endif()
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_shader_spirv.cpp"
        PROPERTIES COMPILE_DEFINITIONS PS3RECOMP_HAVE_GLSLANG_SPIRV=1)
    target_link_libraries(ps3recomp_runtime PRIVATE glslang::glslang glslang::SPIRV)
    if(TARGET glslang::glslang-default-resource-limits)
        target_link_libraries(ps3recomp_runtime PRIVATE glslang::glslang-default-resource-limits)
    endif()
    set(PS3RECOMP_SPIRV_TRANSLATION ON)
    file(GLOB _console_video "runtime/platform/${PS3RECOMP_CONSOLE}/*_display.c")
    foreach(_src IN LISTS _console_video ITEMS "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_vulkan_engine.c")
        set_property(SOURCE "${_src}" APPEND PROPERTY COMPILE_DEFINITIONS PS3RECOMP_HAVE_VULKAN=1)
        set_property(SOURCE "${_src}" APPEND PROPERTY INCLUDE_DIRECTORIES
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/platform" "${PS3RECOMP_VULKAN_INCLUDE_DIR}")
    endforeach()
    # PUBLIC: a port selects its renderer on it
    target_compile_definitions(ps3recomp_runtime PUBLIC PS3RECOMP_VULKAN_ENGINE_CONSOLE=1)
    message(STATUS "  Vulkan:       draw engine (rsx_vulkan_engine.c) on the console's display, "
                   "glslang ${glslang_VERSION}, headers in ${PS3RECOMP_VULKAN_INCLUDE_DIR}")
    ps3recomp_vk_fsr3("${PS3RECOMP_VULKAN_INCLUDE_DIR}")
endif()

# The console self-test (tests/console_selftest): what the runtime needs of a
# console, checked through the same doors the runtime uses. A program here
# only where a console build links one the ordinary way; a PS5 title is linked
# by its own recipe (tools/ps5/build-selftest.sh).
if(PS3RECOMP_CONSOLE STREQUAL "hosttest")
    add_executable(console_selftest tests/console_selftest/selftest.c)
    target_include_directories(console_selftest PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/platform" "${PS3RECOMP_VULKAN_INCLUDE_DIR}")
    target_link_libraries(console_selftest PRIVATE ps3recomp_runtime)
    set_target_properties(console_selftest PROPERTIES LINKER_LANGUAGE CXX)
    # The replay tool as a console runs it (rsx_replay.c: arenas committed a
    # page at a time, the Vulkan engine's console variant, its arguments from
    # <PS3_CONSOLE_DATA_DIR>rsx_replay.args): the draw engine through the
    # console paths, where its frames can be compared.
    if(ZLIB_FOUND)
        add_executable(rsx_replay runtime/host/rsx_replay.c runtime/host/host_stubs.c)
        target_include_directories(rsx_replay PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/libs/video" "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/platform")
        target_link_libraries(rsx_replay PRIVATE ps3recomp_runtime)
        set_target_properties(rsx_replay PROPERTIES LINKER_LANGUAGE CXX)
    endif()
endif()

# Nintendo Switch homebrew: the headers newlib lacks, the assembly, the link
# options and the test titles are runtime/platform/switch's own.
if(PS3RECOMP_CONSOLE STREQUAL "switch")
    enable_language(ASM)   # here: the runtime's target is this directory's
    add_subdirectory(runtime/platform/switch)
endif()

# ---------------------------------------------------------------------------
# Compiler flags
# ---------------------------------------------------------------------------
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    # clang-cl (MSVC set, the id Clang) takes clang's own -f options only
    # through /clang:. A bare -ffp-contract=off is "unknown argument ignored"
    # there, and clang-cl fuses a*b+c into one instruction by default wherever
    # the target has FMA.
    if(MSVC)
        set(_ps3_fp_contract_off "/clang:-ffp-contract=off")
    else()
        set(_ps3_fp_contract_off "-ffp-contract=off")
    endif()
    target_compile_options(ps3recomp_runtime PRIVATE
        -Wall -Wextra -Wno-unused-parameter
        -fno-strict-aliasing
        # No spontaneous fused multiply-add. MSVC never contracts, and x86-64
        # without -mfma has nothing to contract into, so every validated
        # result came from separate multiplies and adds; arm64 has FMA in
        # the base ISA and Clang fuses by default there. A PPC fmadd is
        # spelt as one where the lifter means one.
        ${_ps3_fp_contract_off}
        # Explicit, because the per-config defaults cannot be trusted: this
        # tree's caches carry CMAKE_C_FLAGS_RELEASE="" and CMAKE_CXX_FLAGS_RELEASE="",
        # and clang-cl with no /O flag compiles at /Od -- a "Release" runtime
        # was unoptimised without a word. Duplicating a default -O2 is harmless.
        # Every configuration but Debug, including none: a port configured
        # without CMAKE_BUILD_TYPE matched neither name and compiled the whole
        # runtime -- the FIFO walker, the draw engine, the MFC -- at -O0.
        $<$<NOT:$<CONFIG:Debug>>:-O2>
    )
    # SSE4.1 (any x86-64 since ~2008): pshufb/blendv for spu_shufb, the
    # hottest SPU op in lifted audio code. Probed rather than assumed: recent
    # Apple clang rejects the flag outright for arm64 ("unsupported option
    # '-msse4.1'"), which stops the whole runtime from building there.
    include(CheckCCompilerFlag)
    check_c_compiler_flag(-msse4.1 PS3RECOMP_HAS_MSSE41)
    if(PS3RECOMP_HAS_MSSE41)
        # Lifted consumers compile the same static-inline SPU helpers. Export
        # the runtime's existing ISA requirement so their fast path agrees.
        target_compile_options(ps3recomp_runtime PUBLIC -msse4.1)
    endif()
    # PS3RECOMP_X86_LEVEL=<an -march level, x86-64-v3 say>: the runtime's own
    # code -- the SPU interpreter's helpers, the renderer, the codecs --
    # compiled for that level, for a port whose program already refuses
    # processors below it. PRIVATE: the port's own sources keep the SSE4.1
    # above, so a check of the processor among them, built at that baseline,
    # still runs on one without the level and can say so. Contraction stays
    # off (above), so the level brings instructions, not other roundings: an
    # explicit fma() becomes the instruction, which rounds as the C runtime's
    # routine does in the default MXCSR (no flush to zero), and the SPU
    # helpers' AVX2 forms give their SSE4.1 forms' results bit for bit.
    # Empty, the default: SSE4.1 alone, as before.
    set(PS3RECOMP_X86_LEVEL "" CACHE STRING
        "x86-64 level (-march) for the runtime's own code; empty: SSE4.1 alone")
    if(PS3RECOMP_X86_LEVEL AND PS3RECOMP_HAS_MSSE41)
        target_compile_options(ps3recomp_runtime PRIVATE -march=${PS3RECOMP_X86_LEVEL})
        message(STATUS "  Runtime:      -march=${PS3RECOMP_X86_LEVEL}")
    endif()
elseif(MSVC)
    # Real cl.exe -- clang-cl reports its id as Clang and is handled above.
    #
    # This does not currently build. The runtime and the lifted output use GCC/
    # Clang builtins that cl has no equivalent for, and the failure lands as a
    # wall of errors in whichever file the build happens to reach first rather
    # than as anything that names the cause. Say it here instead.
    message(WARNING
        "Building with cl.exe (MSVC). This is not currently supported.\n"
        "  The runtime uses __atomic_* builtins, __int128 and __builtin_bswap*, "
        "and the lifted output uses __int128 for the PPC 64x64 multiplies. "
        "cl has none of them.\n"
        "  Use clang-cl instead -- it consumes the MSVC headers and libraries, "
        "so nothing else about a Visual Studio build changes:\n"
        "    cmake -S . -B build -G Ninja "
        "-DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl\n"
        "  See docs/BUILDING.md. Porting the intrinsics to cl is a welcome "
        "contribution; nothing else stands in the way.")
    target_compile_options(ps3recomp_runtime PRIVATE
        /W3 /wd4100 /wd4244 /wd4267 /wd4996
        /Zc:__cplusplus
        /experimental:c11atomics   # Enable C11 <stdatomic.h> support
    )
    target_compile_definitions(ps3recomp_runtime PRIVATE
        _CRT_SECURE_NO_WARNINGS
    )
endif()

if(NOT MSVC AND NOT WIN32)
    # dladdr/Dl_info (runtime/platform/win32_backtrace.h) are GNU extensions
    # that glibc hides unless _GNU_SOURCE is set. g++ defines it implicitly,
    # so the C++ boot scaffold never noticed; a C file including the same
    # shim does not get it for free.
    target_compile_definitions(ps3recomp_runtime PRIVATE _GNU_SOURCE)
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(PS3RECOMP_BUILD_TESTS)
    include(CTest)
    # sync_stress is written directly against the Win32 threading API
    # (WaitForMultipleObjects, joinable HANDLEs, Interlocked*, CRITICAL_SECTION).
    # Off Windows all of that comes from runtime/platform/win32_compat.h, so
    # the suite runs everywhere -- and is the arm64 memory-model regression
    # net for the lv2 sync primitives.
    add_subdirectory(tests/sync_stress)
    # cellFiber switches contexts with Windows fibers on Windows and ucontext
    # everywhere else. Apple deprecated the ucontext routines and gates both
    # them and the shape of ucontext_t on _XOPEN_SOURCE, so whether that path
    # works on arm64 is a question to answer rather than assume.
    add_subdirectory(tests/fiber_switch)
    # The AArch64 switch as a standalone unit: a two-sided ABI probe, the
    # guard-page layout, thread pinning and the fail-closed invariants. It
    # compiles the backend itself, so it runs whether or not the runtime
    # selects it -- Apple arm64 is the only host its assembly implements.
    if(_ps3_fiber_arm64)
        add_subdirectory(tests/host_fiber)
    endif()
    # Syscall 14's address/flags classification as a plain unit test: the
    # check is pure, so the test links one runtime translation unit
    # (lv2_lock_line.c) and nothing else.
    add_subdirectory(tests/syscalls)
    # cellVdec through its guest API: the callback-only decoder always, and
    # real H.264 / MPEG-2 decode when FFmpeg is on (libs/codec/tests).
    add_subdirectory(libs/codec/tests)
    # cellGcm's FIFO walker without a backend: where GET_REPORT writes for
    # each report DMA context. Links the runtime like the POSIX host below.
    if(UNIX)
        add_subdirectory(tests/gcm_reports)
        # The per-call tile and zcull log lines, gated on PS3_VERBOSE.
        add_subdirectory(tests/gcm_tile_log)
        # The same walker's JUMP decode: the old and the new form.
        add_subdirectory(tests/gcm_fifo_jump)
    endif()
    # The guest write watch (default off) on synthetic guest memory.
    add_executable(test_vm_write_watch tests/test_vm_write_watch.c runtime/memory/vm_watch.c)
    target_include_directories(test_vm_write_watch PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    if(NOT WIN32)
        target_link_libraries(test_vm_write_watch PRIVATE Threads::Threads)
    endif()
    add_test(NAME vm_write_watch COMMAND test_vm_write_watch)
    add_test(NAME vm_write_watch_off COMMAND test_vm_write_watch off)
    add_test(NAME vm_write_watch_strict COMMAND test_vm_write_watch strict)
    set_tests_properties(vm_write_watch vm_write_watch_off vm_write_watch_strict PROPERTIES TIMEOUT 60)
    set_tests_properties(vm_write_watch_strict PROPERTIES WILL_FAIL TRUE)
    # Preservation sessions (copy on first write) of the write watch.
    add_executable(test_vm_preserve tests/test_vm_preserve.c runtime/memory/vm_watch.c)
    target_include_directories(test_vm_preserve PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    if(NOT WIN32)
        target_link_libraries(test_vm_preserve PRIVATE Threads::Threads)
    endif()
    add_test(NAME vm_preserve COMMAND test_vm_preserve)
    set_tests_properties(vm_preserve PROPERTIES TIMEOUT 60)
    # PS3_LOG_FIRST, the saturating counter behind the "first n times" log lines.
    add_executable(test_log_first tests/test_log_first.c)
    target_include_directories(test_log_first PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    add_test(NAME log_first COMMAND test_log_first)

    # SPU halt longjmp under a process whose Control Flow Guard was forced on.
    # Windows only: the fail-fast is ucrtbase's, and the child is started with
    # the mitigation attribute Exploit protection uses.
    if(WIN32)
        add_executable(test_cfg_longjmp runtime/spu/tests/test_cfg_longjmp.c)
        target_include_directories(test_cfg_longjmp PRIVATE runtime/spu)
        # The fail-fast is in the dynamic UCRT. The static one never arms it.
        set_property(TARGET test_cfg_longjmp PROPERTY MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
        add_test(NAME cfg_longjmp COMMAND test_cfg_longjmp)
        set_tests_properties(cfg_longjmp PROPERTIES TIMEOUT 30)
    endif()

    if(NOT WIN32)
        # The vector single-precision ops against the exact per-lane references.
        add_executable(test_spu_float_exact
            runtime/spu/tests/test_spu_float_exact.c)
        target_include_directories(test_spu_float_exact PRIVATE include runtime/spu)
        target_compile_options(test_spu_float_exact PRIVATE -UNDEBUG)
        target_link_libraries(test_spu_float_exact PRIVATE m)
        add_test(NAME spu_float_exact COMMAND test_spu_float_exact)
        set_tests_properties(spu_float_exact PROPERTIES TIMEOUT 300)
        # The vector forms against the scalar per-lane forms, directly.
        add_executable(test_spu_float_vector_scalar
            runtime/spu/tests/test_spu_float_vector_scalar.c)
        target_include_directories(test_spu_float_vector_scalar PRIVATE include runtime/spu)
        target_compile_options(test_spu_float_vector_scalar PRIVATE -UNDEBUG)
        target_link_libraries(test_spu_float_vector_scalar PRIVATE m)
        add_test(NAME spu_float_vector_scalar COMMAND test_spu_float_vector_scalar 4)
        set_tests_properties(spu_float_vector_scalar PROPERTIES TIMEOUT 300)
        # On x86 both take the ISA the runtime and lifted code are built for, so the SSE4.1
        # vector form is the one under test; no contraction, as in the runtime.
        if(PS3RECOMP_HAS_MSSE41)
            target_compile_options(test_spu_float_exact PRIVATE -msse4.1 -ffp-contract=off)
            target_compile_options(test_spu_float_vector_scalar PRIVATE -msse4.1 -ffp-contract=off)
        endif()

        # The interpreter's op/immediate decode at the opcode-width and
        # immediate-form boundaries, against ISA-layout encodings.
        add_executable(test_spu_decode
            runtime/spu/tests/test_spu_decode.c)
        target_include_directories(test_spu_decode PRIVATE include runtime/spu)
        target_compile_options(test_spu_decode PRIVATE -UNDEBUG)
        target_link_libraries(test_spu_decode PRIVATE m)
        add_test(NAME spu_decode COMMAND test_spu_decode)
        set_tests_properties(spu_decode PROPERTIES TIMEOUT 30)

        # Numeric edge cases of the conversion, double-extension and estimate
        # helpers (cflts/cfltu, fesd/frds, fi/frest).
        add_executable(test_spu_numeric_semantics
            runtime/spu/tests/test_spu_numeric_semantics.c)
        target_include_directories(test_spu_numeric_semantics PRIVATE include runtime/spu)
        target_compile_options(test_spu_numeric_semantics PRIVATE -UNDEBUG)
        target_link_libraries(test_spu_numeric_semantics PRIVATE m)
        add_test(NAME spu_numeric_semantics COMMAND test_spu_numeric_semantics)
        set_tests_properties(spu_numeric_semantics PROPERTIES TIMEOUT 30)

        # fi and cflts (NEON on ARM64) against their scalar references, in the
        # default FPCR and under round-toward-zero plus flush-to-zero.
        add_executable(test_spu_fi_cflts_neon
            runtime/spu/tests/test_spu_fi_cflts_neon.c)
        target_include_directories(test_spu_fi_cflts_neon PRIVATE include runtime/spu)
        target_compile_options(test_spu_fi_cflts_neon PRIVATE -UNDEBUG)
        target_link_libraries(test_spu_fi_cflts_neon PRIVATE m)
        add_test(NAME spu_fi_cflts_neon COMMAND test_spu_fi_cflts_neon)
        set_tests_properties(spu_fi_cflts_neon PROPERTIES TIMEOUT 300)

        add_executable(test_spu_lockline_wait
            runtime/spu/tests/test_spu_lockline_wait.c)
        target_include_directories(test_spu_lockline_wait PRIVATE include)
        target_compile_options(test_spu_lockline_wait PRIVATE -UNDEBUG)
        target_link_libraries(test_spu_lockline_wait PRIVATE Threads::Threads)
        add_test(NAME spu_lockline_wait COMMAND test_spu_lockline_wait)
        set_tests_properties(spu_lockline_wait PROPERTIES TIMEOUT 15)

    endif()
    add_executable(test_rsx_present_policy tests/test_rsx_present_policy.c)
    target_include_directories(test_rsx_present_policy PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/video")
    add_test(NAME rsx_present_policy COMMAND test_rsx_present_policy)

    add_executable(test_rsx_gpu_wait tests/test_rsx_gpu_wait.c)
    target_include_directories(test_rsx_gpu_wait PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/video")
    add_test(NAME rsx_gpu_wait COMMAND test_rsx_gpu_wait)
    add_executable(test_rsx_fence_wait tests/test_rsx_fence_wait.c)
    target_include_directories(test_rsx_fence_wait PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/video")
    add_test(NAME rsx_fence_wait COMMAND test_rsx_fence_wait)

    # vmx_fmaf (fused multiply-add without a libm call per lane) against fmaf.
    # Without -mfma it takes the double-rounding path; with it, the builtin.
    add_executable(test_vmx_fmaf tests/test_vmx_fmaf.c)
    target_compile_options(test_vmx_fmaf PRIVATE -UNDEBUG)
    if(NOT MSVC AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        target_compile_options(test_vmx_fmaf PRIVATE -mno-fma)
    endif()
    if(NOT WIN32)
        target_link_libraries(test_vmx_fmaf PRIVATE m)
    endif()
    add_test(NAME vmx_fmaf COMMAND test_vmx_fmaf)
    set_tests_properties(vmx_fmaf PROPERTIES TIMEOUT 120)

    # Current colors are explicit shader inputs even when they equal the
    # hardware default; exercise both compact fetch entry points without a GPU.
    add_executable(test_vertex_current_color
        libs/video/tests/test_vertex_current_color.c
        libs/video/rsx_vertex_compact.c
        libs/video/rsx_dispatch.c)
    target_include_directories(test_vertex_current_color PRIVATE include libs/video)
    add_test(NAME vertex_current_color COMMAND test_vertex_current_color)

    # The dispatcher's bulk upload entries against one method at a time.
    add_executable(test_rsx_upload_runs
        libs/video/tests/test_rsx_upload_runs.c
        libs/video/rsx_dispatch.c)
    target_include_directories(test_rsx_upload_runs PRIVATE include libs/video)
    add_test(NAME rsx_upload_runs COMMAND test_rsx_upload_runs)

    # cellAudio's mixer pacing decision (libs/audio/audio_pace.h) against a
    # simulated clock and device queue: pure, so no runtime and no host audio.
    # The pacing is POSIX-only (WASAPI is untouched) and so is the test's clock.
    if(NOT WIN32)
        add_executable(test_audio_pace libs/audio/tests/test_audio_pace.c)
        add_test(NAME audio_pace COMMAND test_audio_pace)
    endif()
    # The clock GET_REPORT stamps reports with, and its drain-time scale.
    add_executable(test_gcm_report_clock libs/video/tests/test_gcm_report_clock.c)
    target_include_directories(test_gcm_report_clock PRIVATE include libs/video)
    if(NOT MSVC)
        target_link_libraries(test_gcm_report_clock PRIVATE m)
    endif()
    add_test(NAME gcm_report_clock COMMAND test_gcm_report_clock)
    # BC1-3 decoded on the CPU, for a GPU without BC textures (the Vulkan
    # engine's fallback, libs/video/rsx_bc_decode.h).
    add_executable(test_bc_decode libs/video/tests/test_bc_decode.c)
    target_include_directories(test_bc_decode PRIVATE libs/video)
    add_test(NAME bc_decode COMMAND test_bc_decode)


    find_package(Python3 3.10 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME ppu_hle_toc
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_ppu_hle_toc.py")
        add_test(NAME ppu_function_splice
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_ppu_function_splice.py")
        add_test(NAME check_public_tree
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_check_public_tree.py")
        add_test(NAME fetch_sdk_pins
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_fetch_sdk_pins.py")
        add_test(NAME spinlock_word_width
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_spinlock_word_width.py")
        add_test(NAME spurs_task_exit_code_initialize
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_spurs_task_exit_code_initialize.py")
        add_test(NAME spurs_taskset_size
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_spurs_taskset_size.py")
        add_test(NAME spu_sdcrz
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_spu_sdcrz.py")
        add_test(NAME spu_dma_repeat
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_spu_dma_repeat.py")
        add_test(NAME ppu_thread_syscall_slots
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_ppu_thread_syscall_slots.py")
        add_test(NAME spu_lifter_invalid_dp
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_spu_lifter_invalid_dp.py")
        add_test(NAME spu_lifter_cfl_scale
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_spu_lifter_cfl_scale.py")
    endif()
    if(NOT WIN32)
        find_package(Python3 3.10 COMPONENTS Interpreter QUIET)
        if(Python3_Interpreter_FOUND)
            add_test(NAME spu_interpreter_mpyui
                COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_spu_interpreter_mpyui.py")
            add_test(NAME spu_interpreter_double_arithmetic
                COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_spu_interpreter_double_arithmetic.py")
            add_test(NAME spu_interpreter_rothmi
                COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_spu_interpreter_rothmi.py")
            add_test(NAME spu_interpreter_xorbi
                COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_spu_interpreter_xorbi.py")
            add_test(NAME ppu_ctr64
                COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_ppu_ctr64.py")
            add_test(NAME spu_fnms_zero_extended
                COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_spu_fnms_zero_extended.py")
        endif()
    endif()
    find_package(Python3 3.10 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME loaded_image_memory
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_loaded_image_memory.py")
        add_test(NAME loader_memory_domain
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_loader_memory_domain.py")
        add_test(NAME mmapper_hle_heap
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_mmapper_hle_heap.py")
        add_test(NAME user_memory_domain
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_user_memory_domain.py")
    endif()
endif()

# Vulkan backend bring-up smoke test (Linux and Windows): loader, optional
# window, pump, present and shutdown, twice, with no command stream.
if(PS3RECOMP_RSX_VULKAN)
    add_executable(test_vulkan_backend_smoke
        libs/video/tests/test_vulkan_backend_smoke.c
        runtime/host/host_stubs.c
    )
    target_link_libraries(test_vulkan_backend_smoke PRIVATE ps3recomp_runtime)
    if(NOT WIN32)
        target_link_libraries(test_vulkan_backend_smoke PRIVATE m)
    endif()
    target_include_directories(test_vulkan_backend_smoke PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${PS3RECOMP_VULKAN_INCLUDE_DIR}"
    )
    set_target_properties(test_vulkan_backend_smoke PROPERTIES LINKER_LANGUAGE CXX)
endif()

# ---------------------------------------------------------------------------
# POSIX host harness
# ---------------------------------------------------------------------------
# Drives the cellGcm -> RSX -> backend bridge with no lifted game, so a backend
# can be brought up and regression-tested without a game binary or a recompiler
# run. Builds on any POSIX host: it picks Metal on Apple and the null backend's
# headless software path everywhere else, so Linux -- which has no real backend
# yet -- can still run the whole guest command stream end to end in CI.
# Not for a console: a program there is linked and packaged by its own recipe.
if(UNIX AND NOT PS3RECOMP_CONSOLE)
    add_executable(ps3recomp_host
        runtime/host/host_posix.c
        runtime/host/host_stubs.c
    )
    target_link_libraries(ps3recomp_host PRIVATE ps3recomp_runtime)
    if(NOT WIN32)
        # glibc keeps the math functions in a separate library; MSVC does not.
        target_link_libraries(ps3recomp_host PRIVATE m)
    endif()
    target_include_directories(ps3recomp_host PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    # The runtime carries C++ (and, with translation on, spirv-cross), so the
    # C++ driver must do the final link or the standard library goes missing.
    set_target_properties(ps3recomp_host PROPERTIES LINKER_LANGUAGE CXX)

    # Frame replay: a capture (RSX_CAPTURE=...) played back through the draw
    # engine and the headless Metal backend with no game -- see rsx_replay.c.
    # (Linux: through the Vulkan draw engine.)
    if(ZLIB_FOUND AND (APPLE OR (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND PS3RECOMP_RSX_VULKAN)))
        add_executable(rsx_replay
            runtime/host/rsx_replay.c
            runtime/host/host_stubs.c
        )
        target_link_libraries(rsx_replay PRIVATE ps3recomp_runtime)
        target_include_directories(rsx_replay PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
        )
        set_target_properties(rsx_replay PROPERTIES LINKER_LANGUAGE CXX)
    endif()

    # Guest shader translation, decompilers -> HLSL -> MSL, with no GPU: the
    # regression net for the Metal backend's shader path on every platform.
    if(PS3RECOMP_MSL_TRANSLATION)
        add_executable(test_shader_msl
            libs/video/tests/test_shader_msl.c
            libs/video/rsx_shader_msl.cpp
            libs/video/rsx_vp_decompiler.c
            libs/video/rsx_fp_decompiler.c
        )
        target_include_directories(test_shader_msl PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
        )
        target_link_libraries(test_shader_msl PRIVATE ps3recomp_msl_translation)

        # The polygon offset through the engine and the Metal backend on the
        # GPU; the guest programs need the translation above.
        if(APPLE)
            add_executable(test_metal_poly_offset
                libs/video/tests/test_metal_poly_offset.m
                libs/video/tests/metal_test_standins.c   # the fork's runtime hooks
                runtime/platform/env_cache.c
                libs/video/rsx_tiling.c
                libs/video/rsx_shader_msl.cpp
                libs/video/rsx_dispatch.c
                libs/video/rsx_vertex_compact.c
                libs/video/rsx_texture_layout.c
                libs/video/rsx_vp_decompiler.c
                libs/video/rsx_fp_decompiler.c
            )
            set_source_files_properties(
                "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/tests/test_metal_poly_offset.m"
                PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            target_include_directories(test_metal_poly_offset PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
                "${CMAKE_CURRENT_SOURCE_DIR}/include"
            )
            target_link_libraries(test_metal_poly_offset PRIVATE
                ps3recomp_msl_translation
                "-framework Metal" "-framework QuartzCore" "-framework AppKit")
            # Only what the engine and the backend reach; the rest of the
            # runtime is not linked in.
            target_link_options(test_metal_poly_offset PRIVATE "-Wl,-dead_strip")

            # SET_ZMIN_MAX_CONTROL's depth clamp, the same way.
            add_executable(test_metal_depth_clamp
                libs/video/tests/test_metal_depth_clamp.m
                libs/video/tests/metal_test_standins.c   # the fork's runtime hooks
                runtime/platform/env_cache.c
                libs/video/rsx_shader_msl.cpp
                libs/video/rsx_dispatch.c
                libs/video/rsx_vertex_compact.c
                libs/video/rsx_texture_layout.c
                libs/video/rsx_vp_decompiler.c
                libs/video/rsx_fp_decompiler.c
                libs/video/rsx_tiling.c
            )
            set_source_files_properties(
                "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/tests/test_metal_depth_clamp.m"
                PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            target_include_directories(test_metal_depth_clamp PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
                "${CMAKE_CURRENT_SOURCE_DIR}/include"
            )
            target_link_libraries(test_metal_depth_clamp PRIVATE
                ps3recomp_msl_translation
                "-framework Metal" "-framework QuartzCore" "-framework AppKit")
            target_link_options(test_metal_depth_clamp PRIVATE "-Wl,-dead_strip")

            # Point size (SET_POINT_SIZE, the output mask's point-size bit)
            # through the engine and the Metal backend: one point drawn, the
            # pixels it lit counted.
            add_executable(test_metal_point_size
                libs/video/tests/test_metal_point_size.m
                libs/video/tests/metal_test_standins.c   # the fork's runtime hooks
                runtime/platform/env_cache.c
                libs/video/rsx_shader_msl.cpp
                libs/video/rsx_dispatch.c
                libs/video/rsx_vertex_compact.c
                libs/video/rsx_texture_layout.c
                libs/video/rsx_vp_decompiler.c
                libs/video/rsx_fp_decompiler.c
                libs/video/rsx_tiling.c
            )
            set_source_files_properties(
                "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/tests/test_metal_point_size.m"
                PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            target_include_directories(test_metal_point_size PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
                "${CMAKE_CURRENT_SOURCE_DIR}/include"
            )
            target_link_libraries(test_metal_point_size PRIVATE
                ps3recomp_msl_translation
                "-framework Metal" "-framework QuartzCore" "-framework AppKit")
            target_link_options(test_metal_point_size PRIVATE "-Wl,-dead_strip")
        endif()
    endif()

    # The HLSL -> SPIR-V translation cache, memory and disk. Needs glslang
    # only, no GPU.
    if(PS3RECOMP_SPIRV_TRANSLATION)
        add_executable(test_shader_spirv
            libs/video/tests/test_shader_spirv.c
            libs/video/rsx_shader_spirv.cpp
        )
        target_include_directories(test_shader_spirv PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
        )
        target_link_libraries(test_shader_spirv PRIVATE glslang::glslang glslang::SPIRV)
        if(TARGET glslang::glslang-default-resource-limits)
            target_link_libraries(test_shader_spirv PRIVATE
                glslang::glslang-default-resource-limits)
        endif()
        set_target_properties(test_shader_spirv PROPERTIES LINKER_LANGUAGE CXX)

        # Direct and read-back engine presents leave the same frame
        # (PS3RECOMP_VK_DIRECT_PRESENT). Needs a Vulkan device (lavapipe in
        # CI); skips without one.
        if(SDL3_FOUND)
            add_executable(test_vulkan_direct_present
                libs/video/tests/test_vulkan_direct_present.c
                libs/video/tests/metal_test_standins.c   # the fork's runtime hooks
                runtime/platform/env_cache.c
                libs/video/rsx_shader_spirv.cpp
                libs/video/rsx_draw_engine.c
                libs/video/rsx_dispatch.c
                libs/video/rsx_vertex_compact.c
                libs/video/rsx_vertex_fetch.c
                libs/video/rsx_texture_layout.c
                libs/video/rsx_vp_decompiler.c
                libs/video/rsx_fp_decompiler.c
                libs/video/rsx_tiling.c
            )
            set_source_files_properties(
                "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/tests/test_vulkan_direct_present.c"
                PROPERTIES COMPILE_DEFINITIONS PS3RECOMP_RSX_VULKAN=1)
            target_include_directories(test_vulkan_direct_present PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
                "${CMAKE_CURRENT_SOURCE_DIR}/include"
            )
            target_link_libraries(test_vulkan_direct_present PRIVATE ${PS3RECOMP_SDL3_TARGET})
            target_link_libraries(test_vulkan_direct_present PRIVATE
                glslang::glslang glslang::SPIRV ${CMAKE_DL_LIBS} Threads::Threads m)
            if(TARGET glslang::glslang-default-resource-limits)
                target_link_libraries(test_vulkan_direct_present PRIVATE
                    glslang::glslang-default-resource-limits)
            endif()
            set_target_properties(test_vulkan_direct_present PROPERTIES LINKER_LANGUAGE CXX)
        endif()

        # The engine's own window on Linux (rsx_vulkan_engine.c, SDL3): it
        # comes up on SDL's offscreen video driver, and the events a desktop
        # would send reach a port's keyboard and mouse. Needs a Vulkan 1.3
        # device with VK_EXT_headless_surface (lavapipe in CI).
        if(SDL3_FOUND AND PS3RECOMP_RSX_VULKAN AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
            add_executable(test_vulkan_engine_window
                libs/video/tests/test_vulkan_engine_window.c
                runtime/host/host_stubs.c
            )
            target_include_directories(test_vulkan_engine_window PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
                "${CMAKE_CURRENT_SOURCE_DIR}/include"
            )
            target_link_libraries(test_vulkan_engine_window PRIVATE
                ps3recomp_runtime ${PS3RECOMP_SDL3_TARGET} m)
            set_target_properties(test_vulkan_engine_window PROPERTIES LINKER_LANGUAGE CXX)
        endif()
    endif()
endif()

# ---------------------------------------------------------------------------
# Vulkan (Windows for now): libs/video/rsx_vulkan_engine.c, RSX_BACKEND=vulkan
# ---------------------------------------------------------------------------
# Headers and glslang (static) from the LunarG Vulkan SDK ($VULKAN_SDK). The
# loader, vulkan-1.dll, is opened at run time, so a machine without a Vulkan
# driver still runs the D3D12 backend; without the SDK at configure time the
# backend compiles to stubs that say so. Only the two Vulkan files see the
# SDK's include directory.
if(WIN32 AND DEFINED ENV{VULKAN_SDK})
    file(TO_CMAKE_PATH "$ENV{VULKAN_SDK}" PS3RECOMP_VKSDK)
    if(EXISTS "${PS3RECOMP_VKSDK}/Include/vulkan/vulkan.h" AND EXISTS "${PS3RECOMP_VKSDK}/Lib/glslang.lib")
        message(STATUS "ps3recomp: Vulkan backend with the SDK at ${PS3RECOMP_VKSDK}")
        set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_vulkan_engine.c"
                            "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_shader_spirv.cpp"
                     APPEND PROPERTY INCLUDE_DIRECTORIES "${PS3RECOMP_VKSDK}/Include")
        set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_vulkan_engine.c"
                     APPEND PROPERTY COMPILE_DEFINITIONS PS3RECOMP_HAVE_VULKAN=1)
        set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_shader_spirv.cpp"
                     APPEND PROPERTY COMPILE_DEFINITIONS PS3RECOMP_HAVE_GLSLANG_SPIRV=1)
        foreach(lib glslang MachineIndependent GenericCodeGen OSDependent SPIRV
                    glslang-default-resource-limits SPIRV-Tools-opt SPIRV-Tools)
            target_link_libraries(ps3recomp_runtime PRIVATE "${PS3RECOMP_VKSDK}/Lib/${lib}.lib")
        endforeach()
        ps3recomp_vk_fsr3("${PS3RECOMP_VKSDK}/Include")
    endif()
endif()

# Frame replay on Windows: the same harness over the D3D12 draw-engine
# backend, headless.
if(WIN32 AND ZLIB_FOUND)
    add_executable(rsx_replay
        runtime/host/rsx_replay.c
        runtime/host/host_stubs.c
    )
    target_link_libraries(rsx_replay PRIVATE ps3recomp_runtime dbghelp user32 gdi32 winmm)
    target_include_directories(rsx_replay PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    set_target_properties(rsx_replay PROPERTIES LINKER_LANGUAGE CXX)
    # A PDB when the runtime carries debug records: RSX_REPLAY_PROF names
    # the engine's functions through it.
    if(PS3RECOMP_DEBUG_INFO AND MSVC)
        target_compile_options(rsx_replay PRIVATE /Z7)
        target_link_options(rsx_replay PRIVATE /DEBUG)
    endif()
endif()

# ---------------------------------------------------------------------------
# PPU boot smoke title
# ---------------------------------------------------------------------------
# The one target that LINKS AND RUNS the PPU boot scaffold. runtime/ppu/ is the
# game-agnostic boot path every port is built on, and nothing here has ever
# built it: it #includes the lifter's per-game ppu_recomp.h, so
# tools/check_ppu_scaffold.py compiles it against a stub header and stops
# there. Compiling is not running, and on POSIX the loader, the NID bridge, the
# lv2 syscalls, guest threads, the frame clock and the RSX backend had never
# once run together.
#
# runtime/ppu/tests/smoke/ supplies what was missing: a hand-written program in
# the lifter's ABI, and tools/make_smoke_elf.py writes both the PPU ELF it is
# loaded from and the ppu_recomp.h it compiles against -- the header from
# ppu_lifter.py's own HEADER_PREAMBLE, so the synthetic title cannot drift away
# from the ABI a real one gets.
#
# The HLE NID table is generated exactly as a port generates it, so the smoke
# title's firmware imports resolve through the same bridge a game's do.
if(UNIX AND NOT PS3RECOMP_CONSOLE)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(NOT Python3_Interpreter_FOUND)
        message(STATUS "  Boot smoke:   no python3; ps3recomp_boot_smoke not built")
    else()
        set(SMOKE_GEN "${CMAKE_CURRENT_BINARY_DIR}/smoke")

        add_custom_command(
            OUTPUT "${SMOKE_GEN}/smoke.elf" "${SMOKE_GEN}/ppu_recomp.h"
            COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/make_smoke_elf.py"
                    --out    "${SMOKE_GEN}/smoke.elf"
                    --header "${SMOKE_GEN}/ppu_recomp.h"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/make_smoke_elf.py"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/ppu_lifter.py"
            COMMENT "Generating the smoke title's image and ppu_recomp.h")

        add_custom_command(
            OUTPUT "${SMOKE_GEN}/ppu_hle_nids.cpp"
            COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_hle_nids.py"
                    --out "${SMOKE_GEN}/ppu_hle_nids.cpp" --all
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_hle_nids.py"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/nid_database.py"
            COMMENT "Generating the HLE NID -> handler table")

        add_executable(ps3recomp_boot_smoke
            runtime/ppu/tests/boot_main.cpp
            runtime/ppu/tests/smoke/smoke_recomp.c
            runtime/ppu/ppu_loader.cpp
            runtime/ppu/ppu_hle.cpp
            runtime/ppu/ppu_fs.cpp
            runtime/ppu/ppu_sysprx.cpp
            "${SMOKE_GEN}/ppu_hle_nids.cpp"
            "${SMOKE_GEN}/ppu_recomp.h"
        )
        target_include_directories(ps3recomp_boot_smoke PRIVATE
            "${SMOKE_GEN}"                                  # the generated ppu_recomp.h
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/ppu"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/spu"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/memory"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/syscalls"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/platform"
            "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
        )
        target_link_libraries(ps3recomp_boot_smoke PRIVATE ps3recomp_runtime)
        set_target_properties(ps3recomp_boot_smoke PROPERTIES LINKER_LANGUAGE CXX)

        # Where the runnable image lands, so CI and a developer both say
        #   ./build/ps3recomp_boot_smoke build/smoke/smoke.elf
        message(STATUS "  Boot smoke:   ps3recomp_boot_smoke + smoke/smoke.elf")

        # The same lift again, arranged the way a port's own tree arranges one:
        # the generated ppu_recomp.h and the lifted source in one directory,
        # which is what templates/project wants for -DRECOMP_DIR. The header is
        # generated into the build tree and the source lives in the repository,
        # so a directory holding both has to be made rather than pointed at.
        #
        # This is what lets CI build the project template against a real lift
        # and run it -- the check that a port started from templates/project
        # still boots, on a platform where it can be run.
        set(SMOKE_LIFT "${SMOKE_GEN}/lift")
        set(SMOKE_LIFT_SRC
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/ppu/tests/smoke/smoke_recomp.c")
        add_custom_command(
            OUTPUT "${SMOKE_LIFT}/ppu_recomp.h" "${SMOKE_LIFT}/smoke_recomp.c"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${SMOKE_LIFT}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${SMOKE_GEN}/ppu_recomp.h" "${SMOKE_LIFT}/ppu_recomp.h"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${SMOKE_LIFT_SRC}" "${SMOKE_LIFT}/smoke_recomp.c"
            DEPENDS "${SMOKE_GEN}/ppu_recomp.h" "${SMOKE_LIFT_SRC}"
            COMMENT "Staging the smoke title's lift as a RECOMP_DIR")
        add_custom_target(ps3recomp_smoke_lift ALL
            DEPENDS "${SMOKE_LIFT}/ppu_recomp.h" "${SMOKE_LIFT}/smoke_recomp.c")
        message(STATUS "  Smoke lift:   smoke/lift (a RECOMP_DIR for templates/project)")
    endif()
endif()

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
install(TARGETS ps3recomp_runtime
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
)

install(DIRECTORY include/ps3emu
    DESTINATION include
    FILES_MATCHING PATTERN "*.h"
)

# ---------------------------------------------------------------------------
# The SPIR-V translation cache's key for the translator (rsx_shader_spirv.cpp:
# kTranslatorBuild): a hash of the translator's own source and binding plan,
# so a cache stays valid across builds and releases that did not change them,
# and one made by a release (a shipped cache/spirv) matches the players'
# builds of it. Line endings are left out of the hash: a checkout with CRLF
# keys the same. Last in this file: set_source_files_properties above
# replaces a source's definitions, this appends. Editing either file runs the
# configure again.
# ---------------------------------------------------------------------------
set(_spv_id_files
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_shader_spirv.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_shader_spirv.h")
set(_spv_id_text "")
foreach(_f IN LISTS _spv_id_files)
    file(READ "${_f}" _t)
    string(REPLACE "\r" "" _t "${_t}")
    string(APPEND _spv_id_text "${_t}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_f}")
endforeach()
string(SHA256 _spv_id "${_spv_id_text}")
string(SUBSTRING "${_spv_id}" 0 23 PS3RECOMP_SPIRV_TRANSLATOR_ID)
set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_shader_spirv.cpp"
             APPEND PROPERTY COMPILE_DEFINITIONS
             "RSX_SPIRV_TRANSLATOR_ID=\"${PS3RECOMP_SPIRV_TRANSLATOR_ID}\"")
message(STATUS "  SPIR-V cache: translator ${PS3RECOMP_SPIRV_TRANSLATOR_ID}")

# ---------------------------------------------------------------------------
# Summary
# ---------------------------------------------------------------------------
message(STATUS "")
message(STATUS "ps3recomp runtime v${PROJECT_VERSION}")
message(STATUS "  C compiler:   ${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}")
message(STATUS "  C++ compiler: ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  Build type:   ${CMAKE_BUILD_TYPE}")
message(STATUS "")
