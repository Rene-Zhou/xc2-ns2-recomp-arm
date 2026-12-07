// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>
#ifndef _WIN32
#include "../../../platform/posix/read_mapped.h"
#endif

namespace nxrt::nvn::be {

inline bool copy_texture_bytes(void* dst, const void* src, size_t size) {
    if (dst == src) return true;
#ifdef _WIN32
    std::memcpy(dst, src, size);
    return true;
#else
    return mem::read_mapped(dst, src, size);
#endif
}

// Windows workers already guard their reads with SEH. POSIX codecs and host
// edit callbacks consume an owned snapshot, including when they run inline.
template <typename Byte>
inline Byte* texture_source(Byte* src, size_t size, std::vector<uint8_t>& snapshot) {
#ifdef _WIN32
    return src;
#else
    if (!src || size == 0) return nullptr;
    snapshot.resize(size);
    return copy_texture_bytes(snapshot.data(), src, size) ? snapshot.data() : nullptr;
#endif
}

}  // namespace nxrt::nvn::be
