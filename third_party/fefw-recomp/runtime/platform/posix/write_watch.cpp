// SPDX-License-Identifier: GPL-3.0-or-later
// The GPU imports the guest's actual pages. Track optional texture and pool caches by
// comparing armed 4 KiB guest pages, including writes through other mappings of the heap.
#include "nxrt/write_watch.h"
#include "nxrt/memory.h"
#include "memory_copy.h"
#include "read_mapped.h"

#define XXH_INLINE_ALL
#include <xxhash.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <span>
#include <system_error>
#include <thread>

namespace nxrt::mem::ww {
namespace {
constexpr uint64_t page_size = 4096;
constexpr unsigned chunk_pages = 64;

struct Digest {
    uint64_t lo, hi;
    bool operator==(const Digest&) const = default;
};
static_assert(sizeof(Digest) == 16);

Digest page_digest(const unsigned char* bytes) {
    const auto hash = XXH3_128bits(bytes, page_size);
    return {hash.low64, hash.high64};
}

#if defined(__aarch64__)
// Guest stores (including stores through an alias) do not take host C++ locks.
// Load each stripe exactly once in guest address space. The sampled registers can
// be hashed and optionally copied even if the guest is already writing the next version.
inline uint8x16x4_t load_guest_stripe(const unsigned char* src) {
    uint8x16x4_t stripe;
    asm volatile("ldp %q0, %q1, [%4]\n\tldp %q2, %q3, [%4, #32]"
                 : "=&w"(stripe.val[0]), "=&w"(stripe.val[1]), "=&w"(stripe.val[2]), "=&w"(stripe.val[3])
                 : "r"(src), "m"(*reinterpret_cast<const unsigned char (*)[64]>(src)));
    return stripe;
}

// The long-input XXH3-128 loop for one 4 KiB page, using xxHash's own mixing
// and finalization. Feeding registers avoids a scratch-page copy on every poll.
Digest guest_page_digest(const unsigned char* bytes, unsigned char* copy) {
    static_assert(XXH_STRIPE_LEN == sizeof(uint8x16x4_t));
    if (copy) {
        for (size_t i = 0; i < page_size; i += XXH_STRIPE_LEN) {
            const auto stripe = load_guest_stripe(bytes + i);
            std::memcpy(copy + i, &stripe, sizeof stripe);
        }
        return page_digest(copy);
    }
    constexpr size_t secret_size = sizeof(XXH3_kSecret);
    constexpr size_t stripes = (secret_size - XXH_STRIPE_LEN) / XXH_SECRET_CONSUME_RATE;
    constexpr size_t block = stripes * XXH_STRIPE_LEN;
    static_assert(page_size % block == 0);
    alignas(XXH_ACC_ALIGN) xxh_u64 acc[XXH_ACC_NB] = XXH3_INIT_ACC;
    for (size_t base = 0; base < page_size; base += block) {
        for (size_t i = 0; i < stripes; ++i) {
            const size_t offset = base + i * XXH_STRIPE_LEN;
            const auto stripe = load_guest_stripe(bytes + offset);
            const size_t secret = offset == page_size - XXH_STRIPE_LEN ? secret_size - XXH_STRIPE_LEN - XXH_SECRET_LASTACC_START
                                                                       : i * XXH_SECRET_CONSUME_RATE;
            XXH3_accumulate_512(acc, &stripe, XXH3_kSecret + secret);
        }
        if (base + block < page_size) XXH3_scrambleAcc(acc, XXH3_kSecret + secret_size - XXH_STRIPE_LEN);
    }
    const auto h = XXH3_finalizeLong_128b(acc, XXH3_kSecret, secret_size, page_size);
    return {h.low64, h.high64};
}
#endif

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

// Kernel-checked reads cover registered, aliased and host-owned pages while another thread writes or changes mappings.
bool read_pages(unsigned char* dst, uint64_t addr, size_t size) {
    return read_mapped(dst, reinterpret_cast<const void*>(addr), size);
}

// Caller holds the region mutex. A capture can supply its own destination so
// the uploaded bytes and their baseline digest come from the very same read.
// A partial copy is unusable as a batch. Retry pages individually, respecting
// early exits so speculative reads never change dirty records or failure counts.
template<class Visitor>
bool sample_pages(const Region& r, uint64_t base, uint64_t mask, Visitor visit, unsigned char* copy = nullptr) {
    const unsigned start = std::countr_zero(mask);
    while (mask) {
        const unsigned first = std::countr_zero(mask);
        const unsigned count = std::countr_one(mask >> first);
        const uint64_t addr = r.base + (base + first) * page_size;
        auto* capture = copy ? copy + (first - start) * page_size : nullptr;
#if defined(__aarch64__)
        const GuestReadSpan readable(addr, count * page_size);
        const unsigned n = readable.bytes().size() / page_size;
        if (n) {
            for (unsigned i = 0; i < n; ++i) {
                const auto* bytes = readable.bytes().data() + i * page_size;
                const auto digest = guest_page_digest(bytes, capture ? capture + i * page_size : nullptr);
                if (!visit(first + i, &digest)) return false;
            }
            mask &= ~(low_bits(n) << first);
            continue;
        }
#endif
        auto* dest = capture ? capture : scratch;
        const bool batch = read_pages(dest, addr, count * page_size);
        for (unsigned i = 0; i < count; ++i) {
            auto* bytes = dest + i * page_size;
            if (batch || (count > 1 && read_pages(bytes, addr + i * page_size, page_size))) {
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

struct PollChunk {
    uint64_t base;
    const Chunk* chunk;
    uint64_t changed = 0;
};

struct PollBatch {
    const Region& region;
    std::span<PollChunk> chunks;
    std::atomic<size_t> next{0};

    void sample() {
        constexpr size_t group = 4;
        for (size_t i; (i = next.fetch_add(group, std::memory_order_relaxed)) < chunks.size();) {
            for (auto& item : chunks.subspan(i, std::min(group, chunks.size() - i))) {
                sample_pages(region, item.base, item.chunk->armed, [&](unsigned slot, const Digest* now) {
                    if (!now || *now != (*item.chunk->digests)[slot]) item.changed |= uint64_t{1} << slot;
                    return true;
                });
            }
        }
    }
};

// The polling thread participates. Each worker only reads immutable chunk state and writes its own result masks.
// A concurrent poll of another region can proceed on its own thread while this pool is busy.
class PollWorkers {
    std::mutex mutex;
    std::condition_variable start, done;
    std::vector<std::thread> workers;
    PollBatch* active = nullptr;
    uint64_t generation = 0;
    size_t remaining = 0;
    bool stop = false;

    void work() {
        uint64_t seen = 0;
        std::unique_lock lock(mutex);
        for (;;) {
            start.wait(lock, [&] { return stop || seen != generation; });
            if (stop) return;
            seen = generation;
            PollBatch& batch = *active;
            lock.unlock();
            batch.sample();
            lock.lock();
            if (!--remaining) done.notify_one();
        }
    }

public:
    PollWorkers() {
        const auto threads = std::min(6u, std::max(2u, std::thread::hardware_concurrency()) - 1);
        for (unsigned i = 1; i < threads; ++i) {
            try { workers.emplace_back([this] { work(); }); }
            catch (const std::system_error&) { break; }
        }
    }

    ~PollWorkers() {
        {
            std::lock_guard lock(mutex);
            stop = true;
        }
        start.notify_all();
        for (auto& worker : workers) worker.join();
    }

    void poll(PollBatch& batch) {
        std::unique_lock lock(mutex);
        if (active || workers.empty()) {
            lock.unlock();
            batch.sample();
            return;
        }
        active = &batch;
        remaining = workers.size();
        ++generation;
        lock.unlock();
        start.notify_all();
        batch.sample();
        lock.lock();
        done.wait(lock, [&] { return remaining == 0; });
        active = nullptr;
    }
};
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

bool arm_copy(Region* r, uint64_t first, uint64_t count, void* dst) {
    if (!in_range(r, first, count)) return false;
    std::lock_guard lock(r->mutex);
    const uint64_t end = first + count;
    if (!count) return true;
    for (auto base = chunk_base(first); base < end; base += chunk_pages) {
        auto& chunk = r->chunks[base];
        const auto mask = range_mask(base, first, end);
        const auto banned = mask & chunk.banned;
        const auto prefix = mask & low_bits(std::countr_zero(banned));
        auto* copy = dst ? static_cast<unsigned char*>(dst) + (std::max(base, first) - first) * page_size : nullptr;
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
        }, copy);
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

bool arm(Region* r, uint64_t first, uint64_t count) {
    return arm_copy(r, first, count, nullptr);
}

bool capture_valid(const Region* r, uint64_t first, uint64_t count) {
    if (!in_range(r, first, count)) return false;
    std::lock_guard lock(r->mutex);
    const uint64_t end = first + count;
    auto it = r->chunks.lower_bound(chunk_base(first));
    for (uint64_t p = first; p < end;) {
        const uint64_t base = chunk_base(p);
        const auto mask = range_mask(base, p, end);
        if (it == r->chunks.end() || it->first != base || (it->second.valid & mask) != mask) return false;
        ++it;
        p = base + chunk_pages;
    }
    return true;
}

uint64_t count_valid(const Region* r) {
    if (!r) return 0;
    std::lock_guard lock(r->mutex);
    uint64_t count = 0;
    for (const auto& [base, chunk] : r->chunks) count += std::popcount(chunk.valid & chunk.armed);
    return count;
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
    constexpr size_t min_parallel_pages = 2048; // 8 MiB
    if (r->chunks.size() >= min_parallel_pages / chunk_pages) {
        thread_local std::vector<PollChunk> chunks;
        chunks.clear();
        size_t pages = 0;
        for (auto& [base, chunk] : r->chunks) {
            if (!chunk.armed) continue;
            chunks.push_back({base, &chunk});
            pages += std::popcount(chunk.armed);
        }
        PollBatch batch{*r, chunks};
        if (pages >= min_parallel_pages) {
            static PollWorkers workers;
            workers.poll(batch);
        } else {
            batch.sample();
        }
        for (auto& item : chunks) {
            if (!item.changed) continue;
            auto it = r->chunks.find(item.base);
            drop_armed(*r, item.base, it->second, item.changed);
            if (!(it->second.armed | it->second.banned)) r->chunks.erase(it);
        }
    } else {
        visit_chunks(*r, 0, r->pages, [&](auto base, Chunk& chunk, auto) {
            return sample_pages(*r, base, chunk.armed, [&](unsigned slot, const Digest* now) {
                unchanged(*r, base, chunk, slot, now);
                return true;
            });
        });
    }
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
