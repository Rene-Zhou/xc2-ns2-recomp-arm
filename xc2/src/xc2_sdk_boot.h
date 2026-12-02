// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "nxrt/dispatch.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace xc2 {
inline void install_rtld_flag_hook(uint64_t rtld_base) {
    nxrt::hook_add_entry(rtld_base + 0x1470, [](Ctx*, uint64_t site, void*) -> int {
        const auto flag = site - 0x1470 + 0x3000;
        if (nxrt::mem::is_mapped(flag, sizeof(uint32_t)) && (nxrt::mem::vm_query(flag).perm & 2))
            *reinterpret_cast<uint32_t*>(flag) = 1;
        return 1;
    });
}

inline void install_retail_sdk_boot(uint64_t sdk_base, uint32_t main_handle) {
    // The retail SDK compares this boot parameter with the thread handle returned by Horizon.
    // Install after adopting the main guest thread, before its ThreadManager constructor runs.
    if (std::getenv("XC2_301_BOOTPARAM")) {
        nxrt::hook_add_entry(sdk_base + 0x170030, [](Ctx*, uint64_t site, void* user) -> int {
            const uint32_t handle = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(user));
            const uint64_t pptr = site - 0x170030 + 0xe75408;
            uint64_t block = 0;
            if (nxrt::mem::is_mapped(pptr, 8))
                std::memcpy(&block, reinterpret_cast<const void*>(static_cast<uintptr_t>(pptr)), 8);
            if (block && nxrt::mem::is_mapped(block, 4)) {
                std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(block)), &handle, 4);
                static std::atomic<int> n{0};
                if (n.fetch_add(1) == 0)
                    NXLOG_W("boot", "3.0.1 boot parameter block 0x%llx: main thread handle 0x%x written",
                            static_cast<unsigned long long>(block), handle);
            }
            return 0;
        }, reinterpret_cast<void*>(static_cast<uintptr_t>(main_handle)));
        NXLOG_W("boot", "3.0.1 boot parameter hook armed at sdk+0x170030 (XC2_301_BOOTPARAM)");
    }
    // The retail module set omits the startup call that initializes its virtual-address
    // allocator. Invoke the SDK initializer before AllocateAddressRegion uses manager+0x40.
    if (std::getenv("XC2_301_VAMM")) {
        nxrt::hook_add_entry(sdk_base + 0x16dcc0, [](Ctx* c, uint64_t site, void*) -> int {
            const uint64_t mgr = c->x[0];
            uint64_t inited = 0;
            if (nxrt::mem::is_mapped(mgr + 0x40, 8))
                std::memcpy(&inited, reinterpret_cast<const void*>(static_cast<uintptr_t>(mgr + 0x40)), 8);
            {
                static std::atomic<int> n{0};
                if (n.fetch_add(1) < 4)
                    NXLOG_I("boot", "VammManager::AllocateAddressRegion(mgr 0x%llx, out 0x%llx, size 0x%llx), +0x40 = 0x%llx",
                            static_cast<unsigned long long>(mgr), static_cast<unsigned long long>(c->x[1]),
                            static_cast<unsigned long long>(c->x[2]), static_cast<unsigned long long>(inited));
            }
            if (!inited) {
                static std::atomic<int> n{0};
                const Ctx saved = *c;
                c->x[0] = mgr;
                nxrt::dispatch_call(c, site - 0x16dcc0 + 0x16daa0);
                *c = saved;
                uint64_t after = 0;
                if (nxrt::mem::is_mapped(mgr + 0x40, 8))
                    std::memcpy(&after, reinterpret_cast<const void*>(static_cast<uintptr_t>(mgr + 0x40)), 8);
                if (n.fetch_add(1) == 0)
                    NXLOG_W("boot", "VammManager 0x%llx: InitializeIfEnabled called, +0x40 0x%llx -> 0x%llx",
                            static_cast<unsigned long long>(mgr), static_cast<unsigned long long>(inited),
                            static_cast<unsigned long long>(after));
            }
            return 0;
        }, nullptr);
        NXLOG_W("boot", "VAMM init hook armed at sdk+0x16dcc0 (XC2_301_VAMM)");
    }
}
}  // namespace xc2
