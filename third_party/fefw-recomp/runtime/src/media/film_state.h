// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
namespace nxrt::media {
void film_range_note(uint64_t addr, uint64_t size);
bool media_film_range_hit(uint64_t addr, uint64_t size);
bool media_film_active();
void set_film_active(bool active);
}
