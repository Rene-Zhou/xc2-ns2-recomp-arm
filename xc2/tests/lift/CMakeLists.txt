# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.25)
project(xc2_lift_check LANGUAGES CXX)
include("${CMAKE_CURRENT_LIST_DIR}/../../recomp/cmake/Xc2Lifter.cmake")

# Produce an ELF guest on both hosts, including hosts whose native format is Mach-O.
set(guest "${CMAKE_CURRENT_BINARY_DIR}/guest.elf")
add_custom_command(OUTPUT "${guest}"
    COMMAND "${NX_PYTHON}" -m ziglang cc -target aarch64-freestanding-none -nostdlib
            -Wl,--image-base=0x7100000000 -Wl,-e,route
            "${CMAKE_CURRENT_SOURCE_DIR}/guest.S" -o "${guest}"
    DEPENDS guest.S VERBATIM)
nxrecomp_add_module(lifted_guest INPUT "${guest}" NAME sample KIND static_elf SHARDS 1 JOBS 1)
xc2_configure_lifted_target(lifted_guest)

# The gated retirement fixtures inspect which capture and prefetch paths ran.
set(NXRT_NVN_CAPTURE_COUNTERS ON)
add_subdirectory("../../../third_party/fefw-recomp/runtime/platform/posix" nxrt-posix)
add_executable(run_lifted_guest host.cpp)
target_link_libraries(run_lifted_guest PRIVATE lifted_guest nxrt_loader)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(run_lifted_guest PRIVATE atomic)
endif()
enable_testing()
add_test(NAME lifted_guest COMMAND run_lifted_guest "${guest}")
set_tests_properties(lifted_guest PROPERTIES TIMEOUT 15)

# Plan B hardware oracle: plan_b_isa.S is lifted from a static ELF (with the hook sites of plan_b_sites.txt) and, on
# AArch64 hosts, also assembled into the test itself so every lifted result is compared with the host CPU's.
set(plan_b_elf "${CMAKE_CURRENT_BINARY_DIR}/plan_b_isa.elf")
add_custom_command(OUTPUT "${plan_b_elf}"
    COMMAND "${NX_PYTHON}" -m ziglang cc -target aarch64-freestanding-none -nostdlib
            -Wl,--image-base=0x7100000000 -Wl,-e,pb_hook_entry_target
            "${CMAKE_CURRENT_SOURCE_DIR}/plan_b_isa.S" -o "${plan_b_elf}"
    DEPENDS plan_b_isa.S VERBATIM)
nxrecomp_add_module(lifted_plan_b_isa INPUT "${plan_b_elf}" NAME planb KIND static_elf SHARDS 1 JOBS 1
    SITES "${CMAKE_CURRENT_SOURCE_DIR}/plan_b_sites.txt")
xc2_configure_lifted_target(lifted_plan_b_isa)
add_executable(plan_b_isa_test plan_b_isa_test.cpp)
target_link_libraries(plan_b_isa_test PRIVATE lifted_plan_b_isa nxrt_loader)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(plan_b_isa_test PRIVATE atomic)
endif()
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$" AND NOT CMAKE_OSX_ARCHITECTURES MATCHES "x86_64")
    enable_language(ASM)
    target_sources(plan_b_isa_test PRIVATE plan_b_isa.S)
    target_compile_definitions(plan_b_isa_test PRIVATE PLANB_NATIVE_ORACLE)
endif()
add_test(NAME plan_b_isa COMMAND plan_b_isa_test "${plan_b_elf}" "${CMAKE_CURRENT_SOURCE_DIR}/plan_b_sites.txt")
set_tests_properties(plan_b_isa PROPERTIES TIMEOUT 120)

add_executable(nxrt_heap_backing_test heap_backing.cpp)
target_link_libraries(nxrt_heap_backing_test PRIVATE nxrt_memory)
add_test(NAME heap_backing COMMAND nxrt_heap_backing_test)
set_tests_properties(heap_backing PROPERTIES TIMEOUT 15)

