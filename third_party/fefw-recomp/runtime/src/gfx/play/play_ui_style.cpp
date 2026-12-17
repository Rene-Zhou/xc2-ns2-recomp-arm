// SPDX-License-Identifier: GPL-3.0-or-later
#include "play_ui_style.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cfloat>

namespace nxrt::play::sky {
namespace {
#include "menu_fonts.inc"

template<size_t N>
ImFont* face(const unsigned char (&latin)[N]) {
    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = false;
    cfg.RasterizerMultiply = 1.08f;
    auto* atlas = ImGui::GetIO().Fonts;
    ImFont* font = atlas->AddFontFromMemoryTTF(const_cast<unsigned char*>(latin), N, 0, &cfg);
    cfg.MergeMode = true;
    cfg.RasterizerMultiply = 1.24f;
    atlas->AddFontFromMemoryTTF(const_cast<unsigned char*>(SkyMenuHan), sizeof SkyMenuHan, 0, &cfg);
    return font;
}

void diamond(ImVec2 p, float radius, ImU32 col) {
    ImGui::GetWindowDrawList()->AddQuadFilled({p.x, p.y - radius}, {p.x + radius, p.y},
                                             {p.x, p.y + radius}, {p.x - radius, p.y}, col);
}

void hex(ImRect box, float cut, ImU32 left, ImU32 right) {
    const auto a = box.Min, b = box.Max;
    const float y = box.GetCenter().y;
    ImVec2 v[] = {{a.x + cut, a.y}, {b.x - cut, a.y}, {b.x, y}, {b.x - cut, b.y}, {a.x + cut, b.y}, {a.x, y}};
    auto* dl = ImGui::GetWindowDrawList();
    const int start = dl->VtxBuffer.Size;
    dl->AddConvexPolyFilled(v, 6, left);
    if (right != left)
        ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, start, dl->VtxBuffer.Size, a, {b.x, a.y}, left, right);
}

}  // namespace

void Fonts::load() {
    if (normal) return;
    // The Vulkan backend supports adding fonts to a live 1.92 atlas. Leave the default face
    // (counter, keyboard, other overlays) in slot zero. Legacy headless hosts can lock the atlas.
    if (ImGui::GetIO().Fonts->Locked) normal = italic = ImGui::GetFont();
    else {
        normal = face(SkyMenu);
        italic = face(SkyMenuItalic);
    }
}

ImFont* device_font(ImFont* font, const char* value) {
    for (auto* p = value; *p;) {
        unsigned int cp;
        p += ImTextCharFromUtf8(&cp, p, nullptr);
        if (cp > 127 && !font->IsGlyphInFont(cp)) return ImGui::GetDefaultFont();
    }
    return font;
}

float text(ImRect box, const char* label, float size, ImU32 color, float align, ImFont* font) {
    if (!label || !*label || box.GetWidth() <= 0) return 0;
    if (!font) font = ImGui::GetFont();
    size = std::max(1.f, std::round(size));
    float width = font->CalcTextSizeA(size, FLT_MAX, 0, label).x;
    if (width > box.GetWidth()) {
        size = std::max(1.f, std::round(size * .83f));
        width = font->CalcTextSizeA(size, FLT_MAX, 0, label).x;
    }
    auto* dl = ImGui::GetWindowDrawList();
    const ImVec2 at(std::round(box.Min.x + std::max(0.f, box.GetWidth() - width) * align),
                    std::round(box.GetCenter().y - size * .5f));
    const ImVec4 clip(box.Min.x, box.Min.y, box.Max.x, box.Max.y);
    if (color != ink)
        dl->AddText(font, size, {at.x, at.y + std::max(1.f, std::round(size * .05f))},
                    IM_COL32(11, 29, 110, 132), label, nullptr, 0, &clip);
    dl->AddText(font, size, at, color, label, nullptr, 0, &clip);
    return width;
}

