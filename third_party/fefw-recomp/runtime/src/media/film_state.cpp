// SPDX-License-Identifier: GPL-3.0-or-later
#include "film_state.h"
#include <atomic>

namespace nxrt::media {
namespace {
std::atomic<bool> active{false};
}

bool media_film_active() { return active.load(std::memory_order_relaxed); }
void set_film_active(bool value) { active.store(value, std::memory_order_relaxed); }
}
