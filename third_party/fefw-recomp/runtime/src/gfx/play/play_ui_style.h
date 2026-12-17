// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "imgui.h"
#include "imgui_internal.h"

namespace nxrt::play::sky {

constexpr ImU32 white = IM_COL32(250, 253, 255, 255);
constexpr ImU32 pale = IM_COL32(207, 226, 255, 255);
constexpr ImU32 ink = IM_COL32(27, 53, 117, 255);
constexpr ImU32 yellow = IM_COL32(255, 232, 162, 255);

struct Fonts {
    ImFont* normal = nullptr;
    ImFont* italic = nullptr;
    void load();
};

// Only external device names can contain characters absent from the menu subsets.
ImFont* device_font(ImFont* font, const char* value);

// All rectangles are in framebuffer pixels. Text fits inside its own column even for a device name
// supplied at runtime. The returned width lets the caller show the full value in the description.
float text(ImRect box, const char* label, float size, ImU32 color = white, float align = .5f, ImFont* font = nullptr);
void band(ImRect box, bool selected, bool hover = false);
void arrow(ImVec2 c, float size, bool right, ImU32 col);
void stops(ImVec2 center, float unit, int index, int count, bool selected);
void wedge(ImRect track, float value, bool selected);
void tab_icon(ImVec2 c, float size, int tab, ImU32 col);
void key(ImVec2 c, float size, const char* label, bool wide = false, bool inverted = false);
void restart(ImVec2 c, float size, ImU32 col);
void pad(ImRect box, const char* const* faces, int highlight);
void volume(ImRect box, double amount);
void globe(ImVec2 c, float size);
void exit_icon(ImVec2 c, float size);
void dpad(ImVec2 c, float size, bool horizontal);

}  // namespace nxrt::play::sky
