// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ftrace.h"
#include "memory.h"
#include <nxrecomp/ctx.h>
#include <atomic>
#include <bit>
#include <cstdint>

namespace nxrt {
using FlatGuestFn = void (*)(Ctx*);
}

extern "C" {
extern uint32_t* nx_fn_flat;
extern uint64_t nx_fn_flat_n;
extern uintptr_t nx_fn_flat_host;
extern uint32_t* nx_sdk_flat;
extern uint64_t nx_sdk_flat_n;
extern nxrt::FlatGuestFn nx_hle_fast_table[];
extern uint64_t nx_hle_fast_n;
}

namespace nxrt {

constexpr uint64_t kFlatMainBase = 0x7100000000ull;
constexpr uint64_t kFlatSdkBase = 0x7500000000ull;
constexpr uint64_t kFlatHleBase = mem::kHleBase;
inline uint64_t main_flat_index(uint64_t address) {
    return std::rotr(address - kFlatMainBase, 2);  // misaligned targets fall outside the table
}

inline uint64_t sdk_flat_index(uint64_t address) {
    return std::rotr(address - kFlatSdkBase, 2);
}

// The count publishes both the table pointer and the common host image base.
inline FlatGuestFn flat_function_at(uint64_t index, uint32_t* const& table, uint64_t& count) {
    if (index >= std::atomic_ref(count).load(std::memory_order_acquire)) return nullptr;
    const uint32_t offset = std::atomic_ref(table[index]).load(std::memory_order_acquire);
    return offset ? reinterpret_cast<FlatGuestFn>(nx_fn_flat_host + offset) : nullptr;
}

inline FlatGuestFn main_flat_function(uint64_t address) {
    return flat_function_at(main_flat_index(address), nx_fn_flat, nx_fn_flat_n);
}

inline FlatGuestFn sdk_flat_function(uint64_t address) {
    return flat_function_at(sdk_flat_index(address), nx_sdk_flat, nx_sdk_flat_n);
}

inline FlatGuestFn hle_flat_function(uint64_t address) {
    const uint64_t index = std::rotr(address - kFlatHleBase, 4);
    if (index >= std::atomic_ref(nx_hle_fast_n).load(std::memory_order_acquire) || ft::on()) return nullptr;
    return std::atomic_ref(nx_hle_fast_table[index]).load(std::memory_order_acquire);
}

#ifdef NXRT_LIFT_INLINE_INDIRECT
#ifndef NXRT_LIFT_MODULE_BASE
#define NXRT_LIFT_MODULE_BASE 0x7100000000ull
#endif
// Keep a distinct indirect branch at each lifted call site so the host can
// predict its targets independently. The lookup order is local to each module.
[[gnu::always_inline]] static inline void lifted_indirect(Ctx* ctx, uint64_t address) {
#if NXRT_LIFT_MODULE_BASE == 0x7500000000ull
    if (FlatGuestFn fn = sdk_flat_function(address)) fn(ctx);
    else if (FlatGuestFn fn = hle_flat_function(address)) fn(ctx);
    else if (FlatGuestFn fn = main_flat_function(address)) fn(ctx);
#else
    if (FlatGuestFn fn = main_flat_function(address)) fn(ctx);
    else if (FlatGuestFn fn = hle_flat_function(address)) fn(ctx);
    else if (FlatGuestFn fn = sdk_flat_function(address)) fn(ctx);
#endif
    else (call_indirect)(ctx, address);
}
#define call_indirect(ctx, address) ::nxrt::lifted_indirect(ctx, address)
#endif

}  // namespace nxrt
