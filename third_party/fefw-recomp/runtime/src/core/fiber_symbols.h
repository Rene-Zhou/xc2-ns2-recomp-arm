// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace nxrt::fiber_symbols {
inline constexpr char initialize_fiber[] = "_ZN2nn2os15InitializeFiberEPNS0_9FiberTypeEPFS2_PvES3_S3_mi";
inline constexpr char finalize_fiber[] = "_ZN2nn2os13FinalizeFiberEPNS0_9FiberTypeE";
inline constexpr char switch_to_fiber[] = "_ZN2nn2os13SwitchToFiberEPNS0_9FiberTypeE";
inline constexpr char get_current_fiber[] = "_ZN2nn2os15GetCurrentFiberEv";
}
