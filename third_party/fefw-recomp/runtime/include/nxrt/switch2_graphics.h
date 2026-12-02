// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace nxrt {

using LayerLuminanceCallback = void (*)(bool extended, unsigned min_nits, unsigned max_nits);

// Install after registering the lifted modules and before running their constructors.
// A build without a renderer can still supply the logical Switch 2 display and its vsync event.
void install_switch2_sdk_hle();
void install_switch2_graphics_hle(LayerLuminanceCallback layer_luminance = nullptr);

}  // namespace nxrt
