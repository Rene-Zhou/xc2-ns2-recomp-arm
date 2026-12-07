// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/eh.h"
#include "nxrt/fiber.h"
#include "nxrt/kernel.h"
#include "nxrt/memory.h"
#include "nxrt/nxmodule.h"
#include <cfenv>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {
constexpr uint64_t sdk = 0x7500000000;
constexpr uint64_t init = sdk + 4, fini = sdk + 8, yield = sdk + 12, current = sdk + 16;
const DynSym symbols[] = {
    {"_ZN2nn2os15InitializeFiberEPNS0_9FiberTypeEPFS2_PvES3_S3_mi", init, 1},
    {"_ZN2nn2os13FinalizeFiberEPNS0_9FiberTypeE", fini, 1},
    {"_ZN2nn2os13SwitchToFiberEPNS0_9FiberTypeE", yield, 1},
    {"_ZN2nn2os15GetCurrentFiberEv", current, 1},
};
uint64_t first, next, first_stack, root_id, exiting_fiber;
constexpr uint64_t first_fn = sdk + 64, next_fn = sdk + 68;
int step = 0;

void require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "fiber test: %s\n", message);
        std::abort();
    }
}

void call(Ctx* ctx, uint64_t address, uint64_t arg) {
    ctx->x[0] = arg;
    nxrt::dispatch_call(ctx, address);
}

void nested_guest(Ctx* ctx, uint64_t) {
    require(nxrt::eh::catch_frame_depth() == 1, "new guest inherited caller's catch frames");
    volatile uint64_t host_local = 0xb1ce;
    ctx->x[19] = 0xf1be;
    ctx->v[11].d[1] = 0x1234;
    ctx->x[30] = first_fn + 16;
    ctx->x[31] -= 32;
    require(std::fesetround(FE_DOWNWARD) == 0, "set floating-point rounding");
    step = 1;
    call(ctx, yield, root_id);
    require(step == 2 && host_local == 0xb1ce, "suspended host call frame was lost");
    require(ctx->x[19] == 0xf1be && ctx->v[11].d[1] == 0x1234 &&
            ctx->x[31] == first_stack + 4096 - 32, "guest registers or stack were lost");
    require(nxrt::kernel::current_ctx() == ctx && nxrt::eh::catch_frame_depth() == 1,
            "guest context or catch frame followed the previous pthread");
    require(ctx->tpidr == 22 && std::fegetround() == FE_DOWNWARD, "worker TLS or fiber FP state was stale");
    call(ctx, current, 0);
    require(ctx->x[0] == first, "resumed the wrong fiber");
    step = 3;
    ctx->x[0] = next; // Returning selects another fiber whose caller is the new worker's root.
}

void guest_entry(Ctx* ctx) {
    const auto threads = nxrt::diag_threads();
    require(threads.size() == 1 && threads[0].ctx == ctx && nxrt::diag_thread_ctx() == ctx,
            "diagnostics did not follow executing fiber");
    require(ctx->x[0] == 42 && ctx->x[30] == 0 && ctx->x[31] == first_stack + 4096,
            "entry ABI or stack alignment");
    require(ctx->ex_addr == ~uint64_t(0) && ctx->tpidr == 11, "entry worker state");
    nx_catch_call(ctx, nested_guest);
}

void next_entry(Ctx* ctx) {
    require(step == 3 && ctx->x[0] == 7, "return-to-fiber destination");
    call(ctx, current, 0);
    require(ctx->x[0] == next && nxrt::eh::catch_frame_depth() == 0, "new fiber context");
    step = 4;
    call(ctx, yield, 0); // Null always yields to this pthread's root.
    require(step == 5, "explicit resume after yielding to root");
    step = 6;
    ctx->x[0] = 0; // Entry completion with no successor returns to its caller.
}

void create(Ctx* ctx, uint64_t id, uint64_t entry, uint64_t arg, uint64_t stack) {
    ctx->x[1] = entry;
    ctx->x[2] = arg;
    ctx->x[3] = stack;
    ctx->x[4] = 4099;
    call(ctx, init, id);
}

void exit_entry(Ctx*) { nxrt::kernel::thread_exit(); }

