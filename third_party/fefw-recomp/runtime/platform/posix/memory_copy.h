// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <cstddef>
#include <shared_mutex>
#include <span>
namespace nxrt::mem {
// Changes when fixed mappings (including loaded modules) are reprotected or released.
uint64_t fixed_mapping_epoch();

// Pins the readable prefix of one registered mapping. Unmap, protection changes
// and copy_to_guest take the exclusive side. Raw guest stores can still change the bytes.
class GuestReadSpan {
public:
    GuestReadSpan(uint64_t addr, std::size_t bytes);
    std::span<const unsigned char> bytes() const { return bytes_; }
private:
    std::shared_lock<std::shared_mutex> guard_;
    std::span<const unsigned char> bytes_;
};

// Only anonymous fixed reservations have no other guest views of the same bytes.
bool capture_guest_input(void* dst, uint64_t addr, std::size_t size, bool* private_fixed);
bool guest_input_matches(uint64_t addr, const void* bytes, std::size_t size);
bool copy_from_guest(void* dst, uint64_t addr, std::size_t size);
bool copy_to_guest(uint64_t addr, const void* src, std::size_t size);
bool guest_range_writable(uint64_t addr, std::size_t size);
// Publish only bytes changed by the GPU since it received this input version.
bool copy_changed_to_guest(uint64_t addr, const uint8_t* before, const uint8_t* after, std::size_t size);
// Publish a mapped NVN event word after its GPU readbacks.
bool store_guest_report_release(uint64_t addr, const uint8_t* report);
bool store_guest_word_release(uint64_t addr, uint32_t value);
}
