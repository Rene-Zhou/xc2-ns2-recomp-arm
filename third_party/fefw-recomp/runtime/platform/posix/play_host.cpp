// SPDX-License-Identifier: GPL-3.0-or-later
// Host services used by the settings page. The POSIX player has no Streamline,
// guest timestep hooks, or scripted Windows test runner.
#include "extras/framegen.h"
#include "extras/temporal.h"
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/host_device.h"
#include "nxrt/kernel.h"
#include "nxrt/timestep.h"
#include "nxrt/tt.h"
#include <SDL3/SDL.h>
#include <cstdlib>
#include <string_view>

namespace nxrt {
bool host_is_handheld() {
    static const bool handheld = [] {
        const char* deck = std::getenv("SteamDeck");
        return config_get_bool("host", "handheld", deck && std::string_view(deck) == "1");
    }();
    return handheld;
}
}

namespace nxrt::audio {
std::vector<OutputDevice> list_output_devices() {
    std::vector<OutputDevice> devices;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return devices;
    int count = 0;
    auto* ids = SDL_GetAudioPlaybackDevices(&count);
    for (int i = 0; i < count; ++i) {
        if (const char* name = SDL_GetAudioDeviceName(ids[i]))
            devices.push_back({{}, name, false});  // SDL selects by name
    }
    SDL_free(ids);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    return devices;
}
}

namespace nxrt::extras {
FramegenTelemetry framegen_telemetry() { return {}; }
bool temporal_dlss_started() { return false; }
bool temporal_dlss_available() { return false; }
std::string dlss_preset_current() { return "default"; }
void set_dlss_preset_live(const char*) {}
}

namespace nxrt::kernel {
// POSIX keeps the scheduling priority inherited from the launcher.
void sched_set_process_priority(bool) {}
}

namespace nxrt::timestep {
bool active() { return false; }
float current_dt() { return kGameStep; }
}

namespace nxrt::tt {
bool enabled() { return false; }
bool finished() { return false; }
void end_run(int code, const char*, const std::string&) { std::_Exit(code); }
void set_key_sink(KeySinkFn) {}
void set_mouse_sink(MouseSinkFn) {}
void set_screenshot_provider(ScreenshotFn, void*) {}
}