void band(ImRect box, bool selected, bool hover) {
    const float cut = std::min(box.GetHeight() * .35f, box.GetWidth() * .14f);
    hex(box, cut, selected ? white : IM_COL32(172, 203, 255, 183), selected ? white : IM_COL32(172, 203, 255, 183));
    box.Expand(-std::max(1.f, box.GetHeight() * (selected ? .029f : .013f)));
    if (selected) {
        hex(box, cut, IM_COL32(250, 254, 255, 255), IM_COL32(214, 234, 255, 255));
        const auto b = box.Max;
        const float x = b.x - cut * 1.6f;
        ImGui::GetWindowDrawList()->AddQuadFilled({x, box.Min.y}, {x + cut * .5f, box.Min.y},
            {x - cut, b.y}, {x - cut * 1.5f, b.y}, IM_COL32(255, 255, 255, 114));
    } else if (hover) {
        hex(box, cut, IM_COL32(80, 121, 221, 255), IM_COL32(69, 100, 202, 255));
    } else {
        hex(box, cut, IM_COL32(53, 79, 181, 255), IM_COL32(47, 68, 172, 255));
    }
}

void arrow(ImVec2 c, float size, bool right, ImU32 col) {
    const float dx = (right ? -1.f : 1.f) * size;
    ImVec2 v[] = {{c.x + .1f * dx, c.y - size * .36f}, {c.x - .26f * dx, c.y}, {c.x + .1f * dx, c.y + size * .36f}};
    ImGui::GetWindowDrawList()->AddPolyline(v, 3, col, std::max(1.3f, size * .11f));
    diamond({c.x + .15f * dx, c.y}, size * .16f, col);
}

void stops(ImVec2 c, float u, int index, int count, bool selected) {
    if (count < 2 || count > 16) return;
    for (int i = 0; i < count; ++i) {
        const ImVec2 p(c.x + (i - (count - 1) * .5f) * u * 10, c.y);
        const float r = u * (i == index ? 3.6f : 2.7f);
        diamond(p, r, selected ? IM_COL32(110, 139, 196, 255) : pale);
        diamond(p, std::max(r * .45f, r - u), i == index ? (selected ? IM_COL32(212, 48, 142, 255) : IM_COL32(255, 145, 211, 255))
                                                       : selected ? white : IM_COL32(54, 76, 173, 255));
    }
}

void wedge(ImRect track, float value, bool selected) {
    auto* dl = ImGui::GetWindowDrawList();
    const float l = track.Min.x, r = track.Max.x, y = track.GetCenter().y, h = track.GetHeight() * .5f;
    const float x = l + (r - l) * std::clamp(value, 0.f, 1.f);
    const ImVec2 a(l, y), b(r, y - h), c(r, y + h);
    dl->AddTriangleFilled(a, b, c, IM_COL32(178, 91, 192, 239));
    if (x > l) {
        const float dy = h * (x - l) / (r - l);
        dl->AddTriangleFilled(a, {x, y - dy}, {x, y + dy}, IM_COL32(250, 77, 172, 255));
    }
    const float stroke = std::max(1.f, h * .17f);
    dl->AddTriangle(a, b, c, selected ? IM_COL32(174, 56, 144, 230) : IM_COL32(255, 187, 251, 210), stroke);
    dl->AddLine(a, {r, y}, white, std::max(1.f, h * .22f));
    diamond({x, y}, h * 1.42f, selected ? IM_COL32(171, 61, 137, 255) : IM_COL32(255, 204, 239, 165));
    diamond({x, y}, h * 1.17f, white);
}

