// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <functional>

namespace nxrt::play {
struct Settings;

// For a game that supplies its own HID source. Called on the SDL window
// thread after events reach the bindings, including during guest kernel waits.
void set_external_input_update(std::function<void(const Settings&)> update);
// Service the same throttled event pump from the owner's host loop.
void pump_external_input();
}
