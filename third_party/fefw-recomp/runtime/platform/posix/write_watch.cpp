// SPDX-License-Identifier: GPL-3.0-or-later
// The GPU imports the guest's actual pages. Track optional texture and pool caches by
// comparing armed 4 KiB guest pages, including writes through other mappings of the heap.
#include "nxrt/write_watch.h"
#include "nxrt/memory.h"
#include "read_mapped.h"

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <new>
#include <set>

namespace nxrt::mem::ww {
namespace {
constexpr uint64_t page_size = 4096;
using Bytes = std::array<unsigned char, page_size>;
struct Sample {
    Bytes bytes;
    bool valid = true;
};
std::atomic<uint64_t> failed_reads{0}, forgotten{0};
std::mutex regions_mutex;
std::set<Region*> regions;
}

struct Region {
    uint64_t base, pages;
    mutable std::mutex mutex;
    mutable std::map<uint64_t, Sample> armed;
    mutable std::vector<uint64_t> dirty;
    std::set<uint64_t> banned;
};

Region* region_create(uint64_t addr, uint64_t size) {
    if (!addr || !size || size - 1 > UINT64_MAX - addr) return nullptr;
    const uint64_t base = addr & ~(page_size - 1);
    auto* r = new(std::nothrow) Region{base, (addr + size - 1 - base) / page_size + 1, {}, {}, {}, {}};
    if (r) {
        std::lock_guard lock(regions_mutex);
        regions.insert(r);
        set_write_watch_forget_hook(forget);
    }
    return r;
}

void region_destroy(Region* r) {
    std::lock_guard lock(regions_mutex);
    regions.erase(r);
    if (regions.empty()) set_write_watch_forget_hook(nullptr);
    delete r;
}

void forget(uint64_t addr, uint64_t size, bool ban) {
    if (!size || size - 1 > UINT64_MAX - addr) return;
    const uint64_t first = addr / page_size, last = (addr + size - 1) / page_size;
    std::lock_guard registry_lock(regions_mutex);
    for (Region* r : regions) {
        const auto base = r->base / page_size;
        if (last < base || first >= base + r->pages) continue;
        const auto begin = std::max(first, base) - base;
        const auto end = std::min(last - base + 1, r->pages);
        std::lock_guard lock(r->mutex);
        for (auto it = r->armed.lower_bound(begin); it != r->armed.end() && it->first < end;) {
            r->dirty.push_back(it->first);
            it = r->armed.erase(it);
            forgotten.fetch_add(1, std::memory_order_relaxed);
        }
        if (ban) for (auto p = begin; p < end; ++p) r->banned.insert(p);
    }
}
uint64_t region_base(const Region* r) { return r ? r->base : 0; }
uint64_t region_pages(const Region* r) { return r ? r->pages : 0; }

namespace {
bool in_range(const Region* r, uint64_t first, uint64_t count) {
    return r && first <= r->pages && count <= r->pages - first;
}

bool sample(const Region& r, uint64_t p, Bytes& out) {
    if (read_mapped(out.data(), reinterpret_cast<const void*>(r.base + p * page_size), out.size())) return true;
    failed_reads.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// Caller holds the region mutex. A changed or unmapped page remains on the dirty
// list until its owner polls, even if a bind detects the change first.
bool unchanged(const Region& r, uint64_t p, bool allow_invalid = false) {
    const auto it = r.armed.find(p);
    if (it == r.armed.end()) return false;
    Bytes now;
    if (sample(r, p, now) && now == it->second.bytes) return allow_invalid || it->second.valid;
    r.dirty.push_back(p);
    r.armed.erase(it);
    return false;
}
}

bool arm(Region* r, uint64_t first, uint64_t count) {
    if (!in_range(r, first, count)) return false;
    std::lock_guard lock(r->mutex);
    auto abandon = [&] {
        auto it = r->armed.lower_bound(first);
        while (it != r->armed.end() && it->first < first + count) {
            r->dirty.push_back(it->first);
            it = r->armed.erase(it);
        }
    };
    Bytes now;
    for (uint64_t p = first; p < first + count; ++p) {
        if (r->banned.contains(p) || !sample(*r, p, now)) {
            abandon();
            return false;
        }
        const auto [it, inserted] = r->armed.try_emplace(p);
        // Two textures can watch the same page. Re-arming after one upload must
        // still report a change to the other texture on the next poll.
        if (!inserted && now != it->second.bytes) r->dirty.push_back(p);
        it->second = Sample{now, true};
    }
    return true;
}

bool page_valid(const Region* r, uint64_t page) {
    if (!in_range(r, page, 1)) return false;
    std::lock_guard lock(r->mutex);
    return unchanged(*r, page);
}
bool all_valid(const Region* r, uint64_t first, uint64_t count) {
    return all_valid_or_armed(r, first, count, nullptr);
}
bool all_valid_or_armed(const Region* r, uint64_t first, uint64_t count, const std::atomic<uint64_t>* alt) {
    if (!in_range(r, first, count)) return false;
    std::lock_guard lock(r->mutex);
    for (uint64_t p = first; p < first + count; ++p) {
        const bool alternate = alt && (alt[p / 64].load(std::memory_order_relaxed) & (uint64_t{1} << (p % 64)));
        if (!unchanged(*r, p, alternate)) return false;
    }
    return true;
}
bool any_valid(const Region* r, uint64_t first, uint64_t count) {
    if (!r || first >= r->pages) return false;
    const uint64_t end = first + std::min(count, r->pages - first);
    std::lock_guard lock(r->mutex);
    auto it = r->armed.lower_bound(first);
    while (it != r->armed.end() && it->first < end) {
        const uint64_t p = (it++)->first;
        if (unchanged(*r, p)) return true;
    }
    return false;
}
bool page_banned(const Region* r, uint64_t p) {
    if (!in_range(r, p, 1)) return true;
    std::lock_guard lock(r->mutex);
    return r->banned.contains(p);
}

void invalidate(Region* r, uint64_t first, uint64_t count) {
    if (!in_range(r, first, count)) return;
    std::lock_guard lock(r->mutex);
    for (auto it = r->armed.lower_bound(first); it != r->armed.end() && it->first < first + count; ++it)
        it->second.valid = false;
}

void take_written(Region* r, std::vector<uint64_t>& out) {
    if (!r) return;
    std::lock_guard lock(r->mutex);
    // Neighboring texture pages are usually contiguous. Read a run in a single
    // kernel call, falling back to single pages only at a mapping boundary.
    std::array<Bytes, 16> batch;
    for (auto it = r->armed.begin(); it != r->armed.end();) {
        const uint64_t first = it->first;
        size_t n = 0;
        auto end = it;
        while (end != r->armed.end() && n < batch.size() && end->first == first + n) {
            ++end;
            ++n;
        }
        const void* src = reinterpret_cast<const void*>(r->base + first * page_size);
        if (read_mapped(batch.data(), src, n * page_size)) {
            for (size_t i = 0; i < n; ++i) {
                const auto page = it++;
                if (page->second.bytes != batch[i]) {
                    r->dirty.push_back(page->first);
                    r->armed.erase(page);
                }
            }
        } else {
            while (it != end) {
                const uint64_t p = (it++)->first;
                unchanged(*r, p);
            }
        }
    }
    out.insert(out.end(), r->dirty.begin(), r->dirty.end());
    r->dirty.clear();
}
void release_written(Region* r, uint64_t p) {
    if (!in_range(r, p, 1)) return;
    std::lock_guard lock(r->mutex);
    r->armed.erase(p);
    r->dirty.push_back(p);
}

// Windows VAMM uses an OS-maintained dirty bitmap. Snapshot regions are polled by
// their owner at replay time, via take_written, even when capture is enabled.
bool region_is_vamm(const Region*) { return false; }
void set_capture_owns_vamm(bool) {}
void capture_poll(Region* r, std::vector<uint64_t>& out) {
    if (!r) return;
    std::lock_guard lock(r->mutex);
    Bytes now;
    for (auto it = r->armed.begin(); it != r->armed.end();) {
        if (!sample(*r, it->first, now)) {
            r->dirty.push_back(it->first);
            it = r->armed.erase(it);
        } else {
            if (now != it->second.bytes) {
                it->second = Sample{now, true};
                out.push_back(it->first);
            }
            ++it;
        }
    }
}
void capture_stats(uint64_t* forgot, uint64_t* failures) {
    if (forgot) *forgot = forgotten.exchange(0, std::memory_order_relaxed);
    if (failures) *failures = failed_reads.exchange(0, std::memory_order_relaxed);
}

// Snapshot tracking never changes host page permissions. Declining read guards
// makes deferred GPU writes use the existing eager write-back and fence path.
void set_guard_handler(GuardHandler) {}
bool guard(Region*, uint64_t, uint64_t) { return false; }
void unguard(Region*, uint64_t, uint64_t) {}
uint64_t guard_faults() { return 0; }
uint64_t faults() { return 0; }
}
