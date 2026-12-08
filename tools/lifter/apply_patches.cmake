# SPDX-License-Identifier: GPL-3.0-or-later
# Idempotently apply Arm64 recompiler patches (0003+) to an unpacked nxrecomp source tree.
# Note: 0001 and 0002 are already baked into the pinned nxrecomp release archive in deps.lock.json.

if(NOT DEFINED PATCH_PROG OR NOT PATCH_PROG)
    message(FATAL_ERROR "apply_patches.cmake requires -DPATCH_PROG=<path to patch>")
endif()
if(NOT DEFINED PATCH_DIR OR NOT IS_DIRECTORY "${PATCH_DIR}")
    message(FATAL_ERROR "apply_patches.cmake requires -DPATCH_DIR=<path to tools/lifter/patches>")
endif()
if(NOT DEFINED SOURCE_DIR OR "${SOURCE_DIR}" STREQUAL "")
    set(SOURCE_DIR "${CMAKE_CURRENT_BINARY_DIR}")
endif()

file(GLOB _patches_single "${PATCH_DIR}/000[3-9]-*.patch")
file(GLOB _patches_multi "${PATCH_DIR}/00[1-9][0-9]-*.patch")
set(_patches ${_patches_single} ${_patches_multi})
list(SORT _patches)

set(_stamp_dir "${SOURCE_DIR}/.nxrecomp_patches")
file(MAKE_DIRECTORY "${_stamp_dir}")

foreach(_patch IN LISTS _patches)
    get_filename_component(_name "${_patch}" NAME)
    file(SHA256 "${_patch}" _want_sha)
    set(_sha_file "${_stamp_dir}/${_name}.sha256")
    set(_saved_patch "${_stamp_dir}/${_name}")

    set(_already_applied FALSE)
    if(EXISTS "${_sha_file}")
        file(READ "${_sha_file}" _have_sha)
        string(STRIP "${_have_sha}" _have_sha)
        if("${_have_sha}" STREQUAL "${_want_sha}")
            continue()
        endif()
        if(EXISTS "${_saved_patch}")
            execute_process(
                COMMAND "${PATCH_PROG}" -p1 -R -i "${_saved_patch}"
                WORKING_DIRECTORY "${SOURCE_DIR}"
                RESULT_VARIABLE _rev_rc)
            if(NOT _rev_rc EQUAL 0)
                message(FATAL_ERROR "Failed to reverse outdated ${_name} in ${SOURCE_DIR}; clean the build _deps directory and reconfigure.")
            endif()
        endif()
    elseif(_name STREQUAL "0003-native-arm64-build.patch")
        # Earlier builds applied 0003 directly. Check every hunk without
        # changing the tree or letting patch guess the opposite direction.
        execute_process(
            COMMAND "${PATCH_PROG}" --dry-run -f -F 0 -R -p1 -i "${_patch}"
            WORKING_DIRECTORY "${SOURCE_DIR}"
            RESULT_VARIABLE _reverse_check OUTPUT_QUIET ERROR_QUIET)
        if(_reverse_check EQUAL 0)
            set(_already_applied TRUE)
        else()
            execute_process(
                COMMAND "${PATCH_PROG}" --dry-run -f -F 0 -p1 -i "${_patch}"
                WORKING_DIRECTORY "${SOURCE_DIR}"
                COMMAND_ERROR_IS_FATAL ANY)
        endif()
    endif()

    if(NOT _already_applied)
        execute_process(
            COMMAND "${PATCH_PROG}" -f -p1 -i "${_patch}"
            WORKING_DIRECTORY "${SOURCE_DIR}"
            RESULT_VARIABLE _rc)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "Failed to apply ${_name} (exit ${_rc}) in ${SOURCE_DIR}")
        endif()
    endif()
    file(COPY_FILE "${_patch}" "${_saved_patch}")
    file(WRITE "${_sha_file}" "${_want_sha}\n")
endforeach()
