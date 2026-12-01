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
add_custom_command(OUTPUT "${publish}/spirv_harness"
    COMMAND "${dotnet}" publish "${stage}/harness/SpirvHarness.csproj"
        -c Release -r "${XC2_SHADER_RID}" --self-contained true --output "${publish}"
        "-p:RyuSrc=${ryubing_SOURCE_DIR}/src/" "-p:PatchPython=${Python3_EXECUTABLE}" -p:DebugType=None -p:DebugSymbols=false
    WORKING_DIRECTORY "${stage}"
    DEPENDS ${deps} "${lock_file}" VERBATIM)
add_custom_target(shader_tools ALL DEPENDS "${publish}/spirv_harness")

install(DIRECTORY "${publish}/" DESTINATION tools/spirv_harness USE_SOURCE_PERMISSIONS)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/cache/ard_index.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/cache/build_cache.py" "${CMAKE_CURRENT_SOURCE_DIR}/cache/extract_embedded.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/cache/pack.py" DESTINATION tools/shader/cache)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/patch_ds_samplers.py" DESTINATION tools/shader)
install(FILES "${repo}/LICENSE" "${repo}/THIRD_PARTY_NOTICES.md" DESTINATION .)
install(DIRECTORY "${shaders}/licenses/" DESTINATION licenses/shaders)

# The player builds the game-derived static libraries outside this payload.
install(FILES "${repo}/xc2/recomp/CMakeLists.txt" DESTINATION xc2/recomp)
install(FILES "${repo}/xc2/recomp/cmake/Xc2Lifter.cmake" DESTINATION xc2/recomp/cmake)
install(FILES "${repo}/xc2/sites/sites-main.txt" "${repo}/xc2/sites/sites-sdk.txt"
    "${repo}/xc2/sites/sites-rtld.txt" DESTINATION xc2/sites)
install(FILES "${lock_file}" "${repo}/tools/setup/xc2_setup.py" DESTINATION tools/setup)
install(FILES "${repo}/tools/lifter/patches/0003-native-arm64-build.patch" DESTINATION tools/lifter/patches)
install(FILES "${repo}/docs/ARM64.md" DESTINATION docs)

set(CPACK_PACKAGE_NAME "xc2-arm64-tools")
set(CPACK_PACKAGE_VERSION "0.1.0")
set(CPACK_PACKAGE_FILE_NAME "${CPACK_PACKAGE_NAME}-${XC2_SHADER_RID}")
set(CPACK_GENERATOR TGZ)
include(CPack)
