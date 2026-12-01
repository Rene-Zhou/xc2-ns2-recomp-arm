// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/xc2_sdk_boot.h"
#include <cstdio>

namespace {
unsigned calls;
void init_address_manager(Ctx* ctx) {
    *reinterpret_cast<uint64_t*>(ctx->x[0] + 0x40) = 0x1000;
    ctx->x[1] = 0;
    ++calls;
}
}

int main() {
    namespace mem = nxrt::mem;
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
    nx_hook_entry(&ctx, sdk + 0x16dcc0);
    nx_hook_entry(&ctx, sdk + 0x16dcc0);
    if (calls != 1 || ctx.x[0] != block || ctx.x[1] != 123) return 1;
    std::puts("The retail boot block holds the adopted thread handle; the address manager initialized once.");
    mem::shutdown();
}
