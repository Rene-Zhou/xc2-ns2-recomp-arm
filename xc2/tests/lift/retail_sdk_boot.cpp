// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/xc2_sdk_boot.h"
#include <cstdio>

namespace {
namespace mem = nxrt::mem;
using xc2::clamp_vamm_region_size;
constexpr uint64_t mib = 1ull << 20;
constexpr uint64_t gib = 1ull << 30;
constexpr uint64_t alignment = 2 * mib;
constexpr uint64_t retail = 60 * gib;
constexpr uint64_t reserve = 64 * mib;
constexpr uint64_t measured = 57648 * mib + 64 * 1024;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return false; } } while (false)

// Model the SDK's first free gap after its metadata, then the gap after
// each reservation. Leave a guest page on either side before aligning.
bool placement(uint64_t base, uint64_t window, uint64_t expected) {
    const uint64_t span = clamp_vamm_region_size(retail, window, 0);
    CHECK(span == expected);
    CHECK(clamp_vamm_region_size(reserve, window, 0) == reserve);
    uint64_t end = base + 1022 * mib;
    for (const auto size : {span, span, reserve}) {
        const auto start = (end + mem::kPage + alignment - 1) & ~(alignment - 1);
        CHECK(start >= end + mem::kPage && start % alignment == 0);
        end = start + size;
        CHECK(end <= base + window - mem::kPage);
    }
    return true;
}

bool torna_transition() {
    // Offsets in the second arena. The pool fits the old reservation, but
    // its virtual block advances by a full GiB. Reuse consumes no new span.
    constexpr uint64_t pool = 13483 * mib + mib / 4;
    constexpr uint64_t mapped = 640 * mib + 64 * 1024;
    constexpr uint64_t reused = 13285 * mib + mib / 4;
    constexpr uint64_t block = mib / 4;
    constexpr uint64_t cursor = pool + gib;
    constexpr uint64_t old = (measured / 4) & ~(alignment - 1);
    // Model SDK containment using offsets relative to the registered base.
    const auto contains = [](uint64_t span, uint64_t offset, uint64_t bytes) {
        return offset <= span && bytes <= span - offset;
    };
    CHECK(old == 14412 * mib && contains(old, pool, mapped));
    CHECK(contains(old, reused, block));
    CHECK(cursor + block < retail && !contains(old, cursor, block));
    CHECK(cursor + block - old == 95 * mib + mib / 2);
    for (const auto window : {49 * gib, measured, 57 * gib}) {
        const auto limit = clamp_vamm_region_size(retail, window, 0);
        const auto registered = clamp_vamm_region_size(limit, window, 0);
        // The arena requires a fresh cursor strictly below its limit.
        CHECK(cursor + block < limit);
        CHECK(contains(registered, pool, mapped));
        CHECK(contains(registered, reused, block) && contains(registered, cursor, block));
        // A mapping ending exactly at the arena boundary must fit the SDK
        // registration. Even one extra byte must fall outside it.
        CHECK(contains(registered, limit - block, block));
        CHECK(!contains(registered, limit - block, block + 1));
    }
    return true;
}

unsigned calls;
void init_address_manager(Ctx* ctx) {
    *reinterpret_cast<uint64_t*>(ctx->x[0] + 0x40) = 0x1000;
    ctx->x[1] = 0;
    ctx->x[2] = 0;
    ctx->x[20] = 0;
    ++calls;
}
}