set(runtime_tests "${CMAKE_CURRENT_SOURCE_DIR}/../../../third_party/fefw-recomp/runtime/tests")
add_executable(nxrt_service_tests fsp.cpp "${runtime_tests}/test_main.cpp" "${runtime_tests}/test_sync.cpp"
    "${runtime_tests}/test_svc_vi_nv.cpp" "${runtime_tests}/test_svc_am.cpp" "${runtime_tests}/test_svc_acc.cpp"
    "${runtime_tests}/test_kernel_busy_mutex.cpp" "${runtime_tests}/test_svc_network.cpp"
    "${runtime_tests}/test_svc_pl.cpp" "${runtime_tests}/test_svc_logfault.cpp" "${runtime_tests}/test_svc_misc.cpp"
    "${runtime_tests}/test_svc_hid.cpp"
    "${runtime_tests}/test_svc_settings.cpp" "${runtime_tests}/test_svc_power.cpp"
    "${runtime_tests}/test_svc_time.cpp" "${runtime_tests}/test_svc_timezone.cpp"
    "${runtime_tests}/test_kernel_sync.cpp" "${runtime_tests}/test_svc_info.cpp"
    "${runtime_tests}/test_ipc.cpp" "${runtime_tests}/test_svc_fs_romfs.cpp" "${runtime_tests}/test_svc_fs_volume.cpp" "${runtime_tests}/test_eh.cpp"
    "${runtime_tests}/test_eh_abi3.cpp" "${runtime_tests}/test_eh_typeinfo.cpp")
target_compile_definitions(nxrt_service_tests PRIVATE NXRT_TEST_DATA_DIR="${runtime_tests}/data")
target_include_directories(nxrt_service_tests PRIVATE "${runtime_tests}")
target_link_libraries(nxrt_service_tests PRIVATE nxrt_loader)
add_test(NAME guest_sync COMMAND nxrt_service_tests sync)
set_tests_properties(guest_sync PROPERTIES TIMEOUT 90)
add_test(NAME guest_volumes COMMAND nxrt_service_tests svc_fs_volume)
set_tests_properties(guest_volumes PROPERTIES TIMEOUT 30)

if(NXRT_BUILD_MEDIA)
    target_compile_definitions(nxrt_media PRIVATE NXRT_MEDIA_TEST_EVENTS=1)
    add_executable(xc2_media_codec_tests "${runtime_tests}/test_main.cpp" "${runtime_tests}/test_media_vcodec.cpp")
    target_link_libraries(xc2_media_codec_tests PRIVATE nxrt_media)
    add_test(NAME media_vcodec COMMAND xc2_media_codec_tests media_vcodec)
    set_tests_properties(media_vcodec PROPERTIES TIMEOUT 60)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(VORBISENC REQUIRED IMPORTED_TARGET vorbisenc vorbis ogg)
    add_executable(xc2_retail_media_test retail_media.cpp)
    target_link_libraries(xc2_retail_media_test PRIVATE nxrt_media PkgConfig::VORBISENC)
    add_test(NAME retail_media COMMAND xc2_retail_media_test)
    set_tests_properties(retail_media PROPERTIES TIMEOUT 30)
endif()

if(NXRT_BUILD_AUDIO)
    add_executable(xc2_retail_audio_test retail_audio.cpp ../../src/x2_audio301.cpp)
    target_link_libraries(xc2_retail_audio_test PRIVATE nxrt_audio)
    add_test(NAME retail_audio COMMAND xc2_retail_audio_test)
    set_tests_properties(retail_audio PROPERTIES ENVIRONMENT "SDL_AUDIO_DRIVER=dummy" TIMEOUT 10)
    add_executable(nxrt_audio_test audio.cpp)
    target_link_libraries(nxrt_audio_test PRIVATE nxrt_audio)
    add_test(NAME guest_audio COMMAND nxrt_audio_test)
    set_tests_properties(guest_audio PROPERTIES ENVIRONMENT "SDL_AUDIO_DRIVER=dummy" TIMEOUT 10)
endif()

