// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/log.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <mutex>

namespace nxrt::audio {
namespace {
SDL_AudioDeviceID playback_device() {
    const std::string name = config_get_str("audio", "device", "default");
    if (name.empty() || name == "default") return SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    int count = 0;
    auto* ids = SDL_GetAudioPlaybackDevices(&count);
    SDL_AudioDeviceID result = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    for (int i = 0; i < count; ++i) {
        const char* label = SDL_GetAudioDeviceName(ids[i]);
        if (label && name == label) { result = ids[i]; break; }
    }
    SDL_free(ids);
    if (result == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK)
        NXLOG_W("audio", "SDL output device '%s' unavailable, using default", name.c_str());
    return result;
}

class DeviceSink final : public AudioSink {
public:
    ~DeviceSink() override { close(); }
    const char* name() const override { return device_sink_name; }
    bool has_device_clock() const override { return true; }

    bool open(uint32_t rate, uint32_t channels) override {
        if (rate < 8000 || rate > 192000 || (channels != 2 && channels != 6)) return false;
        std::lock_guard guard(lock_);
        if (stream_ && stats_.sample_rate == rate && channels_ == channels) return true;
        if (!audio_init_) audio_init_ = SDL_InitSubSystem(SDL_INIT_AUDIO);
        if (!audio_init_) return false;
        SDL_AudioSpec spec{SDL_AUDIO_S16, static_cast<int>(channels), static_cast<int>(rate)};
        auto* next = SDL_OpenAudioDeviceStream(playback_device(), &spec, nullptr, nullptr);
        if (!next || !SDL_ResumeAudioStreamDevice(next)) {
            NXLOG_W("audio", "SDL playback failed: %s", SDL_GetError());
            if (next) SDL_DestroyAudioStream(next);
            return false;
        }
        if (stream_) SDL_DestroyAudioStream(stream_);
        stream_ = next;
        channels_ = channels;
        stats_.sample_rate = rate;
        playing_ = false;
        return true;
    }

    void close() override {
        std::lock_guard guard(lock_);
        if (stream_) SDL_DestroyAudioStream(stream_);
        stream_ = nullptr;
        if (audio_init_) SDL_QuitSubSystem(SDL_INIT_AUDIO);
        audio_init_ = false;
        playing_ = false;
    }

    uint32_t write(const int16_t* pcm, uint32_t frames) override {
        std::lock_guard guard(lock_);
        stats_.frames_written += frames;
        uint32_t accepted = 0;
        if (stream_ && pcm && frames) {
            const auto queued = depth();
            const auto limit = stats_.sample_rate / 4;  // Up to 250 ms, bounded if the device stops consuming.
            accepted = std::min(frames, limit - std::min(limit, queued));
            if (accepted) {
                SDL_SetAudioStreamGain(stream_, effective_volume());
                if (!SDL_PutAudioStreamData(stream_, pcm, static_cast<int>(accepted * channels_ * 2))) accepted = 0;
            }
            if (accepted) {
                playing_ = true;
                stats_.queued_peak_frames = std::max(stats_.queued_peak_frames, queued + accepted);
            }
        }
        stats_.frames_accepted += accepted;
        stats_.frames_dropped += frames - accepted;
        return accepted;
    }

    uint32_t queued_frames() override {
        std::lock_guard guard(lock_);
        return stream_ ? depth() : 0;
    }
    SinkStats stats() override {
        std::lock_guard guard(lock_);
        return stats_;
    }

private:
    uint32_t depth() {
        const int bytes = SDL_GetAudioStreamQueued(stream_);
        const auto frames = static_cast<uint32_t>(std::max(0, bytes)) / (2 * channels_);
        if (playing_) {
            if (!low_set_ || frames < stats_.queued_low_frames) stats_.queued_low_frames = frames;
            low_set_ = true;
            if (!frames) { ++stats_.underruns; playing_ = false; }
        }
        return frames;
    }

    std::mutex lock_;
    SDL_AudioStream* stream_ = nullptr;
    uint32_t channels_ = 0;
    bool audio_init_ = false, playing_ = false, low_set_ = false;
    SinkStats stats_{};
};
}

void install_device_sink() {
    set_device_sink_factory([]() -> std::shared_ptr<AudioSink> { return std::make_shared<DeviceSink>(); });
}
}
