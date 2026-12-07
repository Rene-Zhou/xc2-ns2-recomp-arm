// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include "nxrt/movie_vdec.h"

namespace nxrt::nvn::be {
// Players install the decoder's two presentation clocks before submitting guest work.
inline std::atomic<void (*)()> present_movie_tick{
#ifdef _WIN32
    media::movie_tick
#endif
};
inline std::atomic<void (*)(::Ctx*)> guest_movie_tick{
#ifdef _WIN32
    media::movie_tick_guest
#endif
};
}
