// SPDX-License-Identifier: GPL-3.0-or-later
// The GPU imports the guest's actual pages. Track optional texture and pool caches by
// comparing armed 4 KiB guest pages, including writes through other mappings of the heap.
#include "nxrt/write_watch.h"
#include "nxrt/memory.h"
#include "read_mapped.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>

namespace nxrt::mem::ww {
namespace {
constexpr uint64_t page_size = 4096;
constexpr unsigned chunk_pages = 64;

struct Digest {
    uint64_t lo, hi;
    bool operator==(const Digest&) const = default;
};
static_assert(sizeof(Digest) == 16);

// MurmurHash3 x64 128-bit, specialized for complete 4096-byte pages (no tail).
uint64_t finalize(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    return x ^ (x >> 33);
}

Digest page_digest(const unsigned char* bytes) {
    constexpr uint64_t c1 = 0x87c37b91114253d5ULL, c2 = 0x4cf5ad432745937fULL;
    uint64_t h1 = 0, h2 = 0;
    for (size_t i = 0; i < page_size; i += 16) {
        uint64_t a, b;
        std::memcpy(&a, bytes + i, sizeof(a));
        std::memcpy(&b, bytes + i + 8, sizeof(b));
        h1 ^= std::rotl(a * c1, 31) * c2;
        h1 = (std::rotl(h1, 27) + h2) * 5 + 0x52dce729;
        h2 ^= std::rotl(b * c2, 33) * c1;
        h2 = (std::rotl(h2, 31) + h1) * 5 + 0x38495ab5;
    }
    h1 ^= page_size;
    h2 ^= page_size;
    h1 += h2;
    h2 += h1;
    h2 = finalize(h2);
    h1 = finalize(h1) + h2;
    return {h1, h1 + h2};
}

struct Chunk {
    uint64_t armed = 0, valid = 0, banned = 0;
    // Bans survive the last armed page but do not need digest storage.
    std::unique_ptr<std::array<Digest, chunk_pages>> digests;

