// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/memory.h"
#include "nxrt/write_watch.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace ww = nxrt::mem::ww;
namespace {
constexpr size_t page_size = 4096;
using Pages = std::vector<uint64_t>;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); std::exit(1); \
} } while (false)

unsigned char* map_pages(size_t bytes) {
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(p != MAP_FAILED);
    std::memset(p, 0xa5, bytes);
    return static_cast<unsigned char*>(p);
}

Pages take(ww::Region* r) {
    Pages pages;
    ww::take_written(r, pages);
    return pages;
}

void check_stats(uint64_t forgotten, uint64_t failures) {
    uint64_t f, e;
    ww::capture_stats(&f, &e);
    CHECK(f == forgotten);
    CHECK(e == failures);
}

void large_ranges() {
    constexpr unsigned pages = 4096;
    constexpr size_t size = pages * page_size;
    auto* data = map_pages(size);
    auto* r = ww::region_create(reinterpret_cast<uint64_t>(data), size);
    CHECK(r && ww::region_pages(r) == pages);
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    CHECK(ww::arm(r, 0, pages));
    const auto armed = Clock::now();
    CHECK(take(r).empty());
    const auto polled = Clock::now();
    using Millis = std::chrono::duration<double, std::milli>;
    std::printf("16 MiB (%u pages): arm %.3f ms, take_written %.3f ms, combined %.3f ms\n",
                pages, Millis(armed - start).count(), Millis(polled - armed).count(), Millis(polled - start).count());

    constexpr unsigned offsets[] = {0, page_size / 2, page_size - 1};
    Pages expected;
    for (unsigned p = 0; p < pages; p += 9) {
        data[p * page_size + offsets[(p / 9) % 3]] ^= 1;
        expected.push_back(p);
    }
    Pages dirty{UINT64_MAX};
    ww::take_written(r, dirty);
    CHECK(dirty.front() == UINT64_MAX && Pages(dirty.begin() + 1, dirty.end()) == expected);
    CHECK(!ww::page_valid(r, 4095) && ww::page_valid(r, 4094));
    CHECK(take(r).empty());
    ww::region_destroy(r);

    r = ww::region_create(reinterpret_cast<uint64_t>(data), size);
    CHECK(r);
    expected.clear();
    // Short runs crossing chunk boundaries, separated by entirely unarmed chunks.
    for (unsigned p = 63; p < pages - 4; p += 192) {
        CHECK(ww::arm(r, p, 3));
        for (unsigned i = 0; i < 3; ++i) {
            data[(p + i) * page_size + offsets[i]] ^= 1;
            expected.push_back(p + i);
        }
        data[(p + 3) * page_size] ^= 1;
    }
    CHECK(take(r) == expected);
    CHECK(!ww::any_valid(r, 0, UINT64_MAX));
    ww::region_destroy(r);
    CHECK(munmap(data, size) == 0);
}