add_test(NAME kernel_sync COMMAND nxrt_service_tests kernel_sync)
set_tests_properties(kernel_sync PROPERTIES TIMEOUT 90)

foreach(group kernel_busy_mutex svc_network svc_pl svc_logfault svc_misc svc_hid svc_vi_nv svc_am svc_acc svc_settings svc_power svc_time svc_timezone ipc svc_info svc_fs_romfs eh eh_abi3 eh_typeinfo)
    add_test(NAME ${group} COMMAND nxrt_service_tests ${group})
    set_tests_properties(${group} PROPERTIES TIMEOUT 30)
endforeach()

set_tests_properties(svc_time svc_timezone PROPERTIES ENVIRONMENT "TZ=America/New_York")

add_executable(xc2_retail_sdk_boot_test retail_sdk_boot.cpp)
target_link_libraries(xc2_retail_sdk_boot_test PRIVATE nxrt_loader)
add_test(NAME retail_sdk_boot COMMAND xc2_retail_sdk_boot_test)
set_tests_properties(retail_sdk_boot PROPERTIES ENVIRONMENT "XC2_301_BOOTPARAM=1;XC2_301_VAMM=1" TIMEOUT 15)

add_executable(xc2_retail_display_test retail_display.cpp)
target_link_libraries(xc2_retail_display_test PRIVATE nxrt_loader)
add_test(NAME retail_display COMMAND xc2_retail_display_test)
set_tests_properties(retail_display PROPERTIES TIMEOUT 15)

add_executable(xc2_fiber_test ../posix_fiber_test.cpp)
target_link_libraries(xc2_fiber_test PRIVATE nxrt_loader)
add_test(NAME guest_fibers COMMAND xc2_fiber_test)
set_tests_properties(guest_fibers PROPERTIES TIMEOUT 15)

add_executable(xc2_process_svc_test process_svc.cpp)
target_link_libraries(xc2_process_svc_test PRIVATE nxrt_loader)
add_test(NAME process_svc COMMAND xc2_process_svc_test)
set_tests_properties(process_svc PROPERTIES TIMEOUT 15)

add_executable(nxrt_memory_svc_test svc_memory.cpp)
target_link_libraries(nxrt_memory_svc_test PRIVATE nxrt_loader)
add_test(NAME guest_memory_svc COMMAND nxrt_memory_svc_test)
add_test(NAME guest_physical_memory COMMAND nxrt_memory_svc_test physical)
set_tests_properties(guest_memory_svc guest_physical_memory PROPERTIES TIMEOUT 15)

add_executable(nxrt_write_watch_test write_watch_posix.cpp)
if(NXRT_BUILD_GRAPHICS)
    target_link_libraries(nxrt_write_watch_test PRIVATE nxrt_graphics)
else()
    target_sources(nxrt_write_watch_test PRIVATE "${runtime_tests}/../platform/posix/write_watch.cpp")
    nxrt_use_write_watch(nxrt_write_watch_test)
    target_link_libraries(nxrt_write_watch_test PRIVATE nxrt_memory)
endif()
add_test(NAME write_watch_posix COMMAND nxrt_write_watch_test)
set_tests_properties(write_watch_posix PROPERTIES TIMEOUT 30)

if(NXRT_BUILD_INPUT)
    add_executable(nxrt_controller_test controller.cpp)
    target_link_libraries(nxrt_controller_test PRIVATE nxrt_input SDL3::SDL3-static)
    add_test(NAME guest_controller COMMAND nxrt_controller_test)
    set_tests_properties(guest_controller PROPERTIES ENVIRONMENT "SDL_AUDIO_DRIVER=dummy" TIMEOUT 15)
endif()

file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/romfs/hello.txt" CONTENT "guest file read")
add_test(NAME guest_fsp COMMAND nxrt_service_tests guest_fsp)
set_tests_properties(guest_fsp PROPERTIES ENVIRONMENT "NXRT_FS_ROMFS=${CMAKE_CURRENT_BINARY_DIR}/romfs" TIMEOUT 15)
set_tests_properties(guest_fsp svc_misc PROPERTIES ENVIRONMENT_MODIFICATION
    "NXRT_AOC_DIR=unset:;NXRT_AOC_LIST=unset:;NXRT_PROCESS_PROGRAM_ID=unset:;NXRT_TITLE_PROGRAM_ID=unset:;NXRT_INI=unset:")

