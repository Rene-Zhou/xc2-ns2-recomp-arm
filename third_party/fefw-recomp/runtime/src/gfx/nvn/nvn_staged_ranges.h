// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <functional>
#include <vector>

namespace nxrt::nvn::be::gpu {

// Consecutive binds often refer to adjacent slices or repeat the same range.
template<class Range>
void append_pool_range(std::vector<Range>& ranges, Range r) {
    if (!ranges.empty()) {
        auto& last = ranges.back();
        if (last.chunk == r.chunk && r.lo <= last.hi && last.lo <= r.hi) {
            last.lo = std::min(last.lo, r.lo);
            last.hi = std::max(last.hi, r.hi);
            return;
        }
    }
    ranges.push_back(r);
}

// Offsets are relative to the pool. Two chunk handles may cover the same
// offset but need independent transfers into their Vulkan buffers.
template<class Range>
void coalesce_pool_ranges(std::vector<Range>& ranges) {
    std::sort(ranges.begin(), ranges.end(), [](const Range& a, const Range& b) {
        if (a.chunk != b.chunk) return std::less<>{}(a.chunk, b.chunk);
        return a.lo < b.lo;
    });
    size_t count = 0;
    for (const Range& r : ranges) {
        if (count && ranges[count - 1].chunk == r.chunk && ranges[count - 1].hi >= r.lo)
            ranges[count - 1].hi = std::max(ranges[count - 1].hi, r.hi);
        else
            ranges[count++] = r;
    }
    ranges.resize(count);
}

// Both inputs are coalesced. A prefix has established the captured ranges,
// including GPU writes copied to aliases. Upload only the holes for the tail.
template<class Range, class Fn>
void each_new_pool_range(const std::vector<Range>& ranges, const std::vector<Range>& captured, Fn emit) {
    size_t first = 0;
    for (Range r : ranges) {
        while (first < captured.size() && (std::less<>{}(captured[first].chunk, r.chunk) ||
               (captured[first].chunk == r.chunk && captured[first].hi <= r.lo))) ++first;
        for (size_t j = first; j < captured.size() && captured[j].chunk == r.chunk && captured[j].lo < r.hi; ++j) {
            if (r.lo < captured[j].lo) {
                Range gap = r;
                gap.hi = captured[j].lo;
                emit(gap);
            }
            r.lo = std::max(r.lo, captured[j].hi);
        }
        if (r.lo < r.hi) emit(r);
    }
}

} // namespace nxrt::nvn::be::gpu