void lifecycle() {
    constexpr size_t size = 160 * page_size;
    auto* data = map_pages(size);
    const auto addr = reinterpret_cast<uint64_t>(data);
    auto* r = ww::region_create(addr + 12, size - 19);
    CHECK(r && ww::region_base(r) == addr && ww::region_pages(r) == 160);
    CHECK(!ww::region_create(UINT64_MAX, 2));
    CHECK(ww::all_valid(r, 160, 0) && ww::arm(r, 160, 0));
    CHECK(!ww::arm(r, 159, 2) && !ww::all_valid(r, 160, 1) && ww::page_banned(r, 160));
    CHECK(!ww::region_is_vamm(r) && !ww::guard(r, 0, 1));
    ww::unguard(r, 0, 1);
    CHECK(!ww::faults() && !ww::guard_faults());
    ww::set_capture_owns_vamm(true);

    CHECK(!ww::count_valid(nullptr) && !ww::count_valid(r));
    CHECK(ww::arm(r, 62, 5));
    data[63 * page_size] ^= 1;
    CHECK(ww::count_valid(r) == 5); // counting must not sample the changed guest page
    CHECK(ww::arm(r, 63, 3));
    CHECK(ww::all_valid(r, 62, 5));
    CHECK(take(r) == Pages{63});

    ww::invalidate(r, 63, 3);
    CHECK(ww::count_valid(r) == 2);
    CHECK(!ww::any_valid(r, 63, 3));
    CHECK(ww::any_valid(r, 63, UINT64_MAX));
    std::array<std::atomic<uint64_t>, 3> alternate{};
    alternate[0] = uint64_t{1} << 63;
    alternate[1] = 3;
    CHECK(ww::all_valid_or_armed(r, 62, 5, alternate.data()));
    CHECK(!ww::all_valid(r, 62, 5));
    data[64 * page_size + 17] ^= 1;
    CHECK(!ww::all_valid_or_armed(r, 62, 5, alternate.data()));
    CHECK(take(r) == Pages{64});

    Pages capture{900};
    data[65 * page_size] ^= 1;
    ww::capture_poll(r, capture);
    ww::capture_poll(r, capture);
    CHECK((capture == Pages{900, 65}));
    CHECK(ww::page_valid(r, 65) && !ww::page_valid(r, 63));
    CHECK(take(r).empty());
    CHECK(ww::count_valid(r) == 3);
    ww::release_written(r, 65);
    CHECK(ww::count_valid(r) == 2);
    CHECK(!ww::page_valid(r, 65) && take(r) == Pages{65});
    // A missing page ends an all-valid query before it can consume a later write.
    data[66 * page_size + 1] ^= 1;
    CHECK(!ww::all_valid(r, 65, 2));
    capture.clear();
    ww::capture_poll(r, capture);
    CHECK(capture == Pages{66});
    ww::set_capture_owns_vamm(false);

    auto* other = ww::region_create(addr + 63 * page_size, page_size);
    CHECK(other && ww::arm(other, 0, 1));
    nxrt::mem::notify_write_watch_forget(addr + 64 * page_size - 1, 2);
    CHECK(take(r) == Pages{63} && take(other) == Pages{0});
    ww::region_destroy(other);
    CHECK(!ww::page_banned(r, 63) && ww::arm(r, 63, 1));
    nxrt::mem::notify_write_watch_forget(addr + 63 * page_size, 1);
    CHECK(take(r) == Pages{63});
    check_stats(3, 0);

    // Ban crosses a chunk boundary and includes a previously unarmed page.
    ww::forget(addr + 64 * page_size - 1, 2, true);
    CHECK(ww::page_banned(r, 63) && ww::page_banned(r, 64));
    CHECK(!ww::page_banned(r, 62) && !ww::page_banned(r, 65));
    CHECK(!ww::arm(r, 61, 6));
    CHECK((take(r) == Pages{61, 62, 66}));
    CHECK(!ww::any_valid(r, 0, 160));
    ww::forget(addr + 63 * page_size, 1, false);
    CHECK(ww::page_banned(r, 63));
    CHECK(ww::arm(r, 65, 1));
    ww::forget(addr + 65 * page_size, 1, true);
    CHECK(!ww::arm(r, 65, 1) && take(r) == Pages{65});
    check_stats(1, 0);
    check_stats(0, 0);
    ww::region_destroy(r);
    nxrt::mem::notify_write_watch_forget(addr, size);
    CHECK(munmap(data, size) == 0);
}

