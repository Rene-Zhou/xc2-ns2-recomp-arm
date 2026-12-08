// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "nxrt/diag.h"
#include "nxrt/ftrace.h"
#include "nxrt/gauge.h"
#include <mutex>

namespace nxrt {

inline void stop_posix_diagnostics() {
    // A guest process exit can race the window's quit request.
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    ft::stop();
    prof_sampler_stop();
    soak_stop();
    hitch_stop();
}

}  // namespace nxrt
