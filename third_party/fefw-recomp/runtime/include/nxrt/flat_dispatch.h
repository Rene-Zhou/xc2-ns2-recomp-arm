// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <nxrecomp/ctx.h>
#include <atomic>
#include <bit>
#include <cstdint>

extern "C" {
extern uint32_t* nx_fn_flat;
extern uint64_t nx_fn_flat_n;
extern uintptr_t nx_fn_flat_host;
}

namespace nxrt {

constexpr uint64_t kFlatMainBase = 0x7100000000ull;
inline uint64_t main_flat_index(uint64_t address) {
    return std::rotr(address - kFlatMainBase, 2);  // misaligned targets fall outside the table
}

using FlatGuestFn = void (*)(Ctx*);
inline FlatGuestFn main_flat_function(uint64_t address) {
    const uint64_t index = main_flat_index(address);
    if (index >= std::atomic_ref(nx_fn_flat_n).load(std::memory_order_acquire)) return nullptr;
    const uint32_t offset = std::atomic_ref(nx_fn_flat[index]).load(std::memory_order_acquire);
    return offset ? reinterpret_cast<FlatGuestFn>(nx_fn_flat_host + offset) : nullptr;
}

#ifdef NXRT_LIFT_INLINE_INDIRECT
// Keep a distinct indirect branch at each lifted call site so the host can
// predict its targets independently. Other modules and HLE still use dispatch.
[[gnu::always_inline]] inline void lifted_indirect(Ctx* ctx, uint64_t address) {
    if (FlatGuestFn fn = main_flat_function(address)) fn(ctx);
    else (call_indirect)(ctx, address);
}
#define call_indirect(ctx, address) ::nxrt::lifted_indirect(ctx, address)
#endif

}  // namespace nxrt