void tab_icon(ImVec2 c, float size, int tab, ImU32 col) {
    auto* dl = ImGui::GetWindowDrawList();
    const float u = size / 32, t = std::max(1.f, u * 2.1f);
    auto p = [&](float x, float y) { return ImVec2(c.x + (x - 16) * u, c.y + (y - 16) * u); };
    if (tab == 0) {
        dl->AddRect(p(3, 6), p(29, 23), col, 0, t);
        dl->AddLine(p(16, 23), p(16, 27), col, t);
        dl->AddLine(p(9, 27), p(23, 27), col, t);
    } else if (tab == 1) {
        dl->AddCircleFilled(p(6, 7), 3 * u, col);
        dl->AddTriangleFilled(p(1, 26), p(11, 10), p(21, 26), col);
        dl->AddTriangleFilled(p(12, 26), p(22, 8), p(32, 26), col);
        dl->AddTriangleFilled(p(19, 17), p(22, 12), p(25, 17), IM_COL32(69, 93, 193, 255));
    } else if (tab == 2) {
        dl->AddRectFilled(p(2, 11), p(10, 21), col);
        dl->AddQuadFilled(p(7, 11), p(15, 5), p(15, 27), p(7, 21), col);
        for (float r : {8.f, 14.f}) {
            dl->PathArcTo(p(15, 16), r * u, -.82f, .82f);
            dl->PathStroke(col, t);
        }
    } else if (tab == 3) {
        dl->PathLineTo(p(7, 8));
        dl->PathLineTo(p(25, 8));
        dl->PathBezierCubicCurveTo(p(31, 10), p(33, 32), p(25, 24));
        dl->PathLineTo(p(20, 20)); dl->PathLineTo(p(12, 20)); dl->PathLineTo(p(7, 24));
        dl->PathBezierCubicCurveTo(p(-1, 32), p(1, 10), p(7, 8));
        dl->PathStroke(col, t, ImDrawFlags_Closed);
        dl->AddLine(p(6, 14), p(12, 14), col, t);
        dl->AddLine(p(9, 11), p(9, 17), col, t);
        dl->AddCircleFilled(p(21, 15), 1.7f * u, col); dl->AddCircleFilled(p(25, 12), 1.7f * u, col);
    } else {
        for (int i = 0; i < 3; ++i) {
            const float y = 7.f + 9 * i, x = i == 1 ? 21.f : 10.f;
            dl->AddLine(p(3, y), p(x - 3, y), col, t);
            dl->AddCircle(p(x, y), 3 * u, col, 0, t);
            dl->AddLine(p(x + 3, y), p(29, y), col, t);
        }
    }
}

void key(ImVec2 c, float size, const char* label, bool wide, bool inverted) {
    const float w = wide ? size * 1.53f : size;
    ImRect box(c.x - w / 2, c.y - size / 2, c.x + w / 2, c.y + size / 2);
    ImGui::GetWindowDrawList()->AddRectFilled(box.Min, box.Max, inverted ? ink : white, size * (wide ? .25f : .5f));
    text(box, label, size * .69f, inverted ? white : ink);
}

void restart(ImVec2 c, float size, ImU32 col) {
    auto* dl = ImGui::GetWindowDrawList();
    dl->PathArcTo(c, .38f * size, -2.4f, 2.9f);
    dl->PathStroke(col, std::max(1.f, .1f * size));
    dl->AddTriangleFilled({c.x - size * .46f, c.y - size * .49f}, {c.x, c.y - size * .09f},
                          {c.x - size * .46f, c.y - size * .09f}, col);
}

void globe(ImVec2 c, float size) {
    auto* dl = ImGui::GetWindowDrawList();
    const float r = size * .44f, t = std::max(1.f, size * .066f);
    dl->AddCircle(c, r, pale, 0, t);
    dl->AddEllipse(c, {r * .45f, r}, pale, 0, 0, t);
    dl->AddLine({c.x - r, c.y}, {c.x + r, c.y}, pale, t);
}

void exit_icon(ImVec2 c, float size) {
    auto* dl = ImGui::GetWindowDrawList();
    const float r = size * .4f, t = std::max(1.f, size * .083f);
    const ImVec2 door[] = {{c.x, c.y - r}, {c.x - r, c.y - r}, {c.x - r, c.y + r}, {c.x, c.y + r}};
    const ImVec2 tip[] = {{c.x + .45f*r, c.y - .5f*r}, {c.x + r, c.y}, {c.x + .45f*r, c.y + .5f*r}};
    dl->AddPolyline(door, 4, pale, t);
    dl->AddLine({c.x - .4f*r, c.y}, tip[1], pale, t);
    dl->AddPolyline(tip, 3, pale, t);
}

