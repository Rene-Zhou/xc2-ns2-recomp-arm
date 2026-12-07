// SPDX-License-Identifier: GPL-3.0-or-later
// The input source the hid service reads (include/nxrt/input_source.h), and the vibration sink the hid service forwards to.
#include <mutex>

#include "nxrt/input_source.h"
#include "services_internal.h"

namespace nxrt::hid {

namespace {
std::mutex g_mu;
std::shared_ptr<InputSource> g_src;
// The vibration sink and its user pointer. The sink is called with g_vib_mu held, so after set_vibration_sink() returns no call is in flight;
// a sink must not call set_vibration_sink() itself.
std::mutex g_vib_mu;
VibrationSink g_vib_fn = nullptr;
void* g_vib_user = nullptr;
}  // namespace

// Ryujinx Hid.cs UpdateStickButtons: a stick past half its range sets the direction bit (Dy > threshold is Up).
uint64_t stick_buttons(const StickValue& l, const StickValue& r) {
    constexpr int32_t kStickButtonThreshold = 32767 / 2;    // Ryujinx Hid.cs: short.MaxValue / 2
    uint64_t b = 0;
    if (l.x < -kStickButtonThreshold) b |= btn(kBtnStickLLeft);
    if (l.x > kStickButtonThreshold) b |= btn(kBtnStickLRight);
    if (l.y < -kStickButtonThreshold) b |= btn(kBtnStickLDown);
    if (l.y > kStickButtonThreshold) b |= btn(kBtnStickLUp);
    if (r.x < -kStickButtonThreshold) b |= btn(kBtnStickRLeft);
    if (r.x > kStickButtonThreshold) b |= btn(kBtnStickRRight);
    if (r.y < -kStickButtonThreshold) b |= btn(kBtnStickRDown);
    if (r.y > kStickButtonThreshold) b |= btn(kBtnStickRUp);
    return b;
}

void set_input_source(std::shared_ptr<InputSource> src) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_src = std::move(src);
}

std::shared_ptr<InputSource> input_source() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_src;
}

void set_vibration_sink(VibrationSink fn, void* user) {
    std::lock_guard<std::mutex> lk(g_vib_mu);
    g_vib_fn = fn;
    g_vib_user = user;
}

}  // namespace nxrt::hid

namespace nxrt::services {

// Called by the hid service after it has stored a vibration value for one handle. Does nothing when no sink is registered.
void vibration_dispatch(uint32_t npad_slot, int hand, const nxrt::hid::VibrationValue& v) {
    std::lock_guard<std::mutex> lk(nxrt::hid::g_vib_mu);
    if (nxrt::hid::g_vib_fn) nxrt::hid::g_vib_fn(npad_slot, hand, v, nxrt::hid::g_vib_user);
}

}  // namespace nxrt::services
