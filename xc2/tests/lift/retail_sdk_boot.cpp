// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/xc2_sdk_boot.h"
#include <cstdio>

namespace {
unsigned calls;
void init_address_manager(Ctx* ctx) {
    *reinterpret_cast<uint64_t*>(ctx->x[0] + 0x40) = 0x1000;
    ctx->x[1] = 0;
    ctx->x[2] = 0;
    ++calls;
}
}

int main() {
    namespace mem = nxrt::mem;
    using xc2::clamp_vamm_region_size;
    constexpr uint64_t gib = uint64_t{1} << 30;
    constexpr uint64_t alignment = 0x200000;
    constexpr uint64_t retail = 60 * gib;
    constexpr uint64_t reduced = 49 * gib + alignment;
    if (clamp_vamm_region_size(retail, mem::kAliasSize, 0) != retail ||
        clamp_vamm_region_size(UINT64_MAX, mem::kAliasSize, 0) != UINT64_MAX ||
        clamp_vamm_region_size(retail, reduced, 0) != ((reduced / 4) & ~(alignment - 1)) ||
        clamp_vamm_region_size(retail, 4 * alignment - 1, 0) != 0 ||
        clamp_vamm_region_size(retail, 0, 0) != 0 ||
        clamp_vamm_region_size(0, reduced, 3) != 0 ||
        clamp_vamm_region_size(retail, reduced, -1) != retail ||
        clamp_vamm_region_size(retail, reduced, 40) != 40 * gib ||
        clamp_vamm_region_size(retail, mem::kAliasSize, 8) != 8 * gib ||
        clamp_vamm_region_size(UINT64_MAX, reduced, INT64_MAX) != UINT64_MAX ||
        clamp_vamm_region_size(123, reduced, 0) != 123) return 1;
    constexpr uint64_t sdk = 0x7500000000;
    constexpr uint64_t slot = sdk + 0xe75408;
    const auto page = mem::kAllocGranularity;
    const auto page_start = slot & ~(page - 1);
    if (!mem::init() || !mem::reserve_fixed(page_start, page, "SDK boot parameters") ||
        !mem::commit(page_start, page, mem::Prot::RW)) return 1;
    const auto block = mem::alloc_kernel(page);
    if (!block) return 1;
    *reinterpret_cast<uint64_t*>(slot) = block;
    constexpr uint32_t main_handle = 0x1001;
    xc2::install_retail_sdk_boot(sdk, main_handle);
    nxrt::fn_register(sdk + 0x16daa0, init_address_manager);
    Ctx ctx{};
    nx_hook_entry(&ctx, sdk + 0x170030);
    if (*reinterpret_cast<uint32_t*>(block) != main_handle) return 1;
    ctx.x[0] = block;
    ctx.x[1] = 123;
    auto allocate = [&](const char* setting, uint64_t request, uint64_t expected) {
        if (setting) setenv("XC2_301_VAMM_REGION_GB", setting, 1);
        else unsetenv("XC2_301_VAMM_REGION_GB");
        ctx.x[2] = request;
        const int handled = nx_hook_entry(&ctx, sdk + 0x16dcc0);
        return !handled && calls == 1 && ctx.x[0] == block && ctx.x[1] == 123 && ctx.x[2] == expected;
    };
    const auto automatic = clamp_vamm_region_size(retail, mem::alias_size(), 0);
    if (!allocate("8", retail, 8 * gib) || !allocate("8", gib, gib) ||
        !allocate(nullptr, retail, automatic) || !allocate("auto", retail, automatic) ||
        !allocate("0", retail, automatic) || !allocate("off", retail, retail) ||
        !allocate("false", retail, retail) || !allocate("-1", retail, retail)) return 1;
    std::puts("The retail boot block holds the adopted thread handle; the address manager initialized once.");
    mem::shutdown();
}
