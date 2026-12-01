// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/game.h"
#include "nxrt/kernel.h"
#include "../../src/kernel/kernel_internal.h"

#include <chrono>
#include <thread>

namespace nxrt::kernel {

uint64_t tick_hz() {
    return game::info().platform == game::Platform::Switch2 ? kTickHzSwitch2 : kTickHzSwitch1;
}

uint64_t system_tick() {
    using namespace std::chrono;
    const uint64_t ns = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
    constexpr uint64_t second = 1000000000;
    const uint64_t hz = tick_hz();
    return ns / second * hz + (ns % second) * hz / second;
}

void yield_host() { std::this_thread::yield(); }

void sleep_ns(int64_t ns) {
    if (ns <= 0) return yield_host();
    using namespace std::chrono;
    const auto duration = nanoseconds(ns);
    constexpr auto slice = milliseconds(10);
    auto pump = duration > slice ? detail::blocked_hook_here() : nullptr;
    if (!pump) return std::this_thread::sleep_for(duration);
    const auto start = steady_clock::now();
    auto remaining = duration;
    while (remaining > slice) {
        std::this_thread::sleep_for(slice);
        pump();
        remaining = duration - duration_cast<nanoseconds>(steady_clock::now() - start);
    }
    if (remaining > nanoseconds::zero()) std::this_thread::sleep_for(remaining);
}

}  // namespace nxrt::kernel
