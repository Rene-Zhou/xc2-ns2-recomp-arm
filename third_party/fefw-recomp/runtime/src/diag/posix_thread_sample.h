// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "nxrt/diag.h"

namespace nxrt::detail {

struct ThreadSample {
    ThreadRecord rec;
    uint64_t registers[3]{};   // guest x29, lr and sp
    bool have_context = false;
};

std::vector<ThreadSample> thread_samples();

}  // namespace nxrt::detail
