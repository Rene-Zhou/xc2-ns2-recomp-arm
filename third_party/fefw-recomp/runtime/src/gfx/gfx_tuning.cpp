// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/gfx_tuning.h"
#include <atomic>

namespace nxrt::gfx {

namespace {
std::atomic<int> g_shader_backlog{0};
}
void set_shader_backlog(int pending) { g_shader_backlog.store(pending < 0 ? 0 : pending, std::memory_order_relaxed); }
int shader_backlog() { return g_shader_backlog.load(std::memory_order_relaxed); }

Tuning& tuning() {
    static Tuning t;
    return t;
}

}  // namespace nxrt::gfx