void capture_versions() {
    namespace mem = nxrt::mem;
    constexpr uint64_t size = 128 * page_size;
    CHECK(mem::heap_create(size) && mem::heap_commit(0, size));
    auto* data = reinterpret_cast<uint8_t*>(mem::kHeapBase);
    for (unsigned p = 0; p < 128; ++p) std::memset(data + p * page_size, p, page_size);
    auto* r = ww::region_create(mem::kHeapBase, size);
    // Cross both a 64-page tracker chunk and a 64 KiB VAMM granule.
    std::vector<uint8_t> snapshot(20 * page_size);
    CHECK(ww::arm_copy(r, 61, 20, snapshot.data()));
    CHECK(!std::memcmp(snapshot.data(), data + 61 * page_size, snapshot.size()));
    CHECK(ww::capture_valid(r, 61, 20) && !ww::capture_valid(r, 61, 21));
    CHECK(!ww::capture_valid(r, 0, 80) && !ww::capture_valid(r, 127, 2));

    auto alias = mem::heap_alias(0, size, 0, mem::Prot::RW);
    CHECK(alias);
    std::thread writer([alias] {
        reinterpret_cast<uint8_t*>(alias)[64 * page_size] = 0xcc;
    });
    writer.join();
    CHECK(ww::capture_valid(r, 61, 20) && snapshot[3 * page_size] == 64);
    CHECK(take(r) == Pages{64});
    CHECK(!ww::capture_valid(r, 61, 20));
    CHECK(ww::arm_copy(r, 64, 1, snapshot.data()) && snapshot.front() == 0xcc);

    ww::invalidate(r, 62, 1);
    CHECK(!ww::capture_valid(r, 61, 3) && ww::capture_valid(r, 63, 18));
    ww::release_written(r, 63);
    CHECK(!ww::capture_valid(r, 63, 1));
    mem::notify_write_watch_forget(mem::kHeapBase + 64 * page_size, page_size);
    CHECK(!ww::capture_valid(r, 64, 1));
    CHECK(mem::heap_decommit(64 * page_size, mem::protection_page_size()));
    CHECK(!ww::arm_copy(r, 64, 1, snapshot.data()));
    CHECK(mem::heap_commit(64 * page_size, mem::protection_page_size()));
    data[64 * page_size] = 0x77;
    CHECK(ww::arm_copy(r, 64, 1, snapshot.data()) && snapshot.front() == 0x77);
    CHECK(ww::capture_valid(r, 64, 1));
    ww::forget(mem::kHeapBase + 64 * page_size, 1, true);
    CHECK(!ww::capture_valid(r, 64, 1) && !ww::arm_copy(r, 64, 1, snapshot.data()));
    ww::region_destroy(r);
    CHECK(mem::heap_alias_unmap(alias));
    mem::shutdown();
}
void mapping_hole(bool capture) {
    const long host_page = sysconf(_SC_PAGESIZE);
    CHECK(host_page >= long(page_size) && host_page % page_size == 0);
    const size_t size = 3 * host_page;
    const unsigned hole = host_page / page_size;
    auto* data = map_pages(size);
    auto* r = ww::region_create(reinterpret_cast<uint64_t>(data), size);
    CHECK(r && ww::arm(r, 0, 3 * hole));
    CHECK(munmap(data + host_page, host_page) == 0);

    // The first page decides any_valid even if its speculative batch hit the hole.
    CHECK(ww::any_valid(r, 0, 3 * hole));
    check_stats(0, 0);
    data[size - 1] ^= 1;
    Pages expected, observed;
    for (unsigned i = hole; i < 2 * hole; ++i) expected.push_back(i);
    if (capture) {
        ww::capture_poll(r, observed);
        CHECK(observed == Pages{3 * hole - 1});
    } else {
        expected.push_back(3 * hole - 1);
    }
    CHECK(take(r) == expected);
    check_stats(0, hole);  // one host page can contain several 4 KiB guest pages
    CHECK(ww::all_valid(r, 0, hole));
    CHECK(!ww::any_valid(r, hole, hole));
    const unsigned valid_end = capture ? 3 * hole : 3 * hole - 1;
    CHECK(ww::all_valid(r, 2 * hole, valid_end - 2 * hole));
    CHECK(ww::page_valid(r, 3 * hole - 1) == capture);

    // A failed arm drops both its successful prefix and previously armed siblings.
    CHECK(!ww::arm(r, 0, 3 * hole));
    CHECK(!ww::any_valid(r, 0, 3 * hole));
    expected.clear();
    for (unsigned i = 0; i < hole; ++i) expected.push_back(i);
    for (unsigned i = 2 * hole; i < valid_end; ++i) expected.push_back(i);
    CHECK(take(r) == expected);
    check_stats(0, 1);
    ww::region_destroy(r);
    CHECK(munmap(data, host_page) == 0);
    CHECK(munmap(data + 2 * host_page, host_page) == 0);
}
}

int main() {
    large_ranges();
    lifecycle();
    mapping_hole(false);
    mapping_hole(true);
    capture_versions();
    return 0;
}
