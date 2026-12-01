# SPDX-License-Identifier: GPL-3.0-or-later
set(nxrt_root "${CMAKE_CURRENT_SOURCE_DIR}/../..")
include(sources.cmake)
add_library(nxrt_memory STATIC ${nxrt_memory_sources})
target_compile_features(nxrt_memory PUBLIC cxx_std_20)
target_include_directories(nxrt_memory PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../../include")

add_library(nxrt_loader STATIC ${nxrt_loader_sources})
target_include_directories(nxrt_loader PUBLIC "${NXRECOMP_ROOT}/include")
target_link_libraries(nxrt_loader PUBLIC nxrt_memory ${CMAKE_DL_LIBS})

find_package(Threads REQUIRED)
target_link_libraries(nxrt_loader PUBLIC Threads::Threads)

option(NXRT_BUILD_AUDIO "Build native SDL audio output" OFF)
if(NXRT_BUILD_AUDIO)
    include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/sdl.cmake")
    add_library(nxrt_audio STATIC ${nxrt_audio_sources})
    target_link_libraries(nxrt_audio PUBLIC nxrt_loader PRIVATE SDL3::SDL3-static)
endif()
