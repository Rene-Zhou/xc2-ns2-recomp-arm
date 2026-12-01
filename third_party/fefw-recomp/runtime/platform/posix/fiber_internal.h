// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
struct Ctx;

namespace nxrt::posix {
Ctx* current_fiber_ctx();
void release_thread_fiber();
void exit_to_thread_root();
}
