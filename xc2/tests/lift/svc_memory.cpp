// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/config.h"
#include "nxrt/kernel.h"
#include "nxrt/memory.h"
#include "nxrt/svc.h"

#include <cstdio>
#include <string_view>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#endif
#ifdef TEST_WRITE_WATCH
#include "nxrt/write_watch.h"
#endif

namespace mem = nxrt::mem;
namespace {
Ctx call(uint32_t number, uint64_t a0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0) {
    Ctx ctx{};
    ctx.x[0] = a0;
    ctx.x[1] = a1;
    ctx.x[2] = a2;
    ctx.x[3] = a3;
    nxrt::svc_dispatch(&ctx, number);
    return ctx;
}
// Print the failing operation so a host-specific page-size regression is visible in CTest.
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return false; } } while (false)

uint32_t& word(uint64_t addr) { return *reinterpret_cast<uint32_t*>(addr); }
uint64_t map(uint64_t addr, uint64_t bytes) { return call(0x2C, addr, bytes).x[0]; }
uint64_t unmap(uint64_t addr, uint64_t bytes) { return call(0x2D, addr, bytes).x[0]; }

constexpr auto pg = mem::kPage;
constexpr auto granule = mem::kAllocGranularity;

bool physical_pages(uint64_t base) {
    using namespace nxrt::kernel;
    CHECK(map(base + 1, pg) == kInvalidAddress);
    CHECK(unmap(base, 0) == kInvalidSize);
    CHECK(map(base, pg / 2) == kInvalidSize);
    CHECK(map(UINT64_MAX - pg + 1, pg) == kInvalidMemoryState);
    CHECK(map(mem::kHeapBase, pg) == kInvalidMemoryState);
    CHECK(unmap(base, pg) == 0);

    // A reservation unknown to the guest blocks the second granule.
    CHECK(mem::reserve_fixed(base + granule, granule, "occupied"));
    CHECK(map(base, 2 * granule) == kInvalidMemoryState);
    CHECK(mem::vm_query(base).state == mem::kMemFree);
    CHECK(mem::reserve_fixed(base, granule, "rollback check"));
    CHECK(mem::release_fixed(base) && mem::release_fixed(base + granule));

    CHECK(map(base, 2 * pg) == 0);
    word(base) = 91;
    word(base + pg) = 82;
    CHECK(map(base, 2 * pg) == 0 && word(base) == 91 && word(base + pg) == 82);
#ifdef TEST_WRITE_WATCH
    auto* watch = mem::ww::region_create(base, 2 * pg);
    CHECK(watch && mem::ww::arm(watch, 0, 2));
#endif
    CHECK(unmap(base + pg, pg) == 0);
    CHECK(mem::vm_query(base).size == pg && mem::vm_query(base + pg).state == mem::kMemFree);
    CHECK(map(base + pg, pg) == 0 && word(base) == 91 && word(base + pg) == 0);
#ifdef TEST_WRITE_WATCH
    std::vector<uint64_t> dirty;
    mem::ww::take_written(watch, dirty);
    CHECK(dirty == std::vector<uint64_t>({0, 1}));
    mem::ww::region_destroy(watch);
#endif

    CHECK(unmap(base, granule) == 0);

    constexpr uint64_t large = 8u << 20;
    CHECK(map(base, large) == 0);
    word(base + large - pg) = 18;
    CHECK(unmap(base, large) == 0 && map(base, large) == 0);
    CHECK(word(base + large - pg) == 0 && unmap(base, large) == 0);
    nxrt::config_set("memory", "app_memory_mb", "1");
    CHECK(map(base, 1u << 20) == 0);
    CHECK(map(base, (1u << 20) + pg) == kOutOfMemory);
    CHECK(mem::vm_query(base + (1u << 20)).state == mem::kMemFree);
    CHECK(unmap(base, 1u << 20) == 0);
    return true;
}

#ifdef __APPLE__
bool in_guest_segment(uint64_t addr, uint64_t size) {
    unsigned long length = 0;
    const auto start = reinterpret_cast<uint64_t>(
        getsegmentdata(&_mh_execute_header, "__NXRT_GUEST", &length));
    return length == 0x1000000000ull && start == 0x7000000000ull + _dyld_get_image_vmaddr_slide(0)
        && addr >= start && size <= length && addr - start <= length - size;
}

bool darwin_guest_ranges() {
    using namespace nxrt::kernel;
    const uint64_t base = mem::alias_base();
    const uint64_t size = mem::alias_size();
    CHECK(base && size);
    if (size < mem::kAliasSize) {
        CHECK(base + size <= 0x0fc0000000ull);
        CHECK(map(base, granule) == 0);
        CHECK(unmap(base, granule) == 0);
        CHECK(map(base, 60ull << 30) == kInvalidMemoryState);
        CHECK(map(base + size, granule) == kInvalidMemoryState);
    }

    for (unsigned cycle = 0; cycle < 4; ++cycle) {
        CHECK(mem::commit(mem::kStackBase, granule, mem::Prot::RW));
        CHECK(word(mem::kStackBase) == 0);
        word(mem::kStackBase) = 42;
        CHECK(!mem::reserve_fixed(mem::kStackBase + granule, granule, "stack overlap"));
        CHECK(!mem::reserve_fixed(mem::kStackBase - granule, 2 * granule, "stack overlap"));
        CHECK(word(mem::kStackBase) == 42);
        mem::shutdown();
        CHECK(!mem::is_mapped(mem::kStackBase, 1));
        vm_address_t claim = mem::kStackBase;
        const auto result = vm_allocate(mach_task_self(), &claim, granule, VM_FLAGS_FIXED);
        if (in_guest_segment(mem::kStackBase, granule)) {
            CHECK(result == KERN_NO_SPACE);
        } else {
            CHECK(result == KERN_SUCCESS || result == KERN_NO_SPACE);
            if (result == KERN_SUCCESS) CHECK(vm_deallocate(mach_task_self(), claim, granule) == KERN_SUCCESS);
        }
        CHECK(mem::init());
    }
    return true;
}
#endif