    void disarm(uint64_t mask) {
        armed &= ~mask;
        valid &= ~mask;
        if (!armed) digests.reset();
    }
};

alignas(64) thread_local unsigned char scratch[chunk_pages * page_size];
std::atomic<uint64_t> failed_reads{0}, forgotten{0};
std::mutex regions_mutex;
std::set<Region*> regions;
}

struct Region {
    uint64_t base, pages;
    mutable std::mutex mutex;
    mutable std::map<uint64_t, Chunk> chunks;  // keyed by first region-relative page
    mutable std::vector<uint64_t> dirty;
};

Region* region_create(uint64_t addr, uint64_t size) {
    if (!addr || !size || size - 1 > UINT64_MAX - addr) return nullptr;
    const uint64_t base = addr & ~(page_size - 1);
    auto* r = new(std::nothrow) Region{base, (addr + size - 1 - base) / page_size + 1, {}, {}, {}};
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

uint64_t region_base(const Region* r) { return r ? r->base : 0; }
uint64_t region_pages(const Region* r) { return r ? r->pages : 0; }

namespace {
bool in_range(const Region* r, uint64_t first, uint64_t count) {
    return r && first <= r->pages && count <= r->pages - first;
}

uint64_t chunk_base(uint64_t page) { return page - page % chunk_pages; }
uint64_t low_bits(unsigned n) { return n == chunk_pages ? UINT64_MAX : (uint64_t{1} << n) - 1; }

uint64_t range_mask(uint64_t base, uint64_t first, uint64_t end) {
    return low_bits(std::min<uint64_t>(chunk_pages, end - base)) & ~low_bits(std::max(base, first) - base);
}

// Visit only allocated chunks, in page order. The visitor may disarm the last
// page in a chunk or return false to stop at a query's first decisive page.
template<class Visitor>
bool visit_chunks(const Region& r, uint64_t first, uint64_t end, Visitor visit) {
    if (first == end) return true;
    auto it = r.chunks.lower_bound(chunk_base(first));
    while (it != r.chunks.end() && it->first < end) {
        auto current = it++;
        auto& [base, chunk] = *current;
        bool more = visit(base, chunk, range_mask(base, first, end));
        if (!(chunk.armed | chunk.banned)) r.chunks.erase(current);
        if (!more) return false;
    }
    return true;
}

void drop_armed(const Region& r, uint64_t base, Chunk& chunk, uint64_t mask) {
    uint64_t pages = chunk.armed & mask;
    while (pages) {
        r.dirty.push_back(base + std::countr_zero(pages));
        pages &= pages - 1;
    }
    chunk.disarm(mask);
}

// Caller holds the region mutex. Read each contiguous run in one kernel call.
// A partial copy is unusable as a batch. Retry pages individually, respecting
// early exits so speculative reads never change dirty records or failure counts.
template<class Visitor>
bool sample_pages(const Region& r, uint64_t base, uint64_t mask, Visitor visit) {
    while (mask) {
        const unsigned first = std::countr_zero(mask);
        const unsigned count = std::countr_one(mask >> first);
        const uint64_t addr = r.base + (base + first) * page_size;
        const bool batch = read_mapped(scratch, reinterpret_cast<const void*>(addr), count * page_size);
        for (unsigned i = 0; i < count; ++i) {
            auto* bytes = scratch + i * page_size;
            if (batch || (count > 1 && read_mapped(bytes, reinterpret_cast<const void*>(addr + i * page_size), page_size))) {
                const Digest digest = page_digest(bytes);
                if (!visit(first + i, &digest)) return false;
            } else {
                failed_reads.fetch_add(1, std::memory_order_relaxed);
                if (!visit(first + i, nullptr)) return false;
            }
        }
        mask &= ~(low_bits(count) << first);
    }
    return true;
}

// Changed and unreadable pages stay on the dirty list even if a query observes
// them before the owner polls. Invalidated pages with the same bytes stay armed.
bool unchanged(const Region& r, uint64_t base, Chunk& chunk, unsigned slot, const Digest* now) {
    if (now && *now == (*chunk.digests)[slot]) return true;
    r.dirty.push_back(base + slot);
    chunk.disarm(uint64_t{1} << slot);
    return false;
}
}

void forget(uint64_t addr, uint64_t size, bool ban) {
    if (!size || size - 1 > UINT64_MAX - addr) return;
    const uint64_t first = addr / page_size, last = (addr + size - 1) / page_size;
    std::lock_guard registry_lock(regions_mutex);
    for (Region* r : regions) {
        const auto region_page = r->base / page_size;
        if (last < region_page || first >= region_page + r->pages) continue;
        const auto begin = std::max(first, region_page) - region_page;
        const auto end = std::min(last - region_page + 1, r->pages);
        std::lock_guard lock(r->mutex);
        if (ban) {
            for (auto base = chunk_base(begin); base < end; base += chunk_pages)
                r->chunks[base].banned |= range_mask(base, begin, end);
        }
        uint64_t dropped = 0;
        visit_chunks(*r, begin, end, [&](auto base, Chunk& chunk, auto mask) {
            dropped += std::popcount(chunk.armed & mask);
            drop_armed(*r, base, chunk, mask);
            return true;
        });
        forgotten.fetch_add(dropped, std::memory_order_relaxed);
    }
}

bool arm(Region* r, uint64_t first, uint64_t count) {
    if (!in_range(r, first, count)) return false;
    std::lock_guard lock(r->mutex);
    const uint64_t end = first + count;
    if (!count) return true;
    for (auto base = chunk_base(first); base < end; base += chunk_pages) {
        auto& chunk = r->chunks[base];
        const auto mask = range_mask(base, first, end);
        const auto banned = mask & chunk.banned;
        const auto prefix = mask & low_bits(std::countr_zero(banned));
        bool ok = sample_pages(*r, base, prefix, [&](unsigned slot, const Digest* now) {
            if (!now) return false;
            if (!chunk.digests) chunk.digests = std::make_unique_for_overwrite<std::array<Digest, chunk_pages>>();
            const auto bit = uint64_t{1} << slot;
            // Re-arming one texture must report a prior change to other owners.
            if ((chunk.armed & bit) && (*chunk.digests)[slot] != *now) r->dirty.push_back(base + slot);
            (*chunk.digests)[slot] = *now;
            chunk.armed |= bit;
            chunk.valid |= bit;
            return true;
        });
        if (!ok || banned) {
            visit_chunks(*r, first, end, [&](auto start, Chunk& c, auto requested) {
                drop_armed(*r, start, c, requested);
                return true;
            });
            return false;
        }
    }
    return true;
}

bool page_valid(const Region* r, uint64_t page) { return all_valid(r, page, 1); }

bool all_valid(const Region* r, uint64_t first, uint64_t count) {
    return all_valid_or_armed(r, first, count, nullptr);
}

bool all_valid_or_armed(const Region* r, uint64_t first, uint64_t count, const std::atomic<uint64_t>* alt) {
    if (!in_range(r, first, count)) return false;
    std::lock_guard lock(r->mutex);
    const uint64_t end = first + count;
    uint64_t next = first;
    return visit_chunks(*r, first, end, [&](auto base, Chunk& chunk, auto mask) {
        if (base > next) return false;
        // Check the armed prefix before stopping at the first missing page.
        const auto missing = mask & ~chunk.armed;
        const auto prefix = mask & low_bits(std::countr_zero(missing));
        next = std::min(end, base + chunk_pages);
        return sample_pages(*r, base, prefix, [&](unsigned slot, const Digest* now) {
            const auto alternate = alt ? alt[base / chunk_pages].load(std::memory_order_relaxed) : 0;
            return unchanged(*r, base, chunk, slot, now) && ((chunk.valid | alternate) & (uint64_t{1} << slot));
        }) && !missing;
    }) && next == end;
}

bool any_valid(const Region* r, uint64_t first, uint64_t count) {
    if (!r || first >= r->pages) return false;
    const uint64_t end = first + std::min(count, r->pages - first);
    std::lock_guard lock(r->mutex);
    return !visit_chunks(*r, first, end, [&](auto base, Chunk& chunk, auto mask) {
        return sample_pages(*r, base, chunk.armed & mask, [&](unsigned slot, const Digest* now) {
            return !(unchanged(*r, base, chunk, slot, now) && (chunk.valid & (uint64_t{1} << slot)));
        });
    });
}

bool page_banned(const Region* r, uint64_t p) {
    if (!in_range(r, p, 1)) return true;
    std::lock_guard lock(r->mutex);
    auto it = r->chunks.find(chunk_base(p));
    return it != r->chunks.end() && (it->second.banned & (uint64_t{1} << (p % chunk_pages)));
}

void invalidate(Region* r, uint64_t first, uint64_t count) {
    if (!in_range(r, first, count)) return;
    std::lock_guard lock(r->mutex);
    visit_chunks(*r, first, first + count, [](auto, Chunk& chunk, auto mask) {
        chunk.valid &= ~mask;
        return true;
    });
}

void take_written(Region* r, std::vector<uint64_t>& out) {
    if (!r) return;
    std::lock_guard lock(r->mutex);
    visit_chunks(*r, 0, r->pages, [&](auto base, Chunk& chunk, auto) {
        return sample_pages(*r, base, chunk.armed, [&](unsigned slot, const Digest* now) {
            unchanged(*r, base, chunk, slot, now);
            return true;
        });
    });
    out.insert(out.end(), r->dirty.begin(), r->dirty.end());
    r->dirty.clear();
}

void release_written(Region* r, uint64_t p) {
    if (!in_range(r, p, 1)) return;
    std::lock_guard lock(r->mutex);
    visit_chunks(*r, p, p + 1, [](auto, Chunk& chunk, auto mask) {
        chunk.disarm(mask);
        return true;
    });
    r->dirty.push_back(p);
}

// POSIX regions are still polled by their owner at replay time with capture enabled.
bool region_is_vamm(const Region*) { return false; }
void set_capture_owns_vamm(bool) {}
void capture_poll(Region* r, std::vector<uint64_t>& out) {
    if (!r) return;
    std::lock_guard lock(r->mutex);
    visit_chunks(*r, 0, r->pages, [&](auto base, Chunk& chunk, auto) {
        return sample_pages(*r, base, chunk.armed, [&](unsigned slot, const Digest* now) {
            if (!now) {
                drop_armed(*r, base, chunk, uint64_t{1} << slot);
            } else if (*now != (*chunk.digests)[slot]) {
                (*chunk.digests)[slot] = *now;
                chunk.valid |= uint64_t{1} << slot;
                out.push_back(base + slot);
            }
            return true;
        });
    });
}

void capture_stats(uint64_t* forgot, uint64_t* failures) {
    if (forgot) *forgot = forgotten.exchange(0, std::memory_order_relaxed);
    if (failures) *failures = failed_reads.exchange(0, std::memory_order_relaxed);
}

// Digest tracking never changes host page permissions. Declining read guards
// makes deferred GPU writes use the existing eager write-back and fence path.
void set_guard_handler(GuardHandler) {}
bool guard(Region*, uint64_t, uint64_t) { return false; }
void unguard(Region*, uint64_t, uint64_t) {}
uint64_t guard_faults() { return 0; }
uint64_t faults() { return 0; }
}
