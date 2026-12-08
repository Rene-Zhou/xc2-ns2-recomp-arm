# SPDX-License-Identifier: GPL-3.0-or-later
# Provides nxrecomp_add_module from the same source archive as the Windows build.
include_guard(GLOBAL)
include(FetchContent)
set(_xc2_repo "${CMAKE_CURRENT_LIST_DIR}/../../..")
file(READ "${_xc2_repo}/tools/setup/deps.lock.json" _xc2_lock)
string(JSON _count LENGTH "${_xc2_lock}" sources)
math(EXPR _last "${_count} - 1")
foreach(_i RANGE ${_last})
    string(JSON _name GET "${_xc2_lock}" sources ${_i} name)
    if(_name STREQUAL "nxrecomp")
        string(JSON _url GET "${_xc2_lock}" sources ${_i} url)
        string(JSON _sha GET "${_xc2_lock}" sources ${_i} sha256)
        break()
    endif()
endforeach()
if(NOT _name STREQUAL "nxrecomp")
    message(FATAL_ERROR "Missing nxrecomp source in deps.lock.json")
endif()

# The archive includes the retail instruction and game-profile patches.
find_program(XC2_PATCH patch REQUIRED)
# A cached GitHub release redirect can outlive its signed download URL (HTTP
# 618). Retry against the same asset with a fresh redirect. Keep the URL list
# stable across reconfiguration so an existing build reuses the verified file.
if(NOT DEFINED XC2_NXRECOMP_FETCH_TIME)
    string(TIMESTAMP _now "%s" UTC)
    set(XC2_NXRECOMP_FETCH_TIME "${_now}" CACHE INTERNAL "Initial nxrecomp fetch")
endif()
FetchContent_Declare(xc2_nxrecomp URL "${_url}" "${_url}?fetch=${XC2_NXRECOMP_FETCH_TIME}" URL_HASH "SHA256=${_sha}"
    PATCH_COMMAND "${CMAKE_COMMAND}"
        "-DPATCH_PROG=${XC2_PATCH}"
        "-DPATCH_DIR=${_xc2_repo}/tools/lifter/patches"
        -P "${_xc2_repo}/tools/lifter/apply_patches.cmake")
FetchContent_MakeAvailable(xc2_nxrecomp)
execute_process(
    COMMAND "${CMAKE_COMMAND}"
        "-DPATCH_PROG=${XC2_PATCH}"
        "-DPATCH_DIR=${_xc2_repo}/tools/lifter/patches"
        "-DSOURCE_DIR=${xc2_nxrecomp_SOURCE_DIR}"
        -P "${_xc2_repo}/tools/lifter/apply_patches.cmake"
    COMMAND_ERROR_IS_FATAL ANY)
include("${xc2_nxrecomp_SOURCE_DIR}/recomp/cmake/NxRecomp.cmake")

option(XC2_LIFT_LTO "Enable ThinLTO across lifted modules and executable" OFF)
function(xc2_enable_lift_lto target)
    if(NOT XC2_LIFT_LTO)
        return()
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "^(AppleClang|Clang)$")
        set(flag -flto=thin)
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        set(flag -flto)
    else()
        return()
    endif()
    target_compile_options("${target}" PRIVATE "${flag}")
    # Static archives also pass the flag to their final executable link.
    target_link_options("${target}" PUBLIC "${flag}")
endfunction()

# Apply these settings to the generated C++ only. The pinned SDK puts -O1
# after the toolchain flags, including in already-populated build directories.
function(xc2_configure_lifted_target target)
    cmake_parse_arguments(PARSE_ARGV 1 _arg "" "BASE" "")
    get_target_property(flags "${target}" COMPILE_OPTIONS)
    list(TRANSFORM flags REPLACE "^-O1$" "$<$<CONFIG:>:-O1>")
    set_property(TARGET "${target}" PROPERTY COMPILE_OPTIONS "${flags}")
    get_filename_component(recomp_dir "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
    target_compile_definitions("${target}" PRIVATE NXRT_LIFT_INLINE_INDIRECT)
    if(DEFINED _arg_BASE)
        target_compile_definitions("${target}" PRIVATE "NXRT_LIFT_MODULE_BASE=${_arg_BASE}ull")
    endif()
    target_compile_options("${target}" PRIVATE
        -include "${recomp_dir}/../../third_party/fefw-recomp/runtime/include/nxrt/flat_dispatch.h")
    xc2_enable_lift_lto("${target}")
endfunction()