bool mapping_subpages(uint64_t heap, uint64_t stack, uint64_t base) {
    using namespace nxrt::kernel;
    const auto shared = call(0x50, 0, pg, 3, 3);
    CHECK(shared.x[0] == 0);
    CHECK(call(0x13, shared.x[1], base + granule + pg, pg, 3).x[0] == 0);
    CHECK(map(base, granule + 2 * pg) == kInvalidMemoryState);
    CHECK(map(base, 2 * pg) == 0);
    CHECK(unmap(base, granule + 2 * pg) == kInvalidMemoryState);
    CHECK(mem::vm_query(base).state == mem::kMemAlias);
    CHECK(call(0x14, shared.x[1], base + granule + pg, pg).x[0] == 0);
    CHECK(call(0x16, shared.x[1]).x[0] == 0);

    CHECK(call(0x02, heap + pg, pg, 1).x[0] == 0);
    CHECK(mem::vm_query(heap + pg).perm == 1 && mem::vm_query(heap).perm == 3);
    word(heap) = 73;
    CHECK(call(0x04, stack + pg, base + pg, pg).x[0] == 0);
    CHECK(call(0x04, stack + 2 * pg, heap + pg, pg).x[0] == 0);
    CHECK(mem::vm_query(base + pg).perm == 0 && mem::vm_query(base).perm == 3);
    word(base) = 45;
    word(stack + pg) = 36;
    word(stack + 2 * pg) = 27;
    CHECK(call(0x05, stack + pg, base + pg, pg).x[0] == 0);
    CHECK(word(base + pg) == 36 && mem::vm_query(stack + pg).state == mem::kMemFree);
    CHECK(call(0x05, stack + 2 * pg, heap + pg, pg).x[0] == 0);
    CHECK(word(heap + pg) == 27 && word(heap) == 73 && mem::vm_query(heap + pg).perm == 1);
    CHECK(call(0x02, heap + pg, pg, 3).x[0] == 0);
    CHECK(unmap(base, granule) == 0);

    CHECK(map(base, 2 * granule) == 0);
    // Source spans two separate physical reservations.
    CHECK(call(0x04, stack, base + granule - pg, pg * 2).x[0] == 0);
    CHECK(call(0x05, stack, base + granule - pg, pg * 2).x[0] == 0);
    CHECK(unmap(base, 2 * granule) == 0);
    return true;
}

}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "physical") {
        // Physical SVCs can back any free address in the ASLR region. Exercise
        // them independently of reserving the heap, thread stacks and kernel.
        nxrt::svc_init();
        for (uint64_t base = 0x7000000000; base < mem::kSdkBase; base += 1ull << 30) {
            if (!mem::reserve_fixed(base, 8u << 20, "test range")) continue;
            if (!mem::release_fixed(base)) return 1;
            return physical_pages(base) ? 0 : 1;
        }
        std::fputs("No free physical-memory test range\n", stderr);
        return 1;
    }
    if (!mem::init()) return 1;
    nxrt::svc_init();
#ifdef __APPLE__
    if (!darwin_guest_ranges()) return 1;
#endif
    const uint64_t page = mem::protection_page_size();
    const uint64_t heap = call(0x01, 0, 2u << 20).x[1];
    if (heap != mem::kHeapBase || call(0x01, 0, 1).x[0] != nxrt::kernel::kInvalidSize) return 1;
    const uint64_t source = heap + page;
    auto* word = reinterpret_cast<uint32_t*>(source);
    *word = 17;
    const uint64_t stack = mem::kStackBase + mem::kAllocGranularity;
    if (call(0x04, stack, source, page).x[0] || mem::is_mapped(source, 1)) return 1;
    if (*reinterpret_cast<uint32_t*>(stack) != 17) return 1;
    *reinterpret_cast<uint32_t*>(stack) = 23;
    if (call(0x05, stack, source, page).x[0] || *word != 23 || mem::is_mapped(stack, 1)) return 1;

    Ctx transfer = call(0x15, 0, source, pg, 3);
    if (transfer.x[0]) return 1;
    const uint64_t dst = mem::alias_base() + mem::kAllocGranularity;
    if (call(0x51, transfer.x[1], dst + pg, pg, 3).x[0]) return 1;
    *reinterpret_cast<uint32_t*>(dst + pg) = 42;
    if (call(0x52, transfer.x[1], dst + pg, pg).x[0] || *word != 42 || mem::is_mapped(dst, 1)) return 1;
    if (call(0x16, transfer.x[1]).x[0]) return 1;

    // QueryMemory writes a 0x28-byte guest record. The state and permissions occupy words 4 and 6.
    uint32_t info[10]{};
    if (call(0x06, reinterpret_cast<uint64_t>(info), 0, source).x[0]
        || info[4] != mem::kMemHeap || info[6] != 3) return 1;
    if (!mapping_subpages(heap, stack, dst)) return 1;
    if (call(0x01, 0, 0).x[0] || mem::is_mapped(source, 1)) return 1;
    if (nxrt::svc_unknown_total()) return 1;
    std::puts("Guest heap, stack, transfer-memory mapping and QueryMemory passed");
    mem::shutdown();
}
