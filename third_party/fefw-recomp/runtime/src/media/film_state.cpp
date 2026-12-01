// SPDX-License-Identifier: GPL-3.0-or-later
#include "film_state.h"
#include <atomic>
#include <mutex>

namespace nxrt::media {
namespace {
std::atomic<bool> active{false};

// The guest buffers the client has read a picture into. The movie library puts them into a texture with a GPU copy, not a CPU
// upload (no 4K texture is ever uploaded during a film), so the copy is where the frame either reaches the screen or does not.
struct FilmRange {
    uint64_t addr = 0;
    uint64_t size = 0;
};
std::mutex g_film_range_mu;
FilmRange g_film_ranges[16];
int g_film_range_n = 0;
}

void film_range_note(uint64_t addr, uint64_t size) {
    if (!addr || size < 4096) return;
    std::lock_guard<std::mutex> lk(g_film_range_mu);
    for (int i = 0; i < g_film_range_n; ++i)
        if (g_film_ranges[i].addr == addr) return;
    if (g_film_range_n < 16) g_film_ranges[g_film_range_n++] = FilmRange{addr, size};
}

bool media_film_range_hit(uint64_t addr, uint64_t size) {
    if (!addr || !size) return false;
    std::lock_guard<std::mutex> lk(g_film_range_mu);
    for (int i = 0; i < g_film_range_n; ++i) {
        const FilmRange& r = g_film_ranges[i];
        if (addr < r.addr + r.size && r.addr < addr + size) return true;
    }
    return false;
}

bool media_film_active() { return active.load(std::memory_order_relaxed); }
void set_film_active(bool value) { active.store(value, std::memory_order_relaxed); }
}
