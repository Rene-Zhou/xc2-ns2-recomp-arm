// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/kernel.h"
#include "nxrt/memory.h"
#include "nxrt/svc.h"
#include <cerrno>
#include <cstring>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>

bool exits_with(uint32_t svc, int expected) {
    const auto child = fork();
    if (child < 0) return false;
    if (!child) {
        Ctx ctx{};
        nxrt::svc_dispatch(&ctx, svc);
        _exit(99);  // A terminating Horizon SVC must not return to the next instruction.
    }
    int status = 0;
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    return waited == child && WIFEXITED(status) && WEXITSTATUS(status) == expected;
}

int main() {
    if (!nxrt::mem::init()) return 1;
    nxrt::svc_init();
    const auto address = nxrt::mem::alloc_kernel(4096);
    if (!address) return 1;
    std::memcpy(reinterpret_cast<void*>(address), "guest message", 13);
    Ctx ctx{};
    ctx.x[0] = address;
    ctx.x[1] = 13;
    nxrt::svc_dispatch(&ctx, 0x27);
    if (ctx.x[0]) return 1;
    ctx.x[0] = 1;
    nxrt::svc_dispatch(&ctx, 0x27);
    if (ctx.x[0] != nxrt::kernel::kInvalidPointer) return 1;
    ctx = {};
    ctx.x[0] = 0x80000000;  // notification-only break returns
    nxrt::svc_dispatch(&ctx, 0x26);
    if (!nxrt::kernel::main_thread_adopt(64 * 1024)) return 1;
    static unsigned pumps = 0;
    nxrt::kernel::set_blocked_hook(nxrt::kernel::current_thread()->host_tid, [] { ++pumps; });
    auto sleep = [] {
        Ctx guest{};
        guest.x[0] = 30'000'000;
        nxrt::svc_dispatch(&guest, 0x0b);
    };
    std::thread worker(sleep);
    worker.join();
    if (pumps) return 1;
    sleep();
    nxrt::kernel::set_blocked_hook(0, nullptr);
    nxrt::kernel::main_thread_release();
    if (!pumps) return 1;
    return exits_with(0x07, 0) && exits_with(0x26, 2) && exits_with(0x28, 2) ? 0 : 1;
}
