// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/controller.h"
#include "nxrt/input.h"
#include "nxrt/input_source.h"
#include "nxrt/platform.h"
#include "play/pad_map.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>

namespace nxrt::controller {
namespace {
using Clock = std::chrono::steady_clock;
thread_local bool owner = false;
std::shared_ptr<hid::ManualInputSource> source;
std::array<uint32_t, hid::kNpadPlayers> slots{};
Clock::time_point next_sample;
}

bool Session::open() {
    if (active_) return true;
    const bool already_initialised = platform::initialised();
    if (source || !platform::init({.gamepads = true, .video = false})) return false;
    owns_platform_ = !already_initialised;
    active_ = owner = true;
    source = std::make_shared<hid::ManualInputSource>();
    hid::set_input_source(source);
    next_sample = Clock::time_point::min();
    pump();
    return true;
}

Session::~Session() {
    if (!active_) return;
    owner = false;
    hid::set_input_source(nullptr);
    source.reset();
    slots.fill(0);
    if (owns_platform_) platform::shutdown();
}

void pump() {
    if (!owner) return;
    const auto now = Clock::now();
    if (now < next_sample) return;
    next_sample = now + std::chrono::milliseconds(5);
    platform::pump_events(false);
    input::Event events[32];
    while (input::queue_drain(events, 32)) {}
    input::GamepadInfo pads[hid::kNpadPlayers];
    const size_t count = input::gamepad_list(pads, hid::kNpadPlayers);
    for (auto& id : slots) {
        if (std::none_of(pads, pads + count, [id](const auto& pad) { return pad.id == id; })) id = 0;
    }
    hid::InputSnapshot snap{};
    play::PadSettings settings;
    for (size_t i = 0; i < count; ++i) {
        auto slot = std::find(slots.begin(), slots.end(), pads[i].id);
        if (slot == slots.end()) slot = std::find(slots.begin(), slots.end(), 0u);
        platform::GamepadRaw raw{};
        if (slot == slots.end() || !platform::gamepad_poll(pads[i].id, &raw)) continue;
        *slot = pads[i].id;
        auto& pad = snap.npad[slot - slots.begin()];
        pad.connected = true;
        play::map_pad(raw, settings, &pad);
        float accel[3], gyro[3];
        if (platform::gamepad_sensors(*slot, accel, gyro))
            play::map_sensors(accel, gyro, settings, &pad.six_axis);
    }
    source->set(snap);
}
}
