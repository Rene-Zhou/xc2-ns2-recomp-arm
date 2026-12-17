# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.25)
project(xc2_shader_tools LANGUAGES NONE)

# The self-contained apphost and its native libraries must match the player.
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
    set(rid osx-arm64)
elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    set(rid linux-arm64)
else()
    message(FATAL_ERROR "This project packages the Linux and macOS Arm64 shader tools.")
endif()
set(XC2_SHADER_RID "${rid}" CACHE STRING "Target .NET runtime identifier")
if(NOT XC2_SHADER_RID MATCHES "^(linux|osx)-arm64$")
    message(FATAL_ERROR "XC2_SHADER_RID must be linux-arm64 or osx-arm64")
endif()

include(FetchContent)
get_filename_component(repo "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(lock_file "${repo}/tools/setup/deps.lock.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${lock_file}")
file(READ "${lock_file}" lock)
string(JSON count LENGTH "${lock}" sources)
math(EXPR last "${count} - 1")
foreach(i RANGE ${last})
    string(JSON name GET "${lock}" sources ${i} name)
    if(name STREQUAL "ryubing")
        string(JSON archive GET "${lock}" sources ${i} url)
        string(JSON sha GET "${lock}" sources ${i} sha256)
        break()
    endif()
endforeach()
if(NOT sha)
    message(FATAL_ERROR "Missing ryubing source in deps.lock.json")
endif()
set(XC2_RYUBING_ARCHIVE "" CACHE FILEPATH "Local copy of the locked Ryubing source archive")
if(XC2_RYUBING_ARCHIVE)
    set(archive "${XC2_RYUBING_ARCHIVE}")
endif()
find_program(dotnet dotnet REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
FetchContent_Declare(ryubing URL "${archive}" URL_HASH "SHA256=${sha}" SOURCE_SUBDIR unused)
FetchContent_MakeAvailable(ryubing)

set(shaders "${repo}/third_party/fefw-recomp/tools/shaders")
set(stage "${CMAKE_CURRENT_BINARY_DIR}/src")
# Only copy build inputs. Publishing in the checkout could pull stale obj
# sources into the SDK's implicit compile glob.
file(GLOB_RECURSE inputs RELATIVE "${shaders}" CONFIGURE_DEPENDS
    "${shaders}/harness/*.cs" "${shaders}/harness/*.csproj" "${shaders}/harness/*.props"
    "${shaders}/harness/*.patch" "${shaders}/ampere/frontend/*.cs"
    "${shaders}/ampere/decoder/*.cs" "${shaders}/ampere/decoder/*.csproj")
list(FILTER inputs EXCLUDE REGEX "/(obj|bin|tool)/")
configure_file("${shaders}/scripts/apply_patch.py" "${stage}/scripts/apply_patch.py" COPYONLY)
set(deps "${stage}/scripts/apply_patch.py")
foreach(input IN LISTS inputs)
    configure_file("${shaders}/${input}" "${stage}/${input}" COPYONLY)
    list(APPEND deps "${stage}/${input}")
endforeach()
string(JSON sdk GET "${lock}" toolchain dotnet version)
file(WRITE "${stage}/global.json" "{\"sdk\":{\"version\":\"${sdk}\",\"rollForward\":\"disable\"}}\n")
set(publish "${CMAKE_CURRENT_BINARY_DIR}/publish")
set(manifest "${CMAKE_CURRENT_BINARY_DIR}/published-files.txt")
# MSBuild resolves relative project references from the physical working directory.
# Use the same paths for restore and publish when the build is under a symlink.
file(REAL_PATH "${ryubing_SOURCE_DIR}/src" ryu_src)
add_custom_command(OUTPUT "${publish}/spirv_harness" "${manifest}"
    COMMAND "${dotnet}" publish harness/SpirvHarness.csproj
        -c Release -r "${XC2_SHADER_RID}" --self-contained true --output "${publish}"
        "-p:ArmPackageManifest=${manifest}" "-p:RyuSrc=${ryu_src}/" "-p:PatchPython=${Python3_EXECUTABLE}" -p:DebugType=None -p:DebugSymbols=false
    WORKING_DIRECTORY "${stage}"
    DEPENDS ${deps} "${lock_file}" VERBATIM)
add_custom_target(shader_tools ALL DEPENDS "${publish}/spirv_harness" "${manifest}")

configure_file(install_harness.cmake.in install_harness.cmake @ONLY)
install(SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/install_harness.cmake")
file(REAL_PATH "${dotnet}" dotnet_path)
get_filename_component(dotnet_root "${dotnet_path}" DIRECTORY)
install(FILES "${dotnet_root}/LICENSE.txt" "${dotnet_root}/ThirdPartyNotices.txt" DESTINATION licenses/dotnet)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/cache/ard_index.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/cache/build_cache.py" "${CMAKE_CURRENT_SOURCE_DIR}/cache/extract_embedded.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/cache/pack.py" DESTINATION tools/shader/cache)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/patch_ds_samplers.py" DESTINATION tools/shader)
install(FILES "${repo}/LICENSE" "${repo}/LICENSE.nxnative.MIT" "${repo}/THIRD_PARTY_NOTICES.md" DESTINATION .)
install(FILES "${repo}/licenses/OFL-1.1.txt" DESTINATION licenses)
install(DIRECTORY "${shaders}/licenses/" DESTINATION licenses/shaders)

# The player builds the game-derived static libraries outside this payload.
install(FILES "${repo}/xc2/recomp/CMakeLists.txt" DESTINATION xc2/recomp)
install(FILES "${repo}/xc2/recomp/cmake/Xc2Lifter.cmake" DESTINATION xc2/recomp/cmake)
install(FILES "${repo}/xc2/sites/sites-main.txt" "${repo}/xc2/sites/sites-sdk.txt"
    "${repo}/xc2/sites/sites-rtld.txt" DESTINATION xc2/sites)
install(FILES "${lock_file}" "${repo}/tools/setup/xc2_setup.py" DESTINATION tools/setup)
file(GLOB _lifter_patches CONFIGURE_DEPENDS
    "${repo}/tools/lifter/patches/000[3-9]-*.patch"
    "${repo}/tools/lifter/patches/00[1-9][0-9]-*.patch")
install(FILES "${repo}/tools/lifter/apply_patches.cmake" DESTINATION tools/lifter)
install(FILES ${_lifter_patches} DESTINATION tools/lifter/patches)
install(FILES "${repo}/docs/ARM64.md" DESTINATION docs)

# Install only the inputs to the native player build.
set(vendor third_party/fefw-recomp)
set(nxrt_root "${repo}/${vendor}/runtime")
include("${nxrt_root}/platform/posix/sources.cmake")
include("${nxrt_root}/platform/posix/media_sources.cmake")
include("${nxrt_root}/platform/posix/replay.cmake")
include("${nxrt_root}/platform/posix/play.cmake")
install(DIRECTORY "${nxrt_root}/../tools/textures/cmake" "${nxrt_root}/../tools/textures/include"
    "${nxrt_root}/../tools/textures/src" "${nxrt_root}/../tools/textures/licenses" DESTINATION "${vendor}/tools/textures")
install(DIRECTORY "${nxrt_root}/../tools/tiling/include" "${nxrt_root}/../tools/tiling/licenses"
    DESTINATION "${vendor}/tools/tiling")
foreach(source IN LISTS nxrt_memory_sources nxrt_darwin_memory_sources nxrt_loader_sources nxrt_audio_sources nxrt_input_sources nxrt_graphics_sources nxrt_replay_sources nxrt_play_sources nxrt_menu_inputs nxrt_media_sources nxrt_platform_sources nxrt_shader_cache_sources nxrt_nvn_sources)
    file(RELATIVE_PATH relative "${repo}" "${source}")
    cmake_path(GET relative PARENT_PATH directory)
    install(FILES "${source}" DESTINATION "${directory}")
endforeach()
install(DIRECTORY "${nxrt_root}/include/" DESTINATION "${vendor}/runtime/include" FILES_MATCHING PATTERN "*.h")
install(DIRECTORY "${nxrt_root}/src/" DESTINATION "${vendor}/runtime/src" FILES_MATCHING
    PATTERN "*.h" PATTERN "*.inc" PATTERN "*.inl")
install(DIRECTORY "${nxrt_root}/platform/posix/" DESTINATION "${vendor}/runtime/platform/posix"
    FILES_MATCHING PATTERN "*.h")
install(FILES "${nxrt_root}/third_party/nvidia_nis/NIS_Config.h" "${nxrt_root}/third_party/nvidia_nis/LICENSE.txt"
    DESTINATION "${vendor}/runtime/third_party/nvidia_nis")
install(FILES "${nxrt_root}/third_party/ffx_fsr1/LICENSE.txt" DESTINATION "${vendor}/runtime/third_party/ffx_fsr1")
install(FILES "${nxrt_root}/third_party/dav1d/COPYING" DESTINATION "${vendor}/runtime/third_party/dav1d")
install(FILES "${nxrt_root}/THIRD_PARTY_NOTICES.md" DESTINATION "${vendor}/runtime")
install(FILES "${nxrt_root}/cmake/sdl.cmake" "${nxrt_root}/cmake/vulkan.cmake" "${nxrt_root}/cmake/zstd.cmake" "${nxrt_root}/cmake/imgui.cmake" DESTINATION "${vendor}/runtime/cmake")
install(FILES "${nxrt_root}/platform/posix/CMakeLists.txt" "${nxrt_root}/platform/posix/sources.cmake"
    "${nxrt_root}/platform/posix/replay.cmake" "${nxrt_root}/platform/posix/play.cmake"
    "${nxrt_root}/platform/posix/media.cmake" "${nxrt_root}/platform/posix/media_sources.cmake"
    DESTINATION "${vendor}/runtime/platform/posix")
install(FILES "${nxrt_root}/games/xc2ns2/xc2ns2_game.h" "${nxrt_root}/games/xc2ns2/xc2ns2_core.cpp"
    "${nxrt_root}/games/xc2ns2/xc2ns2_data.cpp" DESTINATION "${vendor}/runtime/games/xc2ns2")
install(FILES "${repo}/${vendor}/MODIFICATIONS.md" "${repo}/${vendor}/LICENSE" DESTINATION "${vendor}")
install(FILES "${repo}/xc2/src/xc2_stub.cpp" "${repo}/xc2/src/xc2_boot_posix.cpp"
    "${repo}/xc2/src/xc2_press_posix.h" "${repo}/xc2/src/xc2_play_posix.h"
    "${repo}/xc2/src/xc2_modules.h" "${repo}/xc2/src/xc2_sdk_boot.h"
    "${repo}/xc2/src/xc2_hooks_301.h" "${repo}/xc2/src/x2_opus301.cpp" "${repo}/xc2/src/x2_audio301.cpp" DESTINATION xc2/src)
install(FILES "${repo}/tools/run/play-arm64.py" DESTINATION tools/run)
install(FILES "${repo}/tools/setup/README.md" DESTINATION tools/setup)

set(CPACK_PACKAGE_NAME "xc2-arm64-tools")
set(CPACK_PACKAGE_VERSION "0.1.0")
string(REPLACE "osx-" "macos-" package_target "${XC2_SHADER_RID}")
set(CPACK_PACKAGE_FILE_NAME "${CPACK_PACKAGE_NAME}-${package_target}")
set(CPACK_PACKAGE_CHECKSUM SHA256)
set(CPACK_GENERATOR TGZ)
include(CPack)
