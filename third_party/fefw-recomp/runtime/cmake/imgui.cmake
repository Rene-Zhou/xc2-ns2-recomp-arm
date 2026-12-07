# SPDX-License-Identifier: GPL-3.0-or-later
include_guard(GLOBAL)
include(FetchContent)
if(NOT DEFINED NXRT_DEPS_DIR)
    set(NXRT_DEPS_DIR "${CMAKE_BINARY_DIR}/_deps/downloads")
endif()
# Dear ImGui v1.92.9b (MIT)
FetchContent_Declare(imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.92.9b.zip
    DOWNLOAD_DIR "${NXRT_DEPS_DIR}"
    URL_HASH SHA256=e1c46d676c2bcb7ced847ba27f50553e33a19db97b3cadaec7f8be64449139f8
    SOURCE_SUBDIR none)

FetchContent_MakeAvailable(imgui)

# Dear ImGui core + its Vulkan backend (the platform side is fed from the nxrt input queue, so no SDL backend).
add_library(nxrt_imgui STATIC
    "${imgui_SOURCE_DIR}/imgui.cpp" "${imgui_SOURCE_DIR}/imgui_draw.cpp" "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp" "${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp")
target_include_directories(nxrt_imgui SYSTEM PUBLIC "${imgui_SOURCE_DIR}" "${imgui_SOURCE_DIR}/backends")
target_compile_definitions(nxrt_imgui PUBLIC IMGUI_IMPL_VULKAN_USE_VOLK)
target_link_libraries(nxrt_imgui PUBLIC nxrt_volk)
