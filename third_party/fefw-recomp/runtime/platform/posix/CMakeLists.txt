# SPDX-License-Identifier: GPL-3.0-or-later
set(nxrt_root "${CMAKE_CURRENT_SOURCE_DIR}/../..")
enable_language(ASM)
include(sources.cmake)
add_library(nxrt_memory STATIC ${nxrt_memory_sources})
target_compile_features(nxrt_memory PUBLIC cxx_std_20)
target_include_directories(nxrt_memory PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../../include")

if(APPLE)
    set(_nxrt_probe_src "${CMAKE_CURRENT_BINARY_DIR}/nxrt_guest_reserve_probe.cpp")
    file(WRITE "${_nxrt_probe_src}" [=[
#include <cstdint>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <sys/mman.h>

int main() {
    unsigned long len = 0;
    void* seg = getsegmentdata(&_mh_execute_header, "__NXRT_GUEST", &len);
    const auto expected = 0x7000000000ull + static_cast<uint64_t>(_dyld_get_image_vmaddr_slide(0));
    if (!seg || len != 0x1000000000ul || reinterpret_cast<uint64_t>(seg) != expected) return 2;
    if (mprotect(seg, len, PROT_NONE) != 0) return 3;
    void* p = mmap(reinterpret_cast<void*>(expected + 0x100000000ull), 0x4000,
                   PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) return 4;
    *static_cast<volatile int*>(p) = 1;
    return *static_cast<volatile int*>(p) == 1 ? 0 : 5;
}
]=])

    set(_nxrt_guest_opts_no_huge_prot_none
        "LINKER:-u,_nxrt_guest_reserve"
        "LINKER:-no_huge"
        "LINKER:-segaddr,__NXRT_GUEST,0x7000000000"
        "LINKER:-segprot,__NXRT_GUEST,rw,-")
    set(_nxrt_guest_opts_no_huge_default_prot
        "LINKER:-u,_nxrt_guest_reserve"
        "LINKER:-no_huge"
        "LINKER:-segaddr,__NXRT_GUEST,0x7000000000")
    set(_nxrt_guest_opts_prot_none
        "LINKER:-u,_nxrt_guest_reserve"
        "LINKER:-segaddr,__NXRT_GUEST,0x7000000000"
        "LINKER:-segprot,__NXRT_GUEST,rw,-")
    set(_nxrt_guest_opts_default_prot
        "LINKER:-u,_nxrt_guest_reserve"
        "LINKER:-segaddr,__NXRT_GUEST,0x7000000000")

    set(_nxrt_guest_winner "")
    set(_nxrt_guest_bins "")

    if(CMAKE_CROSSCOMPILING)
        foreach(_name IN ITEMS no_huge_prot_none prot_none)
            try_compile(NXRT_DARWIN_GUEST_SEG_COMPILE_${_name}
                SOURCES "${_nxrt_probe_src}" "${nxrt_darwin_memory_sources}"
                CXX_STANDARD 11
                LINK_OPTIONS ${_nxrt_guest_opts_${_name}}
                OUTPUT_VARIABLE _compile_out)
            if(NXRT_DARWIN_GUEST_SEG_COMPILE_${_name})
                set(_nxrt_guest_winner "${_name}")
                break()
            endif()
        endforeach()
    else()
        set(_nxrt_first_built_bin "")
        foreach(_name IN ITEMS no_huge_prot_none no_huge_default_prot prot_none default_prot)
            set(_probe_bin "${CMAKE_CURRENT_BINARY_DIR}/nxrt_guest_reserve_probe_${_name}")
            file(REMOVE "${_probe_bin}")
            try_run(NXRT_DARWIN_GUEST_SEG_RUN_${_name} NXRT_DARWIN_GUEST_SEG_COMPILE_${_name}
                SOURCES "${_nxrt_probe_src}" "${nxrt_darwin_memory_sources}"
                CXX_STANDARD 11
                LINK_OPTIONS ${_nxrt_guest_opts_${_name}}
                COPY_FILE "${_probe_bin}"
                COMPILE_OUTPUT_VARIABLE _compile_out
                RUN_OUTPUT_VARIABLE _run_out)
            if(EXISTS "${_probe_bin}")
                list(APPEND _nxrt_guest_bins "${_probe_bin}")
                if(NOT _nxrt_first_built_bin)
                    set(_nxrt_first_built_bin "${_probe_bin}")
                endif()
            endif()
            if(NXRT_DARWIN_GUEST_SEG_COMPILE_${_name} AND "${NXRT_DARWIN_GUEST_SEG_RUN_${_name}}" STREQUAL "0")
                set(_nxrt_guest_winner "${_name}")
                break()
            endif()
        endforeach()
    endif()

    if(_nxrt_guest_winner)
        target_sources(nxrt_memory PRIVATE ${nxrt_darwin_memory_sources})
        # Pull the zero-fill section out of the static archive in every executable.
        target_link_options(nxrt_memory INTERFACE ${_nxrt_guest_opts_${_nxrt_guest_winner}})
        message(STATUS "nxrt_memory: Darwin __NXRT_GUEST enabled (${_nxrt_guest_winner})")
    else()
        message(STATUS "nxrt_memory: Darwin __NXRT_GUEST disabled on this toolchain/OS; falling back to runtime vm_allocate")
        if(NOT CMAKE_CROSSCOMPILING AND _nxrt_first_built_bin)
            find_program(_nxrt_otool otool)
            if(_nxrt_otool)
                execute_process(
                    COMMAND "${_nxrt_otool}" -l "${_nxrt_first_built_bin}"
                    OUTPUT_VARIABLE _otool_out
                    ERROR_QUIET)
                string(REGEX MATCHALL "[^\n]*(cmd LC_SEGMENT_64|segname|vmaddr|vmsize|fileoff|filesize|maxprot|initprot|flags)[^\n]*" _seg_lines "${_otool_out}")
                string(JOIN "\n" _seg_summary ${_seg_lines})
                message(STATUS "nxrt_memory: probe Mach-O segments (${_nxrt_first_built_bin}):\n${_seg_summary}")
            endif()
        endif()
    endif()

    foreach(_bin IN LISTS _nxrt_guest_bins)
        file(REMOVE "${_bin}")
    endforeach()
endif()

add_library(nxrt_loader STATIC ${nxrt_loader_sources})
target_include_directories(nxrt_loader PUBLIC "${NXRECOMP_ROOT}/include")
target_link_libraries(nxrt_loader PUBLIC nxrt_memory ${CMAKE_DL_LIBS})

find_package(Threads REQUIRED)
target_link_libraries(nxrt_loader PUBLIC Threads::Threads)

option(NXRT_BUILD_MEDIA "Decode Switch 2 movies with dav1d and Vorbis" OFF)
if(NXRT_BUILD_MEDIA)
    include(media.cmake)
endif()

option(NXRT_BUILD_AUDIO "Build native SDL audio output" OFF)
option(NXRT_BUILD_INPUT "Build native SDL controller input" OFF)
option(NXRT_BUILD_GRAPHICS "Build the native Vulkan device" OFF)

# The headless write-watch test builds the same page scanner as the renderer.
function(nxrt_use_write_watch target)
    include(FetchContent)
    FetchContent_Declare(xxhash
        URL https://codeload.github.com/Cyan4973/xxHash/tar.gz/refs/tags/v0.8.3
        URL_HASH SHA256=aae608dfe8213dfd05d909a57718ef82f30722c392344583d3f39050c7f29a80
        SOURCE_SUBDIR none)
    FetchContent_MakeAvailable(xxhash)
    set_property(SOURCE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/write_watch.cpp" TARGET_DIRECTORY ${target}
        APPEND PROPERTY INCLUDE_DIRECTORIES "${xxhash_SOURCE_DIR}")
endfunction()
if(NXRT_BUILD_AUDIO OR NXRT_BUILD_INPUT OR NXRT_BUILD_GRAPHICS)
    include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/sdl.cmake")
endif()
if(NXRT_BUILD_INPUT OR NXRT_BUILD_GRAPHICS)
    add_library(nxrt_platform STATIC ${nxrt_platform_sources})
    target_link_libraries(nxrt_platform PUBLIC nxrt_loader PRIVATE SDL3::SDL3-static)
endif()
option(NXRT_BUILD_SHADER_CACHE "Build the runtime reader for translated NVN shaders" OFF)
if(NXRT_BUILD_SHADER_CACHE OR NXRT_BUILD_GRAPHICS)
    enable_language(C)
    include("${nxrt_root}/cmake/zstd.cmake")
    include("${nxrt_root}/cmake/vulkan.cmake")
    add_library(nxrt_shader_cache STATIC ${nxrt_shader_cache_sources})
    target_include_directories(nxrt_shader_cache PUBLIC "${nxrt_root}/src/gfx/nvn")
    target_link_libraries(nxrt_shader_cache PUBLIC nxrt_loader PRIVATE nxrt_zstd)
    add_library(nxrt_nvn STATIC ${nxrt_nvn_sources})
    target_include_directories(nxrt_nvn PUBLIC "${nxrt_root}/src/gfx/nvn/third_party" "${nxrt_root}/../tools/tiling/include" PRIVATE "${nxrt_root}/src/gfx")
    target_link_libraries(nxrt_nvn PUBLIC nxrt_shader_cache nxrt_volk)
endif()
if(NXRT_BUILD_GRAPHICS)
    FetchContent_Declare(astcenc
        URL https://codeload.github.com/ARM-software/astc-encoder/tar.gz/refs/tags/5.7.0
        URL_HASH SHA256=7c1b28ece59c9c2737e297123a9910c1c548676c7aed87a09d5734e2fa7bdaf0
        DOWNLOAD_DIR "${NXRT_DEPS_DIR}" SOURCE_SUBDIR none)
    FetchContent_MakeAvailable(astcenc)
    include("${nxrt_root}/../tools/textures/cmake/a2b_cpp.cmake")
    a2b_add_cpp_library(nxrt_astc2bc7 "${astcenc_SOURCE_DIR}")
    include(replay.cmake)
    add_library(nxrt_graphics STATIC ${nxrt_graphics_sources} ${nxrt_replay_sources})
    option(NXRT_NVN_CAPTURE_COUNTERS "Count staged input preparation, reuse and shadow-chunk prefetches" OFF)
    if(NXRT_NVN_CAPTURE_COUNTERS)
        target_compile_definitions(nxrt_graphics PRIVATE NXRT_NVN_CAPTURE_COUNTERS)
    endif()
    nxrt_use_write_watch(nxrt_graphics)
    target_include_directories(nxrt_graphics PRIVATE "${nxrt_root}/src/gfx")
    target_link_libraries(nxrt_graphics PUBLIC nxrt_platform nxrt_volk nxrt_nvn nxrt_astc2bc7 PRIVATE nxrt_vma SDL3::SDL3-static)
endif()
if(NXRT_BUILD_INPUT OR NXRT_BUILD_GRAPHICS)
    add_library(nxrt_input STATIC ${nxrt_input_sources})
    target_include_directories(nxrt_input PRIVATE "${nxrt_root}/src/gfx")
    target_link_libraries(nxrt_input PUBLIC nxrt_platform PRIVATE SDL3::SDL3-static)
endif()
if(NXRT_BUILD_AUDIO OR NXRT_BUILD_GRAPHICS)
    add_library(nxrt_audio STATIC ${nxrt_audio_sources})
    target_link_libraries(nxrt_audio PUBLIC nxrt_loader PRIVATE SDL3::SDL3-static)
endif()
if(NXRT_BUILD_GRAPHICS)
    include("${nxrt_root}/cmake/imgui.cmake")
    include(play.cmake)
    set(menu_fonts "${CMAKE_CURRENT_BINARY_DIR}/menu_fonts.inc")
    set(font_dir "${nxrt_root}/assets/fonts")
    add_custom_command(OUTPUT "${menu_fonts}"
        COMMAND "${CMAKE_COMMAND}" "-Dfont_dir=${font_dir}" "-Doutput=${menu_fonts}" -P "${nxrt_root}/cmake/menu_fonts.cmake"
        DEPENDS "${nxrt_root}/cmake/menu_fonts.cmake" "${font_dir}/SkyMenu.ttf"
                "${font_dir}/SkyMenuItalic.ttf" "${font_dir}/SkyMenuHan.otf" VERBATIM)
    add_library(nxrt_play STATIC ${nxrt_play_sources} "${menu_fonts}")
    target_include_directories(nxrt_play PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_include_directories(nxrt_play PUBLIC "${nxrt_root}/src/gfx/play" PRIVATE "${nxrt_root}/src/gfx")
    target_link_libraries(nxrt_play PUBLIC nxrt_graphics SDL3::SDL3-static PRIVATE nxrt_input nxrt_audio nxrt_imgui)
endif()
