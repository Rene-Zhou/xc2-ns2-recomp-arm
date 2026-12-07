// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/audio_sink.h"
#include <chrono>
#include <thread>
#include <vector>

int main() {
    using namespace nxrt::audio;
    install_device_sink();
    auto game = make_device_sink();
    auto movie = make_device_sink();
    if (!game->open(48000, 2) || !movie->open(48000, 6) || !game->has_device_clock()) return 1;
    constexpr uint32_t frames = 24000;
    std::vector<int16_t> pcm(frames * 6);
    const auto accepted = game->write(pcm.data(), frames);
    if (!accepted || accepted >= frames || !movie->write(pcm.data(), 256)) return 1;
    movie->close();
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (game->queued_frames() && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const auto stats = game->stats();
    if (game->queued_frames() || stats.frames_accepted != accepted ||
        stats.frames_dropped != frames - accepted || stats.frames_written != frames) return 1;
    game->close();
    return 0;
}