int main() {
    if (!torna_transition() ||
        !placement(mem::kAliasBase, 49 * gib, 16724 * mib) ||
        !placement(mem::kAliasBase - mem::kAllocGranularity, measured, 19216 * mib) ||
        !placement(mem::kAliasBase, 57 * gib, 19456 * mib) ||
        !placement(mem::kAliasBase, mem::kAliasSize, retail)) return 1;
    constexpr uint64_t reduced = 49 * gib;
    if (clamp_vamm_region_size(retail, mem::kAliasSize, 0) != retail ||
        clamp_vamm_region_size(UINT64_MAX, mem::kAliasSize, 0) != UINT64_MAX ||
        clamp_vamm_region_size(retail, 3 * alignment - 1, 0) != 0 ||
        clamp_vamm_region_size(retail, 0, 0) != 0 ||
        clamp_vamm_region_size(32 * gib, reduced, 0) != 32 * gib ||
        clamp_vamm_region_size(0, reduced, 3) != 0 ||
        clamp_vamm_region_size(retail, reduced, -1) != retail ||
        clamp_vamm_region_size(retail, reduced, 40) != 40 * gib ||
        clamp_vamm_region_size(retail, mem::kAliasSize, 8) != 8 * gib ||
        clamp_vamm_region_size(UINT64_MAX, reduced, INT64_MAX) != UINT64_MAX ||
        clamp_vamm_region_size(123, reduced, 0) != 123) return 1;
    constexpr uint64_t main_base = 0x7100000000, sdk = 0x7500000000;
    constexpr uint64_t slot = sdk + 0xe75408;
    const auto page = mem::kAllocGranularity;
    const auto page_start = slot & ~(page - 1);
    if (!mem::init() || !mem::reserve_fixed(page_start, page, "SDK boot parameters") ||
        !mem::commit(page_start, page, mem::Prot::RW)) return 1;
    const auto block = mem::alloc_kernel(page);
    if (!block) return 1;
    *reinterpret_cast<uint64_t*>(slot) = block;
    constexpr uint32_t main_handle = 0x1001;
    xc2::install_retail_sdk_boot(sdk, main_handle, main_base);
    nxrt::fn_register(sdk + 0x16daa0, init_address_manager);
    Ctx ctx{};
    nx_hook_entry(&ctx, sdk + 0x170030);
    if (*reinterpret_cast<uint32_t*>(block) != main_handle) return 1;
    auto allocate = [&](const char* setting, uint64_t request, uint64_t expected) {
        if (setting) setenv("XC2_301_VAMM_REGION_GB", setting, 1);
        else unsetenv("XC2_301_VAMM_REGION_GB");
        // At entry x1 is the span and x2/x3 are flags. The guest saves the
        // adjusted span before passing it as x2 to AllocateAddressRegion.
        const uint64_t arena = block + 0x100;
        ctx.x[0] = arena;
        ctx.x[1] = request;
        ctx.x[2] = 1;
        ctx.x[3] = 0;
        ctx.x[20] = 123;
        CHECK(!nx_hook_entry(&ctx, main_base + 0xb78f80));
        CHECK(ctx.x[0] == arena && ctx.x[1] == expected && ctx.x[2] == 1 && ctx.x[3] == 0 && ctx.x[20] == 123);
        const auto retained = ctx.x[1];
        ctx.x[0] = block;
        ctx.x[1] = arena + 8;
        ctx.x[2] = retained;
        CHECK(!nx_hook_entry(&ctx, sdk + 0x16dcc0));
        CHECK(calls == 1 && ctx.x[0] == block && ctx.x[1] == arena + 8 && ctx.x[2] == retained && ctx.x[20] == 123);
        // A direct SDK call still observes the same policy.
        ctx.x[2] = request;
        CHECK(!nx_hook_entry(&ctx, sdk + 0x16dcc0));
        CHECK(calls == 1 && ctx.x[2] == expected);
        return true;
    };
    const auto automatic = clamp_vamm_region_size(retail, mem::alias_size(), 0);
    if (!allocate(nullptr, retail, automatic) || !allocate(nullptr, retail, automatic) ||
        !allocate(nullptr, reserve, reserve) || !allocate("auto", retail, automatic) ||
        !allocate("auto", 32 * gib, 32 * gib) || !allocate("8", retail, 8 * gib) ||
        !allocate("8", gib, gib) || !allocate("40", retail, 40 * gib) ||
        !allocate("0", retail, automatic) || !allocate("off", retail, retail) ||
        !allocate("false", retail, retail) || !allocate("-1", retail, retail)) return 1;
    std::puts("Boot handle adopted, address manager initialized once, arena and SDK spans agree.");
    mem::shutdown();
}
