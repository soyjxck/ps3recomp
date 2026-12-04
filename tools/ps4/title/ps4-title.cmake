# ps3recomp - a PlayStation 4 title of this runtime.
#
# Include from a project configured with cmake/toolchains/ps4.cmake, after
# ps4-kit's ps4-kit.cmake and after the runtime has been added
# (add_subdirectory of this repository):
#
#   include($ENV{PS4_KIT}/ps4-kit.cmake)
#   add_subdirectory(<ps3recomp> runtime)
#   include(<ps3recomp>/tools/ps4/title/ps4-title.cmake)
#   add_executable(mytitle ...)
#   ps3recomp_ps4_title(mytitle TITLE_ID ABCD00001 NAME "My Title" DATA_NAME mytitle)
#
# The target is linked with the runtime, the kit's RADV and presenter, and the
# kit's own runtime; eboot.bin is made as the kit makes it
# (<binary dir>/<target>_eboot/eboot.bin, with the kit's check of its
# segments). <target>_pkg packages it: <binary dir>/pkg/<content id>.pkg, with
# eboot.bin read back out of the package and compared (package.sh).
#
#   TITLE_ID    four capitals and five digits
#   NAME        what the home screen shows
#   VERSION     XX.YY (default 00.01)
#   DATA_NAME   the title's folder is /data/<DATA_NAME>: the name it gives
#               ps3_console_init, where the kit's crash log goes too
#   ICON        a 512x512 PNG (default: the kit sample's)
#   BIG_IMAGE   the program fills the pool the system loads it from (a
#               recompiled game's does): see ps4_title.c
#   FLEXIBLE_MB the title's flexible memory in MiB, asked for in the
#               program (default: the system's): see ps4_title.c

set(_ps3recomp_ps4_title_dir ${CMAKE_CURRENT_LIST_DIR})

function(ps3recomp_ps4_title target)
    cmake_parse_arguments(PARSE_ARGV 1 T "BIG_IMAGE" "TITLE_ID;NAME;VERSION;DATA_NAME;ICON;FLEXIBLE_MB" "")
    if(T_FLEXIBLE_MB AND NOT T_FLEXIBLE_MB MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "ps3recomp_ps4_title(${target}): FLEXIBLE_MB is a number of MiB")
    endif()
    if(NOT T_TITLE_ID OR NOT T_NAME OR NOT T_DATA_NAME)
        message(FATAL_ERROR "ps3recomp_ps4_title(${target}): TITLE_ID, NAME and DATA_NAME are required")
    endif()
    if(NOT T_VERSION)
        set(T_VERSION 00.01)
    endif()
    if(NOT T_ICON)
        set(T_ICON ${PS4_KIT_DIR}/samples/kit-test/sce_sys/icon0.png)
    endif()

    # What the kit reads of a title before main(): one object of its own a
    # target, since each title has its own values.
    add_library(${target}_ps4title OBJECT ${_ps3recomp_ps4_title_dir}/ps4_title.c)
    target_include_directories(${target}_ps4title PRIVATE ${PS4_KIT_DIR}/runtime)
    target_compile_definitions(${target}_ps4title PRIVATE
        "PS4_TITLE_DATA_DIR=\"/data/${T_DATA_NAME}\"" "PS4_TITLE_TAG=\"${T_DATA_NAME}\""
        $<$<BOOL:${T_BIG_IMAGE}>:PS4_TITLE_BIG_IMAGE=1>
        $<$<BOOL:${T_FLEXIBLE_MB}>:PS4_TITLE_FLEXIBLE_MB=${T_FLEXIBLE_MB}>)
    target_compile_options(${target}_ps4title PRIVATE -O2)

    set_target_properties(${target} PROPERTIES LINKER_LANGUAGE CXX)   # glslang, the kit's runtime
    target_link_libraries(${target} PRIVATE ps3recomp_runtime ${target}_ps4title)
    # The console's services the runtime's PS4 host calls (ps4_sys.h).
    target_link_libraries(${target} PRIVATE -lScePad -lSceAudioOut -lSceUserService)
    ps4_kit_link_mesa(${target})
    ps4_kit_app(${target})

    string(TOUPPER "${T_DATA_NAME}" _label)
    string(REGEX REPLACE "[^A-Z0-9]" "" _label "${_label}")
    add_custom_target(${target}_pkg
        COMMAND bash ${_ps3recomp_ps4_title_dir}/package.sh
                --eboot ${CMAKE_CURRENT_BINARY_DIR}/${target}_eboot/eboot.bin
                --title-id ${T_TITLE_ID} --name "${T_NAME}" --version ${T_VERSION} --label "${_label}"
                --icon ${T_ICON} --work ${CMAKE_CURRENT_BINARY_DIR}/${target}_pkgwork
                --out ${CMAKE_CURRENT_BINARY_DIR}/pkg
        DEPENDS ${target}_eboot
        VERBATIM)
endfunction()