void dpad(ImVec2 c, float size, bool horizontal) {
    auto* dl = ImGui::GetWindowDrawList();
    for (float sign : {-1.f, 1.f}) {
        dl->AddCircleFilled({c.x + sign * size * .31f, c.y}, size * .155f, horizontal ? white : 0x88ffffff);
        dl->AddCircleFilled({c.x, c.y + sign * size * .31f}, size * .155f, horizontal ? 0x88ffffff : white);
    }
}

void pad(ImRect box, const char* const* faces, int highlight) {
    auto* dl = ImGui::GetWindowDrawList();
    const float u = std::min(box.GetWidth() / 400, box.GetHeight() / 218);
    const auto c = box.GetCenter();
    auto p = [&](float x, float y) { return ImVec2(c.x + x * u, c.y + y * u); };
    const ImU32 shell = IM_COL32(36, 67, 148, 255);
    for (float side : {-1.f, 1.f}) {
        dl->AddLine(p(side * 94, -42), p(side * 125, 68), pale, 52 * u);
        dl->AddCircleFilled(p(125 * side, 68), 26 * u, pale);
    }
    dl->AddRectFilled(p(-135, -80), p(135, 44), shell, 51 * u);
    dl->AddRect(p(-135, -80), p(135, 44), pale, 51 * u, 2 * u);
    for (auto center : {p(-88, -34), p(44, 10)}) {
        dl->AddCircleFilled(center, 27 * u, ink);
        dl->AddCircle(center, 24 * u, pale, 0, 2 * u);
        dl->AddCircle(center, 18 * u, IM_COL32(91, 140, 218, 255), 0, 4 * u);
    }
    dl->AddLine(p(-67, 11), p(-29, 11), pale, 13 * u);
    dl->AddLine(p(-48, -8), p(-48, 30), pale, 13 * u);
    dl->AddLine(p(-36, -48), p(-20, -48), pale, 3 * u);
    dl->AddLine(p(20, -48), p(36, -48), pale, 3 * u);
    dl->AddLine(p(28, -56), p(28, -40), pale, 3 * u);
    const ImVec2 positions[] = {p(115, -34), p(86, -5), p(86, -63), p(57, -34)};
    for (int i = 0; i < 4; ++i) {
        key(positions[i], u * 27, faces[i], false, highlight >= 0 && highlight != i / 2);
    }
}

void volume(ImRect box, double amount) {
    auto* dl = ImGui::GetWindowDrawList();
    const float u = std::min(box.GetWidth() / 400, box.GetHeight() / 218);
    const auto c = box.GetCenter();
    const ImVec2 center(c.x, c.y + 12 * u);
    for (int i = 0; i < 2; ++i) {
        const float share = i ? std::clamp(float(amount), 0.f, 1.f) : 1.f;
        if (share <= 0) continue;
        dl->PathArcTo(center, 104 * u, 2.65f, 2.65f + share * 4.125f);
        dl->PathStroke(i ? white : 0x55ffffff, 6 * u);
    }
    dl->PathArcTo(c, 48 * u, IM_PI, 2 * IM_PI);
    dl->PathStroke(white, 6 * u);
    for (float s : {-1.f, 1.f})
        dl->AddLine({c.x + 49 * u * s, c.y - 3 * u}, {c.x + 43 * u * s, c.y + 30 * u}, white, 21 * u);
    char buf[20];
    std::snprintf(buf, sizeof buf, "%.0f%%", amount * 100);
    text({box.Min.x, c.y + 39 * u, box.Max.x, c.y + 83 * u}, buf, u * 31);
}

}  // namespace nxrt::play::sky
