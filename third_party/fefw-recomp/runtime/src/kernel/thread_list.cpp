// SPDX-License-Identifier: GPL-3.0-or-later
// Shared guest thread registers, TLS layout, kernel handles and thread registry.
#include "thread_list.h"
#include "nxrt/config.h"
#include "nxrt/game.h"
#include "nxrt/gauge.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"
#include <algorithm>
#include <cstring>
#include <mutex>

namespace nxrt::kernel {
namespace {
std::mutex g_list_lock;
std::vector<std::shared_ptr<KThread>> g_all;
std::atomic<uint64_t> g_next_id{0x50};
// Removes its gauge when the file's statics are torn down (declared after g_all, so it goes first).
struct GaugeHook {
    const char* name;
    GaugeHook(const char* n, std::function<int64_t()> f) : name(n) { nxrt::gauge_register(n, std::move(f)); }
    ~GaugeHook() { nxrt::gauge_unregister(name); }
};
// Thread objects in the list: live threads plus exited ones that something still refers to (a game handle, a waiter). thread_create drops the
// exited, unreferenced ones, and kernel_reset() drops all of them.
GaugeHook gauge_threads("kernel.threads", [] {
    std::lock_guard guard(g_list_lock);
    const int64_t n = static_cast<int64_t>(g_all.size());
    return n;
});

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

}

uint32_t thread_create(const ThreadParams& p) {
    auto t = std::make_shared<KThread>();
    t->self = t;
    t->id = g_next_id++;
    t->name = p.name.empty() ? "guest-" + std::to_string(t->id) : p.name;
    t->entry = p.entry;
    t->arg = p.arg;
    t->stack_top = p.stack_top;
    t->prio = p.prio;
    int core = p.core == -2 ? 0 : p.core;
    const int top = app_core_count() - 1;
    t->ideal_core = core > top ? top : core;             // Switch 1: the fourth (system) core maps onto core 2
    t->core_mask = 1ull << std::max(0, static_cast<int>(t->ideal_core));

    // TLS region (read through TPIDRRO_EL0) and the static TLS block (TPIDR_EL0). The nn::os convention keeps the thread pointer at
    // TLS +0x1F0. The block holds the 16-byte TCB, then the initial TLS image of the first module that has a PT_TLS segment.
    const TlsInfo& tpl = module_tls_template();
    const uint64_t block_size = align_up(0x1000 > tpl.tp_offset + tpl.mem_size + 0x100 ? 0x1000 : tpl.tp_offset + tpl.mem_size + 0x100, 0x1000);
    t->tls = mem::alloc_kernel(0x1000);
    t->tp_block = mem::alloc_kernel(block_size);
    if (!t->tls || !t->tp_block) {
        NXLOG_E("thread", "out of kernel memory for the TLS of a new thread");
        return 0;
    }
    if (tpl.file_size) std::memcpy(reinterpret_cast<void*>(t->tp_block + tpl.tp_offset), reinterpret_cast<const void*>(tpl.init_addr), static_cast<size_t>(tpl.file_size));
    *reinterpret_cast<uint64_t*>(t->tls + 0x1F0) = t->tp_block;
    // xc2 experiment: the SDK 3.5-era code reads the thread pointer at TLS +0x1F8 (0x1F0 is the SDK 22 place)
    *reinterpret_cast<uint64_t*>(t->tls + 0x1F8) = t->tp_block;

    std::memset(&t->ctx, 0, sizeof t->ctx);
    t->ctx.ex_addr = ~0ull;
    t->ctx.x[0] = p.arg;
    t->ctx.x[31] = p.stack_top;
    t->ctx.tpidr = t->tp_block;
    t->ctx.tpidrro = t->tls;
    t->handle = handle_add(t);
    if (!t->handle) {
        NXLOG_E("thread", "handle table full");
        return 0;
    }
    // The kernel's ThreadLocalRegion current_thread_handle (TLS +0x110): SDK 22's InternalCriticalSection compares a lock's owner with it, so
    // a zero there makes every free mutex look held by its caller (Eden-NS2 k_process.cpp Run, svc_thread.cpp CreateThread write it too).
    *reinterpret_cast<uint32_t*>(t->tls + 0x110) = t->handle;
    std::lock_guard guard(g_list_lock);
    // Thread objects of threads that have exited and that nothing else refers to (the game closed the handle, the host thread dropped its
    // own reference) leave the list. Without this the list grew by every thread the game ever made (S34 soak: 60 an hour).
    g_all.erase(std::remove_if(g_all.begin(), g_all.end(), [](const std::shared_ptr<KThread>& o) { return o->exited && o.use_count() == 1; }), g_all.end());
    g_all.push_back(t);
    return t->handle;
}

std::vector<std::shared_ptr<KThread>> threads() {
    std::lock_guard guard(g_list_lock);
    return g_all;
}

uint64_t thread_count_running() {
    uint64_t n = 0;
    for (auto& t : threads()) n += t->started && !t->exited;
    return n;
}

// Application cores: 3 on Switch 1 (cores 0..2), 6 on Switch 2 (cores 0..5, the game's NPDM ThreadInfo).
// [sched] app_cores = N (experiment, notes/threads.md): the process is told it has N cores (GetInfo CoreMask, core numbers up to N - 1),
// 1..16; a game that sizes its thread pools from the core mask then makes more threads. Cores past the host's physical cores get ideal
// processors on SMT siblings (sched.cpp). Read once.
int app_core_count() {
    static const int n = [] {
        const int def = game::info().platform == game::Platform::Switch2 ? 6 : 3;
        const int64_t v = config_get_int("sched", "app_cores", 0);
        if (v <= 0) return def;
        const int k = static_cast<int>(v > 16 ? 16 : v);
        if (k != def) NXLOG_I("sched", "[sched] app_cores = %d: the process is told it has %d cores (mask 0x%llx), not %d", k, k, (unsigned long long)((1ull << k) - 1), def);
        return k;
    }();
    return n;
}

bool thread_set_priority(KThread& t, int hos_prio) {
    if (hos_prio < 0 || hos_prio > 63) return false;
    t.prio = hos_prio;
    sched_apply(t);
    return true;
}

bool thread_set_core_mask(KThread& t, int ideal, uint64_t mask) {
    std::lock_guard guard(t.placement_lock);
    if (ideal == -3) ideal = t.ideal_core;
    const int n = app_core_count();
    uint64_t usable = mask & ((1ull << n) - 1);
    if (n == 3 && (mask & 8)) usable |= 4;   // Switch 1: the system core maps onto core 2
    if (!usable) return false;
    if (ideal == -2) ideal = 0;
    if (ideal == -1) {                                 // IdealCoreDontCare: the first core of the mask
        ideal = 0;
        for (int k = 0; k < n; k++)
            if (usable >> k & 1) { ideal = k; break; }
    }
    if (ideal >= 0) {
        if (ideal > n - 1) ideal = n - 1;
        if (!(usable >> ideal & 1)) {                 // ideal core outside the mask: take the first core of the mask
            for (int k = 0; k < n; k++)
                if (usable >> k & 1) { ideal = k; break; }
        }
        t.ideal_core = ideal;
    }
    t.core_mask = usable;
    sched_apply(t);
    return true;
}

void detail::forget_threads() {
    std::lock_guard guard(g_list_lock);
    g_all.clear();
}
}
