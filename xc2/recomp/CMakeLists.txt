# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.25)
project(xc2_retail_modules LANGUAGES CXX)

set(XC2_EXEFS "" CACHE PATH "Directory containing the seven retail 3.0.1 NSO files")
if(NOT IS_DIRECTORY "${XC2_EXEFS}")
    message(FATAL_ERROR "Set XC2_EXEFS to the absolute path of your extracted 3.0.1 ExeFS.")
endif()
include(cmake/Xc2Lifter.cmake)
configure_file("${NXRECOMP_ROOT}/requirements.txt" lifter-requirements.txt COPYONLY)

# Read the same pinned game profile the lift command will use. Import IDs
# depend on the position in this list, which differs from guest load order.
execute_process(
    COMMAND "${NX_PYTHON}" -c
        "from nxrecomp.config import load_game; print(chr(10).join(f'{m.name},{m.source},{m.base:#x},{m.kind}' for m in load_game('xc2ns2').modules))"
    WORKING_DIRECTORY "${NXRECOMP_ROOT}"
    OUTPUT_VARIABLE profile OUTPUT_STRIP_TRAILING_WHITESPACE
    COMMAND_ERROR_IS_FATAL ANY)
string(REPLACE "\n" ";" modules "${profile}")
add_custom_target(xc2_modules ALL)
set(index 0)
foreach(module IN LISTS modules)
    string(REPLACE "," ";" fields "${module}")
    list(GET fields 0 name)
    list(GET fields 1 source)
    list(GET fields 2 base)
    list(GET fields 3 kind)
    set(input "${XC2_EXEFS}/${source}")
    if(NOT EXISTS "${input}" OR IS_DIRECTORY "${input}")
        message(FATAL_ERROR "ExeFS module missing: ${input}")
    endif()
    file(READ "${input}" magic LIMIT 4 HEX)
    if(NOT magic STREQUAL "4e534f30")
        message(FATAL_ERROR "Expected an NSO0 header in ${input}")
    endif()
    set(site_arg)
    set(sites "${CMAKE_CURRENT_SOURCE_DIR}/../sites/sites-${name}.txt")
    if(EXISTS "${sites}")
        set(site_arg SITES "${sites}")
    endif()
    # Keep a large retail main or sdk from becoming one enormous translation unit.
    file(SIZE "${input}" bytes)
    math(EXPR shards "1 + ${bytes} / 65536")
    nxrecomp_add_module(xc2_mod_${name} INPUT "${input}" NAME "${name}" BASE "${base}"
        INDEX "${index}" GAME xc2ns2 KIND "${kind}" SHARDS "${shards}" JOBS 1 ${site_arg})
    add_dependencies(xc2_modules xc2_mod_${name})
    math(EXPR index "${index} + 1")
endforeach()

set(runtime "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/fefw-recomp/runtime")
set(game "${runtime}/games/xc2ns2")
set(NXRT_BUILD_SHADER_CACHE ON)
option(NXRT_BUILD_AUDIO "Build SDL output for the retail SDK audio stream" ON)
option(NXRT_BUILD_INPUT "Build SDL gamepad support in the native boot executable" ON)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    option(SDL_UNIX_CONSOLE_BUILD "Allow building without X11 or Wayland development files" ON)
endif()
add_subdirectory("${runtime}/platform/posix" nxrt-posix)
add_executable(xc2_boot ../src/xc2_stub.cpp ../src/xc2_boot_posix.cpp ../src/x2_opus301.cpp
    "${game}/xc2ns2_data.cpp" "${game}/xc2ns2_core.cpp")
target_compile_definitions(xc2_boot PRIVATE XC2_MODULES_7 XC2_BUILD_STAMP="static")
target_include_directories(xc2_boot PRIVATE "${game}")
target_link_libraries(xc2_boot PRIVATE xc2_mod_rtld xc2_mod_main xc2_mod_subsdk0
    xc2_mod_subsdk1 xc2_mod_subsdk2 xc2_mod_subsdk3 xc2_mod_sdk nxrt_loader nxrt_nvn)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(xc2_boot PRIVATE atomic)
endif()
if(NXRT_BUILD_INPUT)
    target_link_libraries(xc2_boot PRIVATE nxrt_input)
    target_compile_definitions(xc2_boot PRIVATE XC2_NATIVE_INPUT=1)
endif()
if(NXRT_BUILD_AUDIO)
    target_sources(xc2_boot PRIVATE ../src/x2_audio301.cpp)
    target_link_libraries(xc2_boot PRIVATE nxrt_audio)
    target_compile_definitions(xc2_boot PRIVATE XC2_NATIVE_AUDIO=1)
endif()
install(TARGETS xc2_boot RUNTIME DESTINATION .)
install(PROGRAMS "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/run/play-arm64.py" DESTINATION . RENAME xc2-play)
