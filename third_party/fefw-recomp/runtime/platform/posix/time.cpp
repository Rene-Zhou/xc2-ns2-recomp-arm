// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/game.h"
#include "nxrt/kernel.h"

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
    if (ns > 0) std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
    else yield_host();
}

}  // namespace nxrt::kernel
