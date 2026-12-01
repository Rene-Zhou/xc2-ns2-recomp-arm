# SPDX-License-Identifier: GPL-3.0-or-later
include_guard(GLOBAL)
include(FetchContent)
if(NOT DEFINED NXRT_DEPS_DIR)
    set(NXRT_DEPS_DIR "${CMAKE_BINARY_DIR}/_deps/downloads")
endif()
# zstd: the shader preload pack (src/gfx/nvn/nvn_shaders.cpp). The library sources only (no CLI, no x86-64 assembly).
# Some proxies retain GitHub's redirect past its signed URL's expiry.
set(zstd_archive "https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz")
string(TIMESTAMP zstd_fetch_hour "%Y%m%d%H" UTC)
FetchContent_Declare(zstd
    URL "${zstd_archive}" "${zstd_archive}?download=${zstd_fetch_hour}"
    DOWNLOAD_DIR "${NXRT_DEPS_DIR}"
    URL_HASH SHA256=eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3
    SOURCE_SUBDIR none)

FetchContent_MakeAvailable(zstd)
file(GLOB NXRT_ZSTD_SOURCES "${zstd_SOURCE_DIR}/lib/common/*.c" "${zstd_SOURCE_DIR}/lib/compress/*.c" "${zstd_SOURCE_DIR}/lib/decompress/*.c")
add_library(nxrt_zstd STATIC ${NXRT_ZSTD_SOURCES})
target_include_directories(nxrt_zstd SYSTEM PUBLIC "${zstd_SOURCE_DIR}/lib")
target_compile_definitions(nxrt_zstd PRIVATE ZSTD_DISABLE_ASM)
set_target_properties(nxrt_zstd PROPERTIES C_STANDARD 11)
