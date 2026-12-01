# SPDX-License-Identifier: GPL-3.0-or-later
add_library(nxrt_memory STATIC memory.cpp ../../src/mem/vm_map.cpp)
target_compile_features(nxrt_memory PUBLIC cxx_std_20)
target_include_directories(nxrt_memory PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
