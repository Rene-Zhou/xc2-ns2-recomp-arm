# SPDX-License-Identifier: GPL-3.0-or-later
add_library(nxrt_memory STATIC memory.cpp ../../src/mem/vm_map.cpp)
target_compile_features(nxrt_memory PUBLIC cxx_std_20)
target_include_directories(nxrt_memory PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../../include")

set(nxrt_src "${CMAKE_CURRENT_SOURCE_DIR}/../../src")
add_library(nxrt_loader STATIC
    "${nxrt_src}/loader/module.cpp"
    "${nxrt_src}/loader/nso.cpp"
    "${nxrt_src}/core/dispatch.cpp"
    "${nxrt_src}/core/guest_calls.cpp"
    "${nxrt_src}/core/hooks.cpp"
    "${nxrt_src}/eh/catch_call.cpp"
    "${nxrt_src}/eh/handlers.cpp"
    "${nxrt_src}/eh/typeinfo.cpp"
    "${nxrt_src}/eh/unwind.cpp"
    thread.cpp
    fs_volume_host.cpp
    "${nxrt_src}/services/fs_volume.cpp"
    "${nxrt_src}/kernel/handles.cpp"
    "${nxrt_src}/kernel/thread_list.cpp"
    "${nxrt_src}/os/sync.cpp"
    "${nxrt_src}/media/film_state.cpp"
    "${nxrt_src}/core/nxmodule.cpp"
    "${nxrt_src}/core/cheats.cpp"
    "${nxrt_src}/services/input_source.cpp"
    "${nxrt_src}/diag/config.cpp"
    "${nxrt_src}/diag/ini_merge.cpp"
    "${nxrt_src}/diag/log.cpp"
    "${nxrt_src}/diag/gauge_registry.cpp"
    "${nxrt_src}/diag/ftrace.cpp")
target_include_directories(nxrt_loader PUBLIC "${NXRECOMP_ROOT}/include")
target_link_libraries(nxrt_loader PUBLIC nxrt_memory ${CMAKE_DL_LIBS})

find_package(Threads REQUIRED)
target_link_libraries(nxrt_loader PUBLIC Threads::Threads)

option(NXRT_BUILD_AUDIO "Build native SDL audio output" OFF)
if(NXRT_BUILD_AUDIO)
    include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/sdl.cmake")
    add_library(nxrt_audio STATIC audio.cpp
        "${nxrt_src}/services/audio_sink.cpp" "${nxrt_src}/services/audio_paced.cpp"
        "${nxrt_src}/services/audio_wav.cpp")
    target_link_libraries(nxrt_audio PUBLIC nxrt_loader PRIVATE SDL3::SDL3-static)
endif()
