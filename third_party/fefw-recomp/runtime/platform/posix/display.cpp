// SPDX-License-Identifier: GPL-3.0-or-later
#include "extras/win_display.h"
#include <SDL3/SDL.h>
#include <cstdio>

namespace nxrt::extras {
bool query_display_hdr(void* native_window, DisplayHdrInfo* out) {
    if (!out) return false;
    *out = {};
    auto* window = static_cast<SDL_Window*>(native_window);
    const auto display = window ? SDL_GetDisplayForWindow(window) : SDL_GetPrimaryDisplay();
    const auto props = display ? SDL_GetDisplayProperties(display) : 0;
    if (!props) return false;
    out->valid = SDL_HasProperty(props, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN);
    out->hdr_enabled = SDL_GetBooleanProperty(props, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);
    if (const char* name = SDL_GetDisplayName(display)) std::snprintf(out->monitor, sizeof out->monitor, "%s", name);
    std::snprintf(out->how, sizeof out->how, "SDL display properties");
    return out->valid;
}
}