if(TARGET nxrt_shader_cache)
    set(game "${runtime_tests}/../games/xc2ns2")
    add_executable(xc2_boot_test retail_boot.cpp ../../src/xc2_boot_posix.cpp ../../src/x2_opus301.cpp
        "${game}/xc2ns2_core.cpp" "${game}/xc2ns2_data.cpp")
    target_include_directories(xc2_boot_test PRIVATE "${game}")
    target_link_libraries(xc2_boot_test PRIVATE nxrt_nvn)
    add_test(NAME retail_render_intent COMMAND xc2_boot_test render-intent)
    set(signal_cases headless)
    if(NXRT_BUILD_GRAPHICS)
        target_compile_definitions(xc2_boot_test PRIVATE XC2_NATIVE_GRAPHICS)
        target_link_libraries(xc2_boot_test PRIVATE nxrt_play)
        add_test(NAME retail_window_size COMMAND xc2_boot_test window-size)
        list(APPEND signal_cases sigint sigterm ctrl_c blocked ignored)
    endif()
    foreach(signal_case IN LISTS signal_cases)
        add_test(NAME retail_signal_${signal_case} COMMAND "${NX_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/retail_boot_signals.py"
            $<TARGET_FILE:xc2_boot_test> ${signal_case})
        set_tests_properties(retail_signal_${signal_case} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
    endforeach()
    foreach(mode defaults ini cli segments ultrawide tall diagnostics)
        set(dir "${CMAKE_CURRENT_BINARY_DIR}/boot-${mode}")
        file(MAKE_DIRECTORY "${dir}")
        add_test(NAME retail_boot_${mode} COMMAND xc2_boot_test ${mode})
        set_tests_properties(retail_boot_${mode} PROPERTIES WORKING_DIRECTORY "${dir}" TIMEOUT 30)
    endforeach()
    add_executable(xc2_nvn_api_tests "${runtime_tests}/test_main.cpp"
        "${runtime_tests}/../src/gfx/nvn/nvn_gpu_stub.cpp"
        "${runtime_tests}/gfx/test_nvn_builders.cpp" "${runtime_tests}/gfx/test_nvn_blend_color.cpp"
        "${runtime_tests}/gfx/test_nvn_depth_poly_ms.cpp" "${runtime_tests}/gfx/test_nvn_vertex.cpp"
        "${runtime_tests}/gfx/test_nvn_program.cpp" "${runtime_tests}/gfx/test_nvn_texture_builder.cpp"
        "${runtime_tests}/gfx/test_nvn_sampler.cpp" "${runtime_tests}/gfx/test_nvn_cmd_state.cpp"
        "${runtime_tests}/gfx/test_nvn_cmd_work.cpp")
    target_include_directories(xc2_nvn_api_tests PRIVATE "${runtime_tests}")
    target_link_libraries(xc2_nvn_api_tests PRIVATE nxrt_nvn)
    foreach(group gfx_nvn_builders gfx_nvn_blend_color gfx_nvn_depth_poly_ms gfx_nvn_vertex gfx_nvn_program
            gfx_nvn_texture_builder gfx_nvn_sampler gfx_nvn_cmd_state gfx_nvn_cmd_work)
        add_test(NAME ${group} COMMAND xc2_nvn_api_tests ${group})
    endforeach()
    add_executable(xc2_shader_pack_test shader_pack.cpp shader_pack_recovery.cpp)
    target_link_libraries(xc2_shader_pack_test PRIVATE nxrt_nvn)
    add_test(NAME shader_pack COMMAND xc2_shader_pack_test)
    set_tests_properties(shader_pack PROPERTIES TIMEOUT 30)
endif()

if(NXRT_BUILD_GRAPHICS)
    add_executable(xc2_native_resolution_test "${runtime_tests}/test_main.cpp" native_resolution.cpp)
    target_include_directories(xc2_native_resolution_test PRIVATE "${runtime_tests}")
    target_compile_definitions(xc2_native_resolution_test PRIVATE XC2_NATIVE_GRAPHICS)
    target_link_libraries(xc2_native_resolution_test PRIVATE nxrt_graphics)
    add_test(NAME retail_native_resolution COMMAND xc2_native_resolution_test native_resolution)
    set_tests_properties(retail_native_resolution PROPERTIES TIMEOUT 15)

    add_executable(xc2_play_posix_test play_posix.cpp)
    target_link_libraries(xc2_play_posix_test PRIVATE nxrt_play)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/play-settings")
    add_test(NAME play_posix COMMAND xc2_play_posix_test)
    set_tests_properties(play_posix PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/play-settings")

    add_executable(xc2_settings_ui_test settings_ui.cpp)
    target_link_libraries(xc2_settings_ui_test PRIVATE nxrt_play)
    add_test(NAME settings_ui COMMAND xc2_settings_ui_test)
    set_tests_properties(settings_ui PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)

    target_link_libraries(nxrt_memory_svc_test PRIVATE nxrt_graphics)
    target_compile_definitions(nxrt_memory_svc_test PRIVATE TEST_WRITE_WATCH)
    add_executable(nxrt_texture_tests "${runtime_tests}/test_main.cpp" texture_codec.cpp
        "${runtime_tests}/gfx/test_nvn_format.cpp" "${runtime_tests}/gfx/test_nvn_texdata.cpp")
    target_include_directories(nxrt_texture_tests PRIVATE "${runtime_tests}" "${runtime_tests}/../src/gfx/nvn")
    target_link_libraries(nxrt_texture_tests PRIVATE nxrt_graphics)
    add_test(NAME texture_codec COMMAND nxrt_texture_tests texture_codec)
    add_test(NAME texture_data COMMAND nxrt_texture_tests gfx_nvn_texdata)
    add_test(NAME texture_formats COMMAND nxrt_texture_tests gfx_nvn_format)
    add_executable(nxrt_graphics_tests "${runtime_tests}/test_main.cpp" "${runtime_tests}/gfx/test_nvn_mask_clear.cpp"
        "${runtime_tests}/gfx/test_nvn_present_pass.cpp" "${runtime_tests}/gfx/test_nvn_scene_clear.cpp"
        "${runtime_tests}/gfx/test_nvn_pool_import.cpp" "${runtime_tests}/gfx/test_nvn_bind_plan.cpp"
        "${runtime_tests}/gfx/test_nvn_dlss.cpp" quad_visibility.cpp pass_bindings.cpp async_pipeline_replay.cpp spatial_output.cpp staged_overlap.cpp staged_retirement.cpp slice_sampling.cpp)
    target_include_directories(nxrt_graphics_tests PRIVATE "${runtime_tests}" "${runtime_tests}/../src/gfx/nvn")
    target_link_libraries(nxrt_graphics_tests PRIVATE nxrt_graphics)
    add_executable(xc2_async_pipelines_test async_pipelines.cpp)
    target_include_directories(xc2_async_pipelines_test PRIVATE "${runtime_tests}/../src/gfx/nvn")
    target_link_libraries(xc2_async_pipelines_test PRIVATE nxrt_graphics)
    foreach(mode auto on off no_workers no_prewarm hot_edit preemption adopted_retry diagnostics)
        add_test(NAME nvn_async_pipelines_${mode} COMMAND xc2_async_pipelines_test ${mode})
        set_tests_properties(nvn_async_pipelines_${mode} PROPERTIES TIMEOUT 60)
    endforeach()
    set_tests_properties(nvn_async_pipelines_on PROPERTIES ENVIRONMENT "NXRT_NVN_ASYNC_PIPELINES=on")
    set_tests_properties(nvn_async_pipelines_off PROPERTIES ENVIRONMENT "NXRT_NVN_ASYNC_PIPELINES=off")
    set_tests_properties(nvn_async_pipelines_hot_edit PROPERTIES ENVIRONMENT "NXRT_NVN_SPV_HOT=1111111111111111")
    set_tests_properties(nvn_async_pipelines_diagnostics PROPERTIES ENVIRONMENT "NXRT_LOG_LEVEL=info")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/async-replay")
    add_test(NAME nvn_async_pipeline_replay COMMAND nxrt_graphics_tests gfx_nvn_async_replay)
    set_tests_properties(nvn_async_pipeline_replay PROPERTIES TIMEOUT 60 WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/async-replay"
        ENVIRONMENT "NXRT_LOG_LEVEL=info;NXRT_NVN_PIPELINE_DIAGNOSTICS=1;NXRT_NVN_GPL=0;NXRT_NVN_ASYNC_PIPELINES=auto;NXRT_NVN_PREWARM=1;NXRT_NVN_PREWARM_THREADS=1;NXRT_NVN_PIPELINE_CACHE=")
    add_executable(xc2_staged_pool_test staged_pool.cpp)
    target_link_libraries(xc2_staged_pool_test PRIVATE nxrt_graphics)
    add_test(NAME nvn_staged_overlap COMMAND nxrt_graphics_tests gfx_nvn_staged_overlap)
    set_tests_properties(nvn_staged_overlap PROPERTIES TIMEOUT 90 ENVIRONMENT "NXRT_NVN_ASYNC_PIPELINES=0;NXRT_NVN_SPLIT_DRAWS=1;NXRT_NVN_PIPELINE_CACHE=")
    foreach(case IN ITEMS fence query event acquire shutdown input overlap queued_present changed_by_present during_capture uniform default_preparation no_reserve)
        add_test(NAME nvn_writer_${case} COMMAND nxrt_graphics_tests gfx_nvn_retirement.${case})
        set_tests_properties(nvn_writer_${case} PROPERTIES TIMEOUT 90 ENVIRONMENT "NXRT_NVN_PRESENT_AHEAD=1;NXRT_NVN_ACQUIRE_WAIT=1;NXRT_NVN_POOL_IMPORT_GRANULE_MB=4;NXRT_NVN_POOL_IMPORT_CHUNK_MB=4")
        if(NOT case STREQUAL "default_preparation")
            set_property(TEST nvn_writer_${case} APPEND PROPERTY ENVIRONMENT "NXRT_NVN_PREPARE_RETIREMENT=1")
        endif()
        if(case STREQUAL "no_reserve")
            set_property(TEST nvn_writer_${case} APPEND PROPERTY ENVIRONMENT "NXRT_NVN_POOL_CHUNK_RESERVE=0")
        endif()
    endforeach()
    add_test(NAME nvn_staged_split_alias COMMAND xc2_staged_pool_test split_alias)
    set_tests_properties(nvn_staged_split_alias PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
    add_test(NAME nvn_staged_uniform_tail COMMAND xc2_staged_pool_test uniform)
    set_tests_properties(nvn_staged_uniform_tail PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
    add_test(NAME nvn_staged_pool COMMAND xc2_staged_pool_test)
    add_test(NAME nvn_staged_pool_deferred COMMAND xc2_staged_pool_test)
    set_tests_properties(nvn_staged_pool_deferred PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90 ENVIRONMENT "NXRT_NVN_DEFER_STORAGE_USAGE=1")
    add_test(NAME nvn_refused_pool_import COMMAND xc2_staged_pool_test refused)
    add_test(NAME nvn_disjoint_pool_copy COMMAND xc2_staged_pool_test disjoint)
    add_test(NAME nvn_capture_frame_batch COMMAND xc2_staged_pool_test capture)
    add_test(NAME nvn_capture_sweep COMMAND xc2_staged_pool_test sweep)
    set_tests_properties(nvn_staged_pool nvn_refused_pool_import nvn_disjoint_pool_copy nvn_capture_frame_batch nvn_capture_sweep PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
    add_test(NAME nvn_pool_import COMMAND nxrt_graphics_tests gfx_nvn_pool_import)
    add_test(NAME nvn_bind_plan COMMAND nxrt_graphics_tests gfx_nvn_bind_plan)
    set_tests_properties(nvn_pool_import nvn_bind_plan PROPERTIES TIMEOUT 90)
    add_test(NAME nvn_mask_clear COMMAND nxrt_graphics_tests gfx_nvn_mask_clear)
    add_test(NAME nvn_spatial_dispatch COMMAND nxrt_graphics_tests gfx_spatial_output.retail_dispatch_selection)
    add_test(NAME nvn_spatial_window COMMAND nxrt_graphics_tests gfx_spatial_output.window_regions)
    add_test(NAME nvn_spatial_readback COMMAND nxrt_graphics_tests gfx_spatial_output.transfer_readback)
    add_test(NAME nvn_slice_sampling COMMAND nxrt_graphics_tests gfx_nvn_slice_sampling)
    set_tests_properties(nvn_slice_sampling nvn_spatial_readback PROPERTIES TIMEOUT 90)
    add_test(NAME nvn_pass_bindings COMMAND nxrt_graphics_tests gfx_nvn_pass_bindings)
    # Compare command-buffer binding counts with a stable pipeline handle.
    set_tests_properties(nvn_pass_bindings PROPERTIES TIMEOUT 90 ENVIRONMENT "NXRT_NVN_SPLIT_DRAWS=0;NXRT_NVN_ASYNC_PIPELINES=0;NXRT_NVN_GPL=0")
    add_test(NAME nvn_reduced_effects COMMAND nxrt_graphics_tests gfx_spatial_output.reduced_effects_keeps_the_scene_and_display_at_native_size)
    set_tests_properties(nvn_reduced_effects PROPERTIES TIMEOUT 90 ENVIRONMENT "NXRT_UPSCALE_EFFECTS_QUALITY=reduced;NXRT_UPSCALE_RENDER_QUALITY=native")
    add_test(NAME nvn_present_pass COMMAND nxrt_graphics_tests gfx_nvn_present_pass)
    add_test(NAME nvn_scene_clear COMMAND nxrt_graphics_tests gfx_nvn_scene_clear)
    add_test(NAME nvn_scene_clear_variants COMMAND nxrt_graphics_tests gfx_nvn_scene_clear)
    set_tests_properties(nvn_scene_clear_variants PROPERTIES TIMEOUT 90 ENVIRONMENT "NXRT_TEST_EXPECT_FRAGMENT_VARIANTS=1;NXRT_NVN_READONLY_DEPTH_EARLY=1;NXRT_NVN_SINGLE_MIP_LOD=1;NXRT_NVN_COMPACT_RG_TEXTURES=1;NXRT_NVN_DEFER_STORAGE_USAGE=1")
    add_test(NAME nvn_quad_visibility COMMAND nxrt_graphics_tests gfx_nvn_quad_visibility)
    set_tests_properties(nvn_quad_visibility PROPERTIES ENVIRONMENT "NXRT_NVN_QUAD_SPLIT=4" TIMEOUT 90)
    add_test(NAME nvn_quad_visibility_grouped COMMAND nxrt_graphics_tests gfx_nvn_quad_visibility)
    set_tests_properties(nvn_quad_visibility_grouped PROPERTIES ENVIRONMENT "NXRT_NVN_QUAD_SPLIT=4;NXRT_NVN_GROUP_CUBE_MIPS=1" TIMEOUT 90)
    add_test(NAME nvn_taau_output_region COMMAND nxrt_graphics_tests gfx_nvn_dlss.output_region_follows_the_network_size_and_base)
    add_test(NAME nvn_taau_inputs COMMAND nxrt_graphics_tests gfx_nvn_dlss.only_transitions_temporal_inputs_that_are_used)
    set_tests_properties(nvn_present_pass nvn_mask_clear nvn_scene_clear nvn_taau_output_region nvn_taau_inputs PROPERTIES TIMEOUT 90)
endif()