void exit_worker(Ctx* ctx) {
    call(ctx, yield, exiting_fiber);
    require(false, "thread exit returned to guest code");
}

void root_body(Ctx* ctx, uint64_t) {
    ctx->x[19] = 0xfeed;
    call(ctx, yield, first);
    require(step == 1 && ctx->x[19] == 0xfeed && std::fegetround() == FE_TONEAREST, "root state restore");
    require(nxrt::eh::catch_frame_depth() == 1, "root lost its catch frame");
}
}

int main() {
    require(nxrt::mem::init(), "initialize guest memory");
    require(nxrt::kernel::main_thread_adopt(1 << 16, "fiber-one"), "adopt first worker");
    NxModule module{"sdk", 0, sdk, sdk + 128, nullptr, 0, symbols, 4, nullptr, 0, nullptr};
    require(nxrt::nxmodule_register(nullptr, &module, nxrt::kAbiVersion).ok(), "register SDK fixture");
    nxrt::install_fiber_hle();
    for (const auto& sym : symbols)
        require(nxrt::fn_lookup(sym.value) && nxrt::fn_lookup(sym.value) == nxrt::hle_lookup(sym.name),
                "bind import and SDK function address");
    nxrt::fn_register(first_fn, guest_entry);
    nxrt::fn_register(next_fn, next_entry);
    auto* ctx = nxrt::kernel::current_ctx();
    call(ctx, current, 0);
    root_id = ctx->x[0];
    require(root_id != 0, "first root identity");
    first = nxrt::mem::alloc_kernel(256);
    next = nxrt::mem::alloc_kernel(256);
    first_stack = nxrt::mem::alloc_kernel(8192);
    ctx->tpidr = 11;
    create(ctx, first, first_fn, 42, first_stack);
    create(ctx, next, next_fn, 7, nxrt::mem::alloc_kernel(8192));
    nx_catch_call(ctx, root_body);
    nxrt::kernel::main_thread_release();
    std::thread worker([] {
        require(nxrt::kernel::main_thread_adopt(1 << 16, "fiber-two"), "adopt second worker");
        auto* ctx = nxrt::kernel::current_ctx();
        call(ctx, current, 0);
        require(ctx->x[0] && ctx->x[0] != root_id, "second worker has its own root");
        ctx->tpidr = 22;
        step = 2;
        call(ctx, yield, first);
        require(step == 4, "completed fiber did not chain to successor");
        call(ctx, yield, first);
        require(step == 4, "completed fiber restarted");
        step = 5;
        call(ctx, yield, next);
        require(step == 6, "successor did not finish at its caller");
        call(ctx, fini, first);
        call(ctx, fini, next);
        nxrt::kernel::main_thread_release();
    });
    worker.join();

    // svcExitThread on a fiber must run pthread exit/cleanup on the worker's original stack.
    require(nxrt::kernel::main_thread_adopt(1 << 16, "fiber-exit-manager"), "adopt exit manager");
    ctx = nxrt::kernel::current_ctx();
    exiting_fiber = nxrt::mem::alloc_kernel(256);
    nxrt::fn_register(sdk + 72, exit_entry);
    nxrt::fn_register(sdk + 76, exit_worker);
    create(ctx, exiting_fiber, sdk + 72, 0, nxrt::mem::alloc_kernel(8192));
    nxrt::kernel::ThreadParams params{};
    params.entry = sdk + 76;
    params.stack_top = nxrt::mem::alloc_kernel(8192) + 8192;
    params.name = "fiber-exit-worker";
    const auto handle = nxrt::kernel::thread_create(params);
    require(handle && nxrt::kernel::thread_start(handle) == 0, "start exiting worker");
    require(nxrt::kernel::thread_join(handle, 5000), "join worker after exit from a fiber");
    call(ctx, fini, exiting_fiber);
    nxrt::kernel::main_thread_release();
    unsigned remaining = 0;
    nxrt::fiber_dump([](void* p, uint64_t, uint64_t, uint64_t, uint64_t, int) {
        ++*static_cast<unsigned*>(p);
    }, &remaining);
    require(remaining == 0, "finalization or thread release retained a fiber");
    require(nxrt::diag_threads().empty(), "diagnostics retained an exited guest thread");
    nxrt::mem::shutdown();
}
