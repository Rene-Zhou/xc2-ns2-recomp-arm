// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <cstddef>
namespace nxrt::mem {
bool copy_from_guest(void* dst, uint64_t addr, std::size_t size);
bool copy_to_guest(uint64_t addr, const void* src, std::size_t size);
}
