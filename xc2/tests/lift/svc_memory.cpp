// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/kernel.h"
#include "nxrt/memory.h"
#include "nxrt/svc.h"

#include <cstdio>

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
}

int main() {
    if (!mem::init()) return 1;
    nxrt::svc_init();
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

    Ctx transfer = call(0x15, 0, source, page, 3);
    if (transfer.x[0]) return 1;
    const uint64_t dst = mem::alias_base() + mem::kAllocGranularity;
    if (call(0x51, transfer.x[1], dst, page, 3).x[0]) return 1;
    *reinterpret_cast<uint32_t*>(dst) = 42;
    if (call(0x52, transfer.x[1], dst, page).x[0] || *word != 42 || mem::is_mapped(dst, 1)) return 1;
    if (call(0x16, transfer.x[1]).x[0]) return 1;

    // QueryMemory writes a 0x28-byte guest record. The state and permissions occupy words 4 and 6.
    uint32_t info[10]{};
    if (call(0x06, reinterpret_cast<uint64_t>(info), 0, source).x[0]
        || info[4] != mem::kMemHeap || info[6] != 3) return 1;
    if (call(0x01, 0, 0).x[0] || mem::is_mapped(source, 1)) return 1;
    if (nxrt::svc_unknown_total()) return 1;
    std::puts("Guest heap, stack, transfer-memory mapping and QueryMemory passed");
    mem::shutdown();
}
