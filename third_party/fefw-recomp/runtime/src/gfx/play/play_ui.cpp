// SPDX-License-Identifier: GPL-3.0-or-later
// F1 settings. The menu owns its draft, navigation state and font handles for one overlay session.
//
// Two-pane card-row interaction & layout adapted from totk-pc-recomp (runtime/ui/option_rows.cpp & menu.cpp,
// MIT License, https://github.com/valentderah/totk-pc-recomp) and SavageWindRecomp (MIT License).
#include "play_ui.h"
#include "play_ui_style.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"
#include "nxrt/audio_sink.h"
#include "nxrt/extras.h"
#include "extras/hdr_pattern.h"
#include "extras/temporal.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/input_source.h"
#include "nxrt/lowlat.h"
#include "nxrt/nvn_backend.h"
#include "nvn/nvn_mirror_cap.h"
#include "nxrt/overlay.h"
#include "nxrt/play.h"
#include "nxrt/platform.h"
#include "pad_map.h"
#include "play_game.h"
#include "play_hints.h"
#include "play_language.h"

namespace nxrt::play {

namespace {

namespace hid = nxrt::hid;
const ImVec4 kGold(1.f, .91f, .66f, 1.f);
const ImVec4 kDimText(.84f, .91f, 1.f, 1.f);
const ImVec4 kPressed(.32f, .63f, .93f, 1.f);
const ImVec4 kReleased(.16f, .26f, .64f, 1.f);

// ---- Static option tables -----------------------------------------------------------------------------------------------------------
constexpr int kWindowModeCount = 3;
constexpr const char* kWindowModeKeys[kWindowModeCount] = {"windowed", "borderless", "exclusive"};
constexpr const char* kWindowModeZh[kWindowModeCount] = {"窗口模式", "无边框全屏", "独占全屏"};
constexpr const char* kWindowModeEn[kWindowModeCount] = {"Windowed", "Borderless", "Exclusive"};

constexpr int kSizePresets[][2] = {
    {0, 0},       {1280, 720},  {1600, 900},  {1920, 1080}, {2560, 1440}, {3840, 2160},
    {1920, 1200}, {2560, 1600}, {2560, 1080}, {3440, 1440}, {3840, 1600},
};
constexpr const char* kSizeLabelsZh[] = {
    "自动 (显示器 / 上限 1440p)", "1280 x 720 (16:9)",  "1600 x 900 (16:9)",  "1920 x 1080 (16:9)",
    "2560 x 1440 (16:9)",         "3840 x 2160 (16:9)",  "1920 x 1200 (16:10)", "2560 x 1600 (16:10)",
    "2560 x 1080 (21:9)",         "3440 x 1440 (21:9)",  "3840 x 1600 (24:10)",
};
constexpr const char* kSizeLabelsEn[] = {
    "Auto (Display / max 1440p)", "1280 x 720 (16:9)",  "1600 x 900 (16:9)",  "1920 x 1080 (16:9)",
    "2560 x 1440 (16:9)",         "3840 x 2160 (16:9)",  "1920 x 1200 (16:10)", "2560 x 1600 (16:10)",
    "2560 x 1080 (21:9)",         "3440 x 1440 (21:9)",  "3840 x 1600 (24:10)",
};
constexpr int kSizePresetCount = static_cast<int>(sizeof kSizePresets / sizeof kSizePresets[0]);

constexpr int kFpsChoices[] = {-1, 0, 30, 60, 72, 90, 120, 144, 165, 240, 360};
constexpr int kFpsChoiceCount = static_cast<int>(sizeof kFpsChoices / sizeof kFpsChoices[0]);

constexpr const char* kAnisoZh[] = {"游戏默认", "2x", "4x", "8x", "16x"};
constexpr const char* kAnisoEn[] = {"Game default", "2x", "4x", "8x", "16x"};
constexpr int kAnisoValues[] = {0, 2, 4, 8, 16};
constexpr int kAnisoCount = static_cast<int>(sizeof kAnisoValues / sizeof kAnisoValues[0]);

constexpr const char* kAstcValues[] = {"fast", "high", "uncompressed"};
constexpr const char* kAstcZh[] = {"快速 (BC7)", "高质量 (后台重编码)", "无压缩 (RGBA8)"};
constexpr const char* kAstcEn[] = {"Fast (BC7)", "High (background)", "Uncompressed (RGBA8)"};
constexpr int kAstcCount = static_cast<int>(sizeof kAstcValues / sizeof kAstcValues[0]);

constexpr const char* kCornerZh[] = {"左上角", "右上角", "左下角", "右下角"};
constexpr const char* kCornerEn[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
constexpr int kCornerCount = 4;

constexpr const char* kFpsDetailZh[] = {
    "仅显示帧率",
    "帧率 + 帧时间",
    "简洁统计 (含 1% Low / 最慢帧)",
    "详细性能监控面板 (全参数 + 曲线图)",
};
constexpr const char* kFpsDetailEn[] = {
    "FPS only",
    "FPS & frame time",
    "Compact (1% low & worst)",
    "Detailed Performance HUD (+ Graph)",
};
constexpr int kFpsDetailCount = 4;

constexpr const char* kHdrModeZh[] = {"关闭 (SDR)", "自动", "强制开启", "Switch 2 原生 HDR"};
constexpr const char* kHdrModeEn[] = {"Off (SDR)", "Auto", "On", "Native HDR"};

constexpr const char* kHdrPatternZh[] = {"关闭", "峰值亮度", "亮度阶梯", "黑位"};
constexpr const char* kHdrPatternEn[] = {"Off", "Peak brightness", "Brightness staircase", "Black level"};
constexpr extras::HdrPattern kHdrPatternKinds[] = {extras::HdrPattern::None, extras::HdrPattern::Peak, extras::HdrPattern::Staircase,
                                                   extras::HdrPattern::Black};

constexpr const char* kHdrFmtZh[] = {"自动", "HDR10", "scRGB"};
constexpr const char* kHdrStyleZh[] = {"准确", "鲜艳"};
constexpr const char* kHdrStyleEn[] = {"Accurate", "Vivid"};
constexpr const char* kHdrFmtEn[] = {"Auto", "HDR10", "scRGB"};

constexpr const char* kLatencyZh[] = {"关闭", "自动", "开启", "增强 (Boost)"};
constexpr const char* kLatencyEn[] = {"Off", "Auto", "On", "Boost"};

// The upscaler's mode (kRenderQuality in play_types.h, same order): the share of the output the 3D scene renders at, named the way the
// chosen upscaler names it - DLSS's top step is DLAA, FSR's and TAAU's is native AA, and without an upscaler the steps are plain shares.
constexpr const char* kModeDlssZh[] = {"DLAA (100%)", "质量 (67%)", "平衡 (58%)", "性能 (50%)", "超级性能 (33%)", "主机原版 (动态 720p)"};
constexpr const char* kModeDlssEn[] = {"DLAA (100%)", "Quality (67%)", "Balanced (58%)", "Performance (50%)", "Ultra Performance (33%)",
                                       "Console (dynamic 720p)"};
constexpr const char* kModeTemporalZh[] = {"原生 100%", "质量 (67%)", "平衡 (58%)", "性能 (50%)", "超级性能 (33%)", "主机原版 (动态 720p)"};
constexpr const char* kModeTemporalEn[] = {"Native AA 100%", "Quality (67%)", "Balanced (58%)", "Performance (50%)", "Ultra Performance (33%)",
                                           "Console (dynamic 720p)"};
constexpr const char* kModeOffZh[] = {"原生 (100%)", "67%", "58%", "50%", "33%", "主机原版 (动态 720p)"};
constexpr const char* kModeOffEn[] = {"Native (100%)", "67%", "58%", "50%", "33%", "Console (dynamic 720p)"};
constexpr int kGameResCount = static_cast<int>(sizeof kModeDlssZh / sizeof kModeDlssZh[0]);
static_assert(kGameResCount == kRenderQualityCount, "one label per render quality");

constexpr const char* kGame3dUpZh[] = {
    "DLSS (NVIDIA)",
    "FSR 3.1.6",
    "FSR 4.1.2 (ML 高画质)",
    "FSR 2.3.4 (经典版)",
    "TAAU (内置时序)",
    "关闭 (不使用 DLSS / FSR)",
};
constexpr const char* kGame3dUpEn[] = {
    "DLSS (NVIDIA)",
    "FSR 3.1.6",
    "FSR 4.1.2 (ML High)",
    "FSR 2.3.4 (Classic)",
    "TAAU (Built-in)",
    "Off (no DLSS / FSR)",
};
constexpr int kGame3dUpCount = static_cast<int>(sizeof kGame3dUpZh / sizeof kGame3dUpZh[0]);

// DLSS models offered in F1. L / M stay ini-only (Default picks them where they apply; on DLAA they drew black lines).
constexpr const char* kDlssPresetKeys[] = {"default", "K", "J"};
constexpr const char* kDlssPresetZh[] = {"默认 (由驱动按模式选择)", "模型 K (Transformer，推荐)", "模型 J (Transformer，拖影更少)"};
constexpr const char* kDlssPresetEn[] = {"Default (driver picks per mode)", "Model K (transformer, recommended)", "Model J (transformer, less ghosting)"};
constexpr int kDlssPresetCount = static_cast<int>(sizeof kDlssPresetKeys / sizeof kDlssPresetKeys[0]);

int dlss_preset_index(const std::string& k) {
    for (int i = 0; i < kDlssPresetCount; ++i)
        if (k == kDlssPresetKeys[i]) return i;
    return 0;
}

constexpr const char* kSpatialUpZh[] = {"关闭", "FSR 1 (空间锐化)", "NIS (空间锐化)"};
constexpr const char* kSpatialUpEn[] = {"Off", "FSR 1 (spatial)", "NIS (spatial)"};
constexpr extras::UpscaleMode kSpatialUpModes[] = {
    extras::UpscaleMode::Off,
    extras::UpscaleMode::Fsr1,
    extras::UpscaleMode::Nis,
};
constexpr int kSpatialUpCount = static_cast<int>(sizeof kSpatialUpModes / sizeof kSpatialUpModes[0]);

int game3d_up_index(const Game3dSettings& g) {
    if (g.upscaler == "dlss") return 0;
    if (g.upscaler == "taau") return 4;
    if (g.upscaler == "bilinear") return 5;
    if (!g.fsr_version.empty() && g.fsr_version[0] == '4') return 2;
    if (!g.fsr_version.empty() && g.fsr_version[0] == '2') return 3;
    return 1;
}

void set_game3d_up_index(Game3dSettings& g, int idx) {
    switch (idx) {
        case 0: g.upscaler = "dlss"; break;
        case 1: g.upscaler = "fsr3"; g.fsr_version = "3.1"; break;
        case 2: g.upscaler = "fsr3"; g.fsr_version = "4.1"; break;
        case 3: g.upscaler = "fsr3"; g.fsr_version = "2.3"; break;
        case 4: g.upscaler = "taau"; break;
        default: g.upscaler = "bilinear"; break;
    }
}

struct SwitchButton {
    const char* name;
    hid::NpadButtonBit bit;
};
constexpr SwitchButton kSwitchButtons[] = {
    {"A", hid::kBtnA},         {"B", hid::kBtnB},         {"X", hid::kBtnX},         {"Y", hid::kBtnY},
    {"L", hid::kBtnL},         {"R", hid::kBtnR},         {"ZL", hid::kBtnZL},       {"ZR", hid::kBtnZR},
    {"PLUS", hid::kBtnPlus},   {"MINUS", hid::kBtnMinus}, {"UP", hid::kBtnUp},       {"DOWN", hid::kBtnDown},
    {"LEFT", hid::kBtnLeft},   {"RIGHT", hid::kBtnRight}, {"LSTICK", hid::kBtnStickL}, {"RSTICK", hid::kBtnStickR},
};
constexpr int kSwitchButtonCount = static_cast<int>(sizeof kSwitchButtons / sizeof kSwitchButtons[0]);

// ---- Working state ------------------------------------------------------------------------------------------------------------------
struct Page {
    bool loaded = false;
    bool dirty = false;
    Settings edit;
    Ctx ctx = Ctx::Play;
    int rebind = -1;
    bool link_pitch = true;
    bool out_tab_open = false;
    char out_text[kActCount][128] = {};
    std::string out_err[kActCount];
    bool fps_capture = false;
    std::string notice;
    bool notice_warn = false;
    std::vector<std::string> monitors;
    double monitors_at = -1e9;
    std::vector<std::string> audio_devices;
    bool audio_loaded = false;
    double notice_until = 0;
    int active_tab = 1;   // Display, Graphics, Audio, Controls, System
};

enum class Kind { Choice, Slider, Toggle, Button, ReadOnly };

struct Description {
    ImGuiID id = 0;
    std::string title, body, value;
    bool restart = false;
    int face_pair = -1;
};

struct Menu {
    Page page;
    bool chinese = true;
    sky::Fonts fonts;
    ImVec2 origin;
    float u = 1; // 1000 units span the 16:9 safe area
    float height = 0;
    int last_frame = -2;
    int pattern_index = 0;
    bool focus_first = true, focus_last = false, focus_actions = false;
    bool held = false, preview = false, comparing = false, request_preview = false;
    ImGuiID restore_focus = 0;
    int picture_row = 0;
    ImGuiID rows_owner = 0, first_id = 0, last_id = 0, previous_last = 0, drag_id = 0;
    Description shown;
    enum class Dialog { None, Quit, Defaults, Leave };
    Dialog dialog = Dialog::None;
    const char* tr(const char* zh, const char* en) const { return chinese ? zh : en; }
    const char* act_label(Act a);
    const char* hint_tag(const SliderHint& h) const { return tr(h.tag_zh, h.tag_en); }
    extras::HdrPattern chosen_pattern() const { return kHdrPatternKinds[std::clamp(pattern_index, 0, 3)]; }
    std::string pretty_input(const InputId& id);
    void apply_now(UiHost& host, Page& p);
    void revert_to_saved(UiHost& host, Page& p);
    void load_factory(UiHost& host, Page& p);
    void poll_capture(UiHost& host, Page& p);
    void fps_label_text(int fps, char* buf, std::size_t n);
    void pane_begin(const char* id);
    void pane_end();
    void card_group(const char* zh, const char* en);
    int row(const char* id, const char* label, const char* value, const char* body, Kind kind,
            bool restart = false, int index = 0, int count = 0, float* progress = nullptr, const char* hint = nullptr);
    bool card_toggle(const char*, const char*, const char*, const char*, const char*, bool*, bool = false);
    bool card_choice(const char*, const char*, const char*, const char*, const char*, int*, const char* const*,
                     const char* const*, int, bool = false);
    bool card_choice_vec(const char*, const char*, const char*, const char*, const char*, int*, const std::vector<std::string>&, bool = false);
    bool card_slider_f(const char*, const char*, const char*, const char*, const char*, double*, double, double,
                       double, const char*, bool = false, const char* = nullptr);
    bool card_slider_i(const char*, const char*, const char*, const char*, const char*, int*, int, int, int, const char*,
                       bool = false, const char* = nullptr, int = 0, const char* = nullptr);
    bool card_button(const char*, const char*, const char*, const char*, const char*, const char* = "", bool = false);
    void tab_display(const LiveStatus& live, Page& p);
    void tab_graphics(Page& p);
    void tab_audio(Page& p);
    void tab_controls(UiHost& host, const LiveStatus& live, Page& p);
    void tab_overlay(UiHost& host, const LiveStatus& live, Page& p);
    void tabs(bool inputs);
    void side(UiHost& host, gfx::Overlay* ov, const LiveStatus& live, bool inputs);
    void footer(UiHost& host, gfx::Overlay* ov);
    void confirm(UiHost& host, gfx::Overlay* ov, bool back);
    void preview_picture(UiHost& host, bool compare);
    void draw(UiHost& host, gfx::Overlay* ov);
    void content(UiHost& host, gfx::Overlay* ov, bool opened);
};

void mark(Page& p) { p.dirty = true; }
const char* cstr(const char* s) { return s ? s : ""; }
const char* Menu::act_label(Act a) {
    if (a == Act::None) return tr("无 (禁用)", "none");
    // The game may give a readable name for a slot; act_info(a).name is the settings-file key ("btn_a") and stays that way.
    if (const GameVocabulary* v = game_vocabulary()) {
        for (unsigned i = 0; i < v->label_count; ++i)
            if (v->labels[i].act == a && v->labels[i].label)
                return !chinese && v->labels[i].english ? v->labels[i].english : v->labels[i].label;
    }
    return act_info(a).name;
}

// "Mouse3" and "WheelUp" read badly next to key names in the generated reference card.
std::string Menu::pretty_input(const InputId& id) {
    if (id.kind == InKind::Mouse) {
        switch (id.code) {
            case 1: return tr("鼠标左键", "Mouse left");
            case 2: return tr("鼠标中键", "Mouse middle");
            case 3: return tr("鼠标右键", "Mouse right");
            default: return tr("鼠标侧键", "Mouse side");
        }
    }
    if (id.kind == InKind::Wheel) return id.code > 0 ? tr("滚轮上", "Wheel up") : tr("滚轮下", "Wheel down");
    return input_name(id);
}

void stop_rebind(UiHost& host, Page& p) {
    if (p.rebind >= 0 && host.capturing()) host.cancel_capture();
    p.rebind = -1;
}

std::vector<int> conflicts_of(const Page& p, int row) {
    std::vector<int> out;
    const Binding& a = p.edit.bindings[static_cast<std::size_t>(row)];
    if (a.in.kind == InKind::None) return out;
    for (std::size_t i = 0; i < p.edit.bindings.size(); ++i) {
        const Binding& b = p.edit.bindings[i];
        if (static_cast<int>(i) != row && b.ctx == a.ctx && b.in == a.in && b.trig == a.trig) out.push_back(static_cast<int>(i));
    }
    return out;
}

void set_notice(Page& p, const std::string& text, bool warn) {
    p.notice = text;
    p.notice_until = ImGui::GetTime() + (warn ? 6.0 : 2.5);
    p.notice_warn = warn;
}

void refresh_out_text(Page& p) {
    for (int a = 1; a < kActCount; ++a) {
        const std::string text = output_text(p.edit.out[a]);
        std::snprintf(p.out_text[a], sizeof p.out_text[a], "%s", text.c_str());
        p.out_err[a].clear();
    }
}

void sanitize(Settings& s) {
    std::vector<Binding>& v = s.bindings;
    v.erase(std::remove_if(v.begin(), v.end(), [](const Binding& b) { return b.in.kind == InKind::None; }), v.end());
    for (Binding& b : v) b.ms = std::clamp(b.ms, 0, 5000);
    s.display.width = s.display.width <= 0 ? 0 : std::clamp(s.display.width, 320, 16384);
    s.display.height = s.display.height <= 0 ? 0 : std::clamp(s.display.height, 320, 16384);
    s.display.render_width = s.display.render_width <= 0 ? 0 : std::clamp(s.display.render_width, 320, 16384);
    s.display.render_height = s.display.render_height <= 0 ? 0 : std::clamp(s.display.render_height, 320, 16384);
    extras::HdrSettings& h = s.extras.hdr;
    h.peak_nits = h.peak_nits <= 0 ? 0 : std::clamp(h.peak_nits, 200.0, 10000.0);
    h.paper_white_nits = h.paper_white_nits <= 0 ? 0 : std::clamp(h.paper_white_nits, 80.0, 500.0);
    h.highlight_boost = std::clamp(h.highlight_boost, 0.0, 2.0);
    h.ui_white_nits = h.ui_white_nits <= 0 ? 0 : std::clamp(h.ui_white_nits, 80.0, 500.0);
    s.extras.upscale.sharpness = std::clamp(s.extras.upscale.sharpness, 0.0, 1.0);
    s.extras.picture = extras::picture_clamped(s.extras.picture);
    s.audio.volume = std::clamp(s.audio.volume, 0.0, 1.0);
    s.display.monitor = std::clamp(s.display.monitor, 0, 32);
    s.game3d.res_preset = std::clamp(s.game3d.res_preset, 0, kGameResCount - 1);
    s.game3d.sharpness = std::clamp(s.game3d.sharpness, 0.0, 1.0);
    if (s.audio.device.empty()) s.audio.device = "default";
}

void Menu::apply_now(UiHost& host, Page& p) {
    stop_rebind(host, p);
    p.edit.fps = host.settings().fps;
    sanitize(p.edit);
    host.apply(p.edit);
    p.dirty = false;
    set_notice(p, tr("设置已应用并保存", "Settings applied and saved"), false);
}

void Menu::revert_to_saved(UiHost& host, Page& p) {
    stop_rebind(host, p);
    p.edit = host.settings();
    extras::set_picture_live(p.edit.extras.picture);
    nvn::set_dlss_live(nullptr, nullptr, static_cast<float>(p.edit.game3d.sharpness));
    refresh_out_text(p);
    p.dirty = false;
    set_notice(p, tr("已放弃未保存的修改", "Changes discarded"), false);
}

void Menu::load_factory(UiHost& host, Page& p) {
    stop_rebind(host, p);
    p.edit = host.factory();
    p.edit.fps = host.settings().fps;
    extras::set_picture_live(p.edit.extras.picture);
    nvn::set_dlss_live(nullptr, nullptr, static_cast<float>(p.edit.game3d.sharpness));
    refresh_out_text(p);
    mark(p);
    set_notice(p, tr("已载入默认配置，点击「应用并保存」生效", "Factory defaults loaded; click Apply & Save"), false);
}

void set_fps_live(UiHost& host, const FpsSettings& f) {
    Settings cur = host.settings();
    cur.fps = f;
    host.apply(cur);
}

void Menu::poll_capture(UiHost& host, Page& p) {
    InputId id;
    if (host.capture_result(&id)) {
        const std::string name = input_name(id);
        const bool reserved = host.reserved_key(id);
        if (p.fps_capture) {
            if (reserved) {
                set_notice(p, name + tr(" 是菜单快捷键，无法绑定为帧率键（按 Esc 取消）", " opens the menu; press another key or Esc"), true);
                host.begin_capture();
                return;
            }
            p.fps_capture = false;
            if (id.kind == InKind::Key) {
                Settings cur = host.settings();
                cur.fps.key = id;
                host.apply(cur);
                set_notice(p, std::string(tr("帧率快捷键已改为 ", "FPS hotkey set to ")) + name, false);
            }
        } else if (p.rebind >= 0 && p.rebind < static_cast<int>(p.edit.bindings.size())) {
            const Settings cur = host.settings();
            if (reserved || (id.kind == InKind::Key && id == cur.fps.key)) {
                set_notice(p, name + tr(" 为系统保留键，请按其他键（Esc 取消）", " is reserved; press another key or Esc"), true);
                host.begin_capture();
                return;
            }
            const std::size_t row = static_cast<std::size_t>(p.rebind);
            const Ctx ctx = p.edit.bindings[row].ctx;
            p.edit.bindings[row].in = id;
            mark(p);
            // One input drives one action: whatever else was on this input is unbound rather than left to fight it.
            std::string unbound;
            for (int i = static_cast<int>(p.edit.bindings.size()) - 1; i >= 0; --i) {
                if (i == p.rebind) continue;
                const Binding& o = p.edit.bindings[static_cast<std::size_t>(i)];
                if (!(o.in == id) || o.ctx != ctx) continue;
                if (!unbound.empty()) unbound += " / ";
                unbound += act_label(o.act);
                p.edit.bindings.erase(p.edit.bindings.begin() + i);
            }
            if (unbound.empty()) {
                set_notice(p, std::string(tr("已绑定 ", "Bound ")) + name, false);
            } else {
                set_notice(p, std::string(tr("已绑定 ", "Bound ")) + name + tr("，并解绑了 ", "; unbound ") + unbound, false);
            }
        }
        p.rebind = -1;
    } else if ((p.rebind >= 0 || p.fps_capture) && !host.capturing()) {
        // A row added for "bind another key" carries no input yet: drop it when the capture is cancelled.
        if (p.rebind >= 0) {
            p.edit.bindings.erase(std::remove_if(p.edit.bindings.begin(), p.edit.bindings.end(),
                                                 [](const Binding& b) { return b.in.kind == InKind::None; }),
                                  p.edit.bindings.end());
        }
        p.rebind = -1;
        p.fps_capture = false;
        set_notice(p, tr("已取消按键捕获", "Capture cancelled"), false);
    }
}

void refresh_monitors(Page& p) {
    const double now = ImGui::GetTime();
    if (p.monitors_at >= 0.0 && now - p.monitors_at < 2.0) return;
    p.monitors_at = now;
    p.monitors.clear();
    const int n = platform::display_count();
    for (int i = 1; i <= n; ++i) {
        char buf[192];
        if (platform::display_name(i, buf, sizeof buf)) p.monitors.emplace_back(buf);
    }
}

void load_audio_devices(Page& p) {
    p.audio_devices.clear();
    for (const audio::OutputDevice& d : audio::list_output_devices())
        if (!d.name.empty()) p.audio_devices.push_back(d.name);
    p.audio_loaded = true;
}

int window_mode_index(const std::string& mode) {
    for (int i = 0; i < kWindowModeCount; ++i)
        if (mode == kWindowModeKeys[i]) return i;
    return 0;
}

void Menu::fps_label_text(int fps, char* buf, std::size_t n) {
    if (fps < 0) std::snprintf(buf, n, "%s", tr("跟随显示器刷新率", "Refresh rate"));
    else if (fps == 0) std::snprintf(buf, n, "%s", tr("无限制", "Unlimited"));
    else std::snprintf(buf, n, "%d fps", fps);
}

constexpr ImGuiKey kCardStepKeys[] = {
    ImGuiKey_LeftArrow, ImGuiKey_RightArrow,
    ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight,
    ImGuiKey_GamepadLStickLeft, ImGuiKey_GamepadLStickRight,
};

bool any_dir_pressed(bool up) {
    return up ? (ImGui::IsKeyPressed(ImGuiKey_UpArrow, false) ||
                 ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp, false) ||
                 ImGui::IsKeyPressed(ImGuiKey_GamepadLStickUp, false))
              : (ImGui::IsKeyPressed(ImGuiKey_DownArrow, false) ||
                 ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, false) ||
                 ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown, false));
}

void focus_widget(ImGuiID id, ImGuiWindow* win) {
    if (!id || !win) return;
    ImGui::FocusWindow(win);
    ImGui::SetFocusID(id, win);
    if (ImGuiContext* ctx = ImGui::GetCurrentContext()) {
        ctx->NavCursorVisible = true;
        ctx->NavInitRequest = false;
        ctx->NavInitResult.ID = 0;
    }
}

void lock_rows_step_keys(ImGuiID owner_id) {
    if (owner_id == 0) return;
    for (ImGuiKey k : kCardStepKeys) {
        ImGui::SetKeyOwner(k, owner_id, ImGuiInputFlags_LockThisFrame);
    }
}


void Menu::pane_begin(const char* id) {
    previous_last = last_id;
    first_id = last_id = 0;
    ImGui::PushID(id);
    rows_owner = ImGui::GetID("##rows_step_owner");
    // Keeping the scrollbar gutter fixed avoids a horizontal nav move when it first appears.
    ImGui::SetCursorScreenPos({origin.x + u * 26, origin.y + u * 89});
    // Return to the top when changing tabs, not when leaving picture comparison.
    if (focus_first) ImGui::SetNextWindowScroll({0, 0});
    ImGui::BeginChild("##rows_pane", {611 * u, height - u * 158}, 0, ImGuiWindowFlags_AlwaysVerticalScrollbar);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(5 * u, std::round(3.6f * u)));
    if (shown.id && ImGui::GetCurrentContext()->NavId == shown.id && ImGui::IsWindowFocused() &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) {
        lock_rows_step_keys(rows_owner);
        const auto dir = ImGui::GetCurrentContext()->NavMoveDir;
        if (dir == ImGuiDir_Left || dir == ImGuiDir_Right) ImGui::NavMoveRequestCancel();
    }
}

void Menu::pane_end() {
    ImGui::PopStyleVar();
    ImGui::EndChild();
    ImGui::PopID();
    focus_last = false;
}

void Menu::card_group(const char* zh, const char* en) {
    if (!first_id) return;
    const auto at = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    ImGui::Dummy({w, 31 * u});
    const auto clip = ImGui::GetCurrentWindow()->ClipRect;
    if (at.y >= clip.Min.y && at.y + 27*u <= clip.Max.y)
        sky::text({at, {at.x + w, at.y + u * 31}}, tr(zh, en), u * 16.5f, sky::pale, 0);
}

// One nav item per row. Mouse hit testing uses the same geometry as the artwork.
// Return -1/+1 to step, 2 to activate or 3 to seek to the slider position.
int Menu::row(const char* id, const char* label, const char* value, const char* body, Kind kind,
              bool restart, int index, int count, float* progress, const char* hint) {
    const bool slider = kind == Kind::Slider;
    const bool toggle = kind == Kind::Toggle;
    const auto at = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x, h = std::floor(54.5f * u);
    const ImRect box(at.x, at.y, at.x + width, at.y + h);
    ImGui::PushID(id);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(0,0,0,0));
    const bool clicked = ImGui::InvisibleButton("##card", box.GetSize(), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    const auto item = ImGui::GetItemID();
    const auto& io = ImGui::GetIO();
    const bool hover = ImGui::IsItemHovered(ImGuiHoveredFlags_NoNavOverride);
    const bool mouse = ImGui::IsItemClicked() || (hover && (io.MouseDelta.x || io.MouseDelta.y) && !ImGui::IsMouseDown(0));
    if (!first_id) first_id = item;
    last_id = item;
    if (restore_focus == item) {
        focus_widget(item, ImGui::GetCurrentWindow());
        restore_focus = 0;
        focus_first = false;
    } else if (focus_first || (focus_last && previous_last == item)) {
        ImGui::SetScrollHereY(focus_first ? 0.f : 1.f);
        focus_widget(item, ImGui::GetCurrentWindow());
        focus_first = focus_last = false;
    } else if (mouse && !preview) {
        focus_widget(item, ImGui::GetCurrentWindow());
    }
    ImGui::PopID();
    const bool focused = ImGui::IsItemFocused();
    const bool selected = focused || preview;
    if (selected && !preview) {
        shown = {item, label, body, "", restart};
        if (hint && *hint) shown.value = hint;
        if (!std::strcmp(id, "swap_ab")) shown.face_pair = 0;
        if (!std::strcmp(id, "swap_xy")) shown.face_pair = 1;
        if (!std::strcmp(id, "dlss_sharp")) picture_row = 0;
        if (!std::strcmp(id, "pic_con")) picture_row = 1;
        if (!std::strcmp(id, "pic_sat")) picture_row = 2;
        if (!std::strcmp(id, "pic_blk")) picture_row = 3;
        if (!std::strcmp(id, "pic_gam")) picture_row = 4;
    }

    int step = 0;
    held = false;
    if (selected && dialog == Dialog::None) {
        const auto owner = preview ? item : rows_owner;
        lock_rows_step_keys(owner);
        for (auto key : kCardStepKeys) {
            if (ImGui::IsKeyPressed(key, ImGuiInputFlags_Repeat, owner)) {
                step = key == ImGuiKey_LeftArrow || key == ImGuiKey_GamepadDpadLeft || key == ImGuiKey_GamepadLStickLeft ? -1 : 1;
                held = ImGui::GetKeyData(key)->DownDuration > .7f;
                ImGui::NavMoveRequestCancel();
            }
        }
        if (!preview && item == first_id && any_dir_pressed(true)) ImGui::NavMoveRequestCancel();
        if (!preview && item == previous_last && any_dir_pressed(false)) {
            focus_actions = true;
            ImGui::NavMoveRequestCancel();
        }
    }

    const float cy = box.GetCenter().y;
    const float right = box.Max.x - 29 * u, left = right - 229 * u;
    const float mx = io.MousePos.x;
    const ImRect track(left + 24 * u, cy - 6.6f * u, right - 24 * u, cy + 6.6f * u);
    if (slider && ImGui::IsItemClicked() && mx >= track.Min.x - 6*u && mx <= track.Max.x + 6*u) drag_id = item;
    if (drag_id == item && slider) {
        if (ImGui::IsItemActive() || ImGui::IsMouseReleased(0)) {
            *progress = std::clamp((mx - track.Min.x) / track.GetWidth(), 0.f, 1.f);
            step = 3;
        }
        if (!ImGui::IsMouseDown(0)) drag_id = 0;
    } else if (clicked) {
        const bool pointer = ImGui::IsMouseHoveringRect(box.Min, box.Max) && ImGui::IsMouseReleased(0);
        if (!pointer || kind == Kind::Button) step = 2;
        else if (toggle && mx >= left && mx <= right) step = mx < (left + right) * .5f ? -1 : 1;
        else if (std::fabs(mx - left) <= 19 * u) step = -1;
        else if (std::fabs(mx - right) <= 19 * u || (kind == Kind::Choice && mx > left && mx < right)) step = 1;
    }
    if (step == 2 && slider && page.active_tab == 1 && !preview &&
        (!std::strcmp(id, "dlss_sharp") || !std::strncmp(id, "pic_", 4))) {
        request_preview = true;
        step = 0;
    }
    if (kind == Kind::ReadOnly) step = 0;
    const auto clip = ImGui::GetCurrentWindow()->ClipRect;
    if (!ImGui::IsItemVisible() || cy < clip.Min.y || cy > clip.Max.y) return step;

    sky::band(box, selected, hover);
    const ImU32 fg = selected ? sky::ink : sky::white;
    const float label_begin = at.x + 26*u;
    const float label_end = left - (slider ? 93.f : 22.f) * u;
    const float label_max = label_end - (restart ? 23*u : 0.f);
    const float tw = sky::text({label_begin, at.y, label_max, box.Max.y}, label, 20.4f*u, fg, 0, chinese ? fonts.normal : fonts.italic);
    if (restart) sky::restart({std::min(label_max, label_begin + tw) + 14*u, cy}, u*16, selected ? sky::ink : sky::pale);

    if (slider || (kind == Kind::Choice && count > 1)) {
        sky::arrow({left, cy}, u*20, false, fg);
        sky::arrow({right, cy}, u*20, true, fg);
    }
    if (slider) {
        sky::text({label_end, at.y, left - 21*u, box.Max.y}, value, u*18.5f, fg, 1, fonts.italic);
        sky::wedge(track, *progress, selected);
    } else if (toggle) {
        const float mid = (left + right) * .5f;
        for (int i = 0; i < 2; ++i) {
            const float x = mid + (i ? 42 : -42)*u;
            const ImRect part(x - 41*u, cy - 16*u, x + 41*u, cy + 16*u);
            if (i == index) sky::band(part, false, !selected || hover);
            sky::text(part, i ? tr("开启", "On") : tr("关闭", "Off"), u*17.8f, i == index ? sky::white : selected ? sky::ink : sky::pale);
        }
    } else {
        const bool dots = count > 1 && count <= 16;
        const float pad = count > 1 ? 16 * u : 0;
        ImRect val_box(left + pad, at.y, right - pad, box.Max.y - (dots ? 9 * u : 0));
        const bool device = !std::strcmp(id, "mon") || !std::strcmp(id, "adev") || !std::strcmp(id, "pad");
        const auto f = device ? sky::device_font(fonts.italic, value) : fonts.italic;
        const float used = sky::text(val_box, value, u * 18.6f, fg, .5f, f);
        if (dots) sky::stops({(left + right) * .5f, cy + u*14}, u, index, count, selected);
        if (used > val_box.GetWidth() && selected) shown.value = value;
    }
    return step;
}

bool Menu::card_toggle(const char* id, const char* lzh, const char* len, const char* dzh, const char* den,
                       bool* val, bool restart) {
    const int s = row(id, tr(lzh, len), "", tr(dzh, den), Kind::Toggle, restart, *val);
    const bool next = s == 2 ? !*val : s > 0;
    if (!s || next == *val) return false;
    *val = next;
    return true;
}

bool Menu::card_choice(const char* id, const char* lzh, const char* len, const char* dzh, const char* den,
                       int* idx, const char* const* zh_names, const char* const* en_names, int count, bool restart) {
    if (count <= 0) return false;
    *idx = std::clamp(*idx, 0, count - 1);
    const int s = row(id, tr(lzh, len), (chinese ? zh_names : en_names)[*idx], tr(dzh, den), Kind::Choice, restart, *idx, count);
    if (!s || count < 2) return false;
    *idx = (*idx + count + (s < 0 ? -1 : 1)) % count;
    return true;
}

bool Menu::card_choice_vec(const char* id, const char* lzh, const char* len, const char* dzh, const char* den,
                           int* idx, const std::vector<std::string>& items, bool restart) {
    const int count = static_cast<int>(items.size());
    if (!count) return false;
    *idx = std::clamp(*idx, 0, count - 1);
    const int s = row(id, tr(lzh, len), items[*idx].c_str(), tr(dzh, den), Kind::Choice, restart, *idx, count);
    if (!s || count < 2) return false;
    *idx = (*idx + count + (s < 0 ? -1 : 1)) % count;
    return true;
}

bool Menu::card_slider_f(const char* id, const char* lzh, const char* len, const char* dzh, const char* den,
                         double* val, double lo, double hi, double step, const char* fmt, bool restart, const char* tag) {
    char buf[96];
    std::snprintf(buf, sizeof buf, fmt, *val);
    float prog = float((*val - lo) / (hi - lo));
    const int s = row(id, tr(lzh, len), buf, tr(dzh, den), Kind::Slider, restart, 0, 0, &prog, tag);
    if (!s) return false;
    double nv = s == 3 ? lo + std::round(prog * (hi - lo) / step) * step
                       : *val + (s < 0 ? -1 : 1) * step * (held ? 5 : 1);
    if (s == 2 && nv > hi + 1e-6) nv = lo;
    nv = std::clamp(nv, lo, hi);
    if (std::fabs(nv - *val) < 1e-7) return false;
    *val = nv;
    return true;
}

bool Menu::card_slider_i(const char* id, const char* lzh, const char* len, const char* dzh, const char* den,
                         int* val, int lo, int hi, int step, const char* fmt, bool restart,
                         const char* special_zero, int min_nonzero, const char* tag) {
    char buf[96];
    if (special_zero && *val == lo) std::snprintf(buf, sizeof buf, "%s", special_zero);
    else std::snprintf(buf, sizeof buf, fmt, *val);
    float prog = float(*val - lo) / (hi - lo);
    const int s = row(id, tr(lzh, len), buf, tr(dzh, den), Kind::Slider, restart, 0, 0, &prog, tag);
    if (!s) return false;
    int nv = s == 3 ? lo + int(std::lround(prog * (hi - lo) / step)) * step
                    : *val + (s < 0 ? -1 : 1) * step * (held ? 5 : 1);
    if (special_zero && min_nonzero > 0) {
        if (s == 3 && nv > 0) nv = std::max(nv, min_nonzero);
        else if (*val <= 0 && (s == 1 || s == 2)) nv = min_nonzero;
        else if (nv < min_nonzero) nv = 0;
    }
    if (s == 2 && nv > hi) nv = lo;
    nv = std::clamp(nv, lo, hi);
    if (nv == *val) return false;
    *val = nv;
    return true;
}

bool Menu::card_button(const char* id, const char* lzh, const char* len, const char* dzh, const char* den,
                       const char* right_text, bool disabled) {
    return row(id, tr(lzh, len), right_text, tr(dzh, den), disabled ? Kind::ReadOnly : Kind::Button) == 2;
}

// ---- Tab 0: Display -----------------------------------------------------------------------------------------------------------------
void Menu::tab_display(const LiveStatus& live, Page& p) {
    DisplaySettings& d = p.edit.display;
    extras::LatencySettings& l = p.edit.extras.latency;

    pane_begin("tab_display");

    card_group("窗口与输出", "Window & Output");
    {   // the output resolution: what the game renders its final picture at (and initial window size); the upscaler
        // modes on the Graphics page are shares of it. Not the window when smaller: a 4K output in a smaller window scales down.
        static constexpr const char* kOutKeys[] = {
            "", "1920x1080", "2560x1440", "3840x2160",
            "1920x1200", "2560x1600",
            "2560x1080", "3440x1440", "3840x1600", "5120x1440",
        };
        static constexpr const char* kOutZh[] = {
            "自动", "1920x1080 (16:9)", "2560x1440 (16:9)", "3840x2160 (4K 16:9)",
            "1920x1200 (16:10)",          "2560x1600 (16:10)",
            "2560x1080 (21:9)",           "3440x1440 (21:9)",  "3840x1600 (24:10)", "5120x1440 (32:9)",
        };
        static constexpr const char* kOutEn[] = {
            "Auto", "1920x1080 (16:9)", "2560x1440 (16:9)", "3840x2160 (4K 16:9)",
            "1920x1200 (16:10)",       "2560x1600 (16:10)",
            "2560x1080 (21:9)",        "3440x1440 (21:9)",  "3840x1600 (24:10)", "5120x1440 (32:9)",
        };
        std::vector<std::string> keys(kOutKeys, kOutKeys + (sizeof kOutKeys / sizeof kOutKeys[0]));
        std::vector<std::string> labels;
        labels.reserve(keys.size() + 1);
        for (size_t i = 0; i < keys.size(); ++i) labels.emplace_back(chinese ? kOutZh[i] : kOutEn[i]);
        int oi = -1;
        for (size_t i = 0; i < keys.size(); ++i) {
            if (p.edit.game3d.out_res == keys[i]) { oi = static_cast<int>(i); break; }
        }
        if (oi < 0) {
            oi = static_cast<int>(keys.size());
            keys.push_back(p.edit.game3d.out_res);
            labels.push_back(p.edit.game3d.out_res);
        }
        if (card_choice_vec("out_res", "输出分辨率", "Output resolution",
                            "选择最终输出的分辨率。自动模式跟随窗口或显示器。",
                            "Choose the output resolution. Auto follows the window or display.",
                            &oi, labels, true)) {
            p.edit.game3d.out_res = keys[static_cast<size_t>(oi)];
            mark(p);
        }
    }

    {
        static constexpr const char* kUwZh[] = {"自动", "关闭 (锁定 16:9)"};
        static constexpr const char* kUwEn[] = {"Auto", "Off (Lock 16:9)"};
        int uwi = (p.edit.game3d.ultrawide == "off") ? 1 : 0;
        if (card_choice("uw_mode", "宽屏适配", "Widescreen",
                        "当屏幕或窗口宽于/窄于 16:9（如 21:9、32:9 或 16:10）时，3D 场景按实际视野比例铺满，2D 界面、HUD、菜单与 CG 影片保持居中 16:9 并在两侧或上下留黑边。关闭则始终按 16:9 渲染。重启后生效。",
                        "When the display or window is wider or taller than 16:9 (e.g. 21:9, 32:9 or 16:10), 3D scenes fill the active aspect ratio while 2D UI, HUD, menus and CG movies stay centered at 16:9 with black bars. Off forces 16:9. Takes effect after a restart.",
                        &uwi, kUwZh, kUwEn, 2, true)) {
            p.edit.game3d.ultrawide = (uwi == 1) ? "off" : "auto";
            mark(p);
        }
    }

    int wmode = window_mode_index(d.window_mode);
    if (card_choice("wmode", "显示模式", "Window mode",
                    "无边框全屏可瞬间切换且支持 F11 / Alt+Enter 快捷切换；独占全屏会直接接管显示器。",
                    "Borderless fullscreen switches instantly (F11 / Alt+Enter). Exclusive takes over the display.",
                    &wmode, kWindowModeZh, kWindowModeEn, kWindowModeCount)) {
        d.window_mode = kWindowModeKeys[wmode];
        mark(p);
    }

    refresh_monitors(p);
    {
        std::vector<std::string> mons;
        mons.emplace_back(tr("自动 (当前窗口所在显示器)", "Auto (current display)"));
        for (const std::string& m : p.monitors) mons.push_back(m);
        int mon = std::clamp(d.monitor, 0, static_cast<int>(mons.size()) - 1);
        if (card_choice_vec("mon", "目标显示器", "Monitor",
                            "选择窗口和全屏模式显示的物理显示器。",
                            "Choose which physical monitor to display the game on.",
                            &mon, mons)) {
            d.monitor = mon;
            mark(p);
        }
    }

    int preset = 0;   // default: Auto (Display / max 1440p)
    for (int i = 0; i < kSizePresetCount; ++i)
        if (kSizePresets[i][0] == d.width && kSizePresets[i][1] == d.height) preset = i;
    if (card_choice("wsize", "窗口大小", "Window size",
                    "窗口模式下窗口在桌面上的大小（重启后会记住）；自动模式跟随显示器分辨率（上限 1440p）。全屏时不起作用；不改变游戏的输出分辨率，只改变画面显示的大小。",
                    "How large the window is on the desktop in windowed mode (remembered on restart); Auto follows display (capped at 1440p). No effect in fullscreen; it does not change the game's output resolution, only how large the picture is shown.",
                    &preset, kSizeLabelsZh, kSizeLabelsEn, kSizePresetCount)) {
        d.width = kSizePresets[preset][0];
        d.height = kSizePresets[preset][1];
        mark(p);
    }

    if (live.width > 0 && (live.width != d.width || live.height != d.height)) {
        char cur_sz[48];
        std::snprintf(cur_sz, sizeof cur_sz, "%d x %d", live.width, live.height);
        if (card_button("use_cur_sz", "使用当前窗口尺寸", "Use current window size",
                        "把当前实际窗口宽高直接填入上面的窗口尺寸设置。",
                        "Copy the current window dimensions into the setting above.", cur_sz)) {
            d.width = live.width;
            d.height = live.height;
            mark(p);
        }
    }

    if (card_toggle("keep_ar", "保持画面比例", "Keep aspect ratio",
                    "按当前输出比例居中显示（超宽屏或 16:10 下保持实际画面比例，16:9 模式下保留黑边），避免窗口缩放导致拉伸变形。点击应用后实时生效。",
                    "Letterbox / pillarbox to preserve the active output aspect ratio instead of stretching. Applies live.", &d.keep_aspect)) {
        mark(p);
    }


    if (card_toggle("vsync", "垂直同步 (VSync)", "VSync",
                    "开启（推荐）：使用 FIFO 呈现模式，消除画面撕裂并防止 AMD 显卡交换链竞态。关闭：使用 Immediate 模式以获得最低延迟。",
                    "On (recommended on AMD): FIFO presentation prevents tearing and swapchain races. Off: lowest latency.",
                    &d.vsync)) {
        mark(p);
    }

    {
        int fidx = 0;
        for (int i = 0; i < kFpsChoiceCount; ++i)
            if (kFpsChoices[i] == d.fps_cap) fidx = i;
        std::vector<std::string> flabels;
        flabels.reserve(kFpsChoiceCount);
        for (int i = 0; i < kFpsChoiceCount; ++i) {
            char b[48];
            fps_label_text(kFpsChoices[i], b, sizeof b);
            flabels.emplace_back(b);
        }
        if (card_choice_vec("fps_cap", "帧率上限", "Frame limit",
                            "可实时降低帧率上限。用 xc2-play --fps 30 以原生 30 帧启动，--fps 60 恢复默认值。",
                            "Lower caps apply live. Launch with xc2-play --fps 30 for the original 30 Hz step or --fps 60 for the default.",
                            &fidx, flabels)) {
            d.fps_cap = kFpsChoices[fidx];
            mark(p);
        }
    }

    if (live.refresh_hz > 0.0f) {
        char vrr[48];
        const int cap = static_cast<int>(std::floor(nxrt::suggest_vrr_cap(live.refresh_hz)));
        std::snprintf(vrr, sizeof vrr, "%d fps", cap);
        if (card_button("vrr_cap", "一键设为 VRR 最佳上限", "Set VRR-friendly cap",
                        "根据当前显示器刷新率自动设为略低于刷新率的帧数上限，配合 FreeSync / G-Sync 减少输入延迟。",
                        "Automatically sets the cap slightly below display refresh rate for FreeSync / G-Sync.", vrr)) {
            d.fps_cap = cap;
            mark(p);
        }
    }

    card_group("低延迟", "Low Latency");
    int lmode = static_cast<int>(l.mode);
    if (card_choice("lat_mode", "低延迟模式", "Low latency mode",
                    "启用 AMD Anti-Lag 2 或 NVIDIA Reflex 降低从手柄/键鼠输入到屏幕显示的延迟。",
                    "Reduces input-to-display latency via AMD Anti-Lag 2 or NVIDIA Reflex.",
                    &lmode, kLatencyZh, kLatencyEn, 4, true)) {
        l.mode = static_cast<extras::LatencyMode>(lmode);
        mark(p);
    }
    if (card_slider_i("lat_ahead", "预渲染帧数上限", "Frames ahead",
                      "低延迟开启时允许提前排队的帧数。-1 为不限制，1 兼顾流畅与延迟，0 延迟最低但可能略降帧率。",
                      "Maximum frames queued ahead when low latency is active (-1 = unlimited).",
                      &l.frames_ahead, -1, 3, 1, "%d", true, tr("不限制", "No limit"))) {
        mark(p);
    }

    pane_end();
}

// ---- Tab 1: Graphics ----------------------------------------------------------------------------------------------------------------
void Menu::tab_graphics(Page& p) {
    DisplaySettings& d = p.edit.display;
    Game3dSettings& g3d = p.edit.game3d;
    extras::PictureSettings& pic = p.edit.extras.picture;
    extras::HdrSettings& hdr = p.edit.extras.hdr;
    extras::UpscaleSettings& up = p.edit.extras.upscale;

    pane_begin("tab_graphics");

    card_group("超分与抗锯齿", "Upscaling & Anti-Aliasing");
    {
        int gidx = game3d_up_index(g3d);
        if (card_choice("dlss_up", "超分辨率", "Upscaling",
                        "选择放大 3D 画面时使用的算法。应用后切换。选择关闭可停用超分辨率。",
                        "The upscaling / anti-aliasing the 3D picture uses. Switches live when applied and is saved to nxrt.ini. Off uses "
                        "neither DLSS nor FSR.",
                        &gidx, kGame3dUpZh, kGame3dUpEn, kGame3dUpCount)) {
            set_game3d_up_index(g3d, gidx);
            mark(p);
        }
        // The mode: the share of the output the 3D scene renders at, named after the upscaler (DLSS / FSR modes, plain shares when off)
        const bool is_dlss = g3d.upscaler == "dlss", is_off = g3d.upscaler == "bilinear";
        const char* const* mzh = is_dlss ? kModeDlssZh : is_off ? kModeOffZh : kModeTemporalZh;
        const char* const* men = is_dlss ? kModeDlssEn : is_off ? kModeOffEn : kModeTemporalEn;
        if (card_choice("game_res", is_dlss ? "DLSS 模式" : is_off ? "渲染分辨率" : "渲染质量",
                        is_dlss ? "DLSS mode" : is_off ? "Render resolution" : "Render quality",
                        "3D 场景按输出分辨率的百分比渲染，再放大到输出；百分比越低越快、越模糊。分辨率固定，不会动态下降。「主机原版」= 游戏自己的动态 720p。重启后生效。",
                        "The 3D scene renders at this share of the output and is brought up to it: lower is faster and softer. The resolution "
                        "stays fixed (no dynamic drops). Console = the game's own dynamic 720p. Takes effect after a restart.",
                        &g3d.res_preset, mzh, men, kGameResCount, true)) {
            mark(p);
        }
        if (ImGui::IsItemFocused()) {   // Annotate the chosen render scale in the description.
            const auto viewport = nvn::game_viewport_info();
            int out_w = 0, out_h = 0;
            if (std::sscanf(g3d.out_res.c_str(), "%dx%d", &out_w, &out_h) != 2 || out_w <= 0 || out_h <= 0) {
                out_w = viewport.base_w ? static_cast<int>(viewport.base_w) : 1920;
                out_h = viewport.base_h ? static_cast<int>(viewport.base_h) : 1080;
            }
            const double share = kRenderQuality[std::clamp(g3d.res_preset, 0, kRenderQualityCount - 1)].share;
            char line[160];
            if (share > 0.0) {
                const int in_h = static_cast<int>(std::lround(out_h * share)), in_w = static_cast<int>(std::lround(out_w * share));
                std::snprintf(line, sizeof line, tr("渲染 %dx%d -> 输出 %dx%d（输出分辨率见「显示」页）", "Renders %dx%d -> output %dx%d (output resolution: Display page)"), in_w, in_h, out_w, out_h);
            } else {
                std::snprintf(line, sizeof line, "%s", tr("渲染 最高 1280x720（游戏动态分辨率）-> 1920x1080 -> 窗口",
                                                         "Renders up to 1280x720 (the game's dynamic resolution) -> 1920x1080 -> the window"));
            }
            shown.value = line;
        }
        // A hint, not a gate: native 4K plus the capture's copies is what runs out of video memory first on small cards.
        if (g3d.res_preset == 0 && render_output_height() >= 2160 && nvn::mirror_device_vram() < (10ull << 30)) {
            ImGui::PushStyleColor(ImGuiCol_Text, kGold);
            ImGui::TextWrapped("%s", tr("注意：这台显卡的显存不到 10 GB，4K 会与 mirror capture 的拷贝（约 2–3.5 GiB）叠加，"
                                        "附加内容场景最容易撑不住；较低的档位更稳。",
                                        "This card has under 10 GB of video memory: a 4K scene stacks with the mirror capture's copies "
                                        "(~2-3.5 GiB), and the add-on scenes are where it runs out first; a lower step is safer."));
            ImGui::PopStyleColor();
        }
        if (g3d.upscaler == "dlss") {
            // DLSS runs through Streamline, which has to be loaded before the Vulkan device: switching to it live works only when the
            // game started with it (or with auto and the DLLs there); otherwise the choice is saved and applies at the next start.
            if (!extras::temporal_dlss_started()) {
                ImGui::PushStyleColor(ImGuiCol_Text, kGold);
                ImGui::TextWrapped("%s", extras::temporal_dlss_available()
                                             ? tr("DLSS 需要在启动时加载：已保存，重启游戏后生效。", "DLSS loads at start-up: saved, it applies after a restart.")
                                             : tr("找不到 DLSS 文件：可在启动器的「设置 → 超分」中从 NVIDIA 下载。", "The DLSS files are missing: the launcher downloads them from NVIDIA (Settings, under Upscaler)."));
                ImGui::PopStyleColor();
            }
            int pidx = dlss_preset_index(g3d.dlss_preset);
            if (card_choice("dlss_preset", "DLSS 模型", "DLSS model",
                            "DLSS 使用的 AI 模型（实时切换）。默认 = 驱动按模式自动选择；K 是 Transformer 模型，画质最好；J 拖影更少但更闪。",
                            "Which AI model DLSS uses (applies live). Default lets the driver choose per mode; K is the transformer model and "
                            "looks best; J ghosts less but flickers more.",
                            &pidx, kDlssPresetZh, kDlssPresetEn, kDlssPresetCount)) {
                g3d.dlss_preset = kDlssPresetKeys[pidx];
                mark(p);
            }
        }
        if (g3d.upscaler != "dlss" && card_slider_f("dlss_sharp", "锐化强度", "Sharpness",
                          "让远处的纹理和轮廓更清晰。\n若边缘出现白线，请适当调低。",
                          "Adjust FSR sharpening. Reduce it if bright outlines appear around objects.",
                          &g3d.sharpness, 0.0, 1.0, 0.05, "%.2f")) {
            nvn::set_dlss_live(nullptr, nullptr, static_cast<float>(g3d.sharpness));
            mark(p);
        }
    }

    const SliderHint h_pic_con = hint_contrast(pic.contrast);
    if (card_slider_f("pic_con", "对比度", "Contrast",
                      "拉大明暗反差。1.00 为游戏原版默认值，修改时画面实时变化。\n\n调高直到画面不再发平；如果阴影变成死黑，就调低。",
                      "Spreads tones from mid-grey; 1.00 is untouched. Applies live.\n\n"
                      "Raise it until the picture stops looking flat. Lower it if shadows turn solid black.",
                      &pic.contrast, 0.50, 1.50, 0.02, "%.2f", false, hint_tag(h_pic_con))) {
        extras::set_picture_live(pic);
        mark(p);
    }
    const SliderHint h_pic_sat = hint_saturation(pic.saturation);
    if (card_slider_f("pic_sat", "饱和度", "Saturation",
                      "调整画面色彩鲜艳程度。0.00 为黑白，1.00 为原版，推荐 1.00~1.20。\n\n调高直到颜色显得鲜活；如果皮肤或草地开始不自然，就调低。",
                      "Colour intensity; 1.00 is untouched. Applies live.\n\n"
                      "Raise it until colours look lively. Lower it if skin or grass starts to look unnatural.",
                      &pic.saturation, 0.00, 2.00, 0.05, "%.2f", false, hint_tag(h_pic_sat))) {
        extras::set_picture_live(pic);
        mark(p);
    }
    int aniso = 0;
    for (int i = 0; i < kAnisoCount; ++i)
        if (kAnisoValues[i] == d.anisotropy) aniso = i;
    if (card_choice("aniso", "各向异性过滤", "Anisotropic filtering",
                    "大幅提升地面、石板和远景斜向贴图的清晰度，几乎无性能损耗（推荐 8x 或 16x）。",
                    "Sharpens angled ground and distant textures at almost zero GPU cost (8x/16x recommended).",
                    &aniso, kAnisoZh, kAnisoEn, kAnisoCount)) {
        d.anisotropy = kAnisoValues[aniso];
        mark(p);
    }
    if (card_toggle("prewarm", "着色器预热", "Shader preloading",
                    "启动时在后台提前编译历史记录的渲染管线，大幅减少跑图进新区域时的首次编译卡顿。",
                    "Precompiles previously seen pipelines on background threads to reduce area-load stutter.",
                    &d.shader_prewarm, true)) {
        mark(p);
    }

    card_group("画面色调 (拖动实时生效)", "Colour Grading (Live)");
    if (card_button("pic_neutral", "恢复原版色调", "Preset: Neutral",
                    "将对比度、饱和度、黑位、伽马恢复为游戏原始输出，实时生效。",
                    "Resets contrast, saturation, black level and gamma to untouched game output.",
                    pic.neutral() ? tr("当前", "Active") : "")) {
        if (extras::picture_preset("neutral", &pic)) {
            extras::set_picture_live(pic);
            mark(p);
        }
    }
    if (card_button("pic_vivid", "鲜艳通透预设", "Preset: Vivid",
                    "适度提升通透度：对比度 1.10、饱和度 1.15、黑位 -0.03，可有效消除画面灰蒙感，实时生效。",
                    "Modest boost: contrast 1.10, saturation 1.15, black level -0.03. Live preview.",
                    pic.vivid() ? tr("当前", "Active") : "")) {
        if (extras::picture_preset("vivid", &pic)) {
            extras::set_picture_live(pic);
            mark(p);
        }
    }
    const SliderHint h_pic_blk = hint_black(pic.black);
    if (card_slider_f("pic_blk", "黑位调整", "Black level",
                      "设为负值（如 -0.03）可压暗发灰的暗部，让夜景和阴影更通透；0.00 为原版。\n\n把 HDR 测试图设为「黑位」，然后调整此项，直到最暗的方块刚好勉强可见。",
                      "Negative pulls hazy shadows toward pure black; 0.00 is untouched.\n\n"
                      "Set HDR test pattern to Black level, then adjust this until the darkest squares are only just visible.",
                      &pic.black, -0.25, 0.25, 0.01, "%+.2f", false, hint_tag(h_pic_blk))) {
        extras::set_picture_live(pic);
        mark(p);
    }
    const SliderHint h_pic_gam = hint_gamma(pic.gamma);
    if (card_slider_f("pic_gam", "伽马亮度", "Gamma",
                      "调整中间调亮度：大于 1.00 画面更亮，小于 1.00 更暗，不影响纯黑和纯白。\n\n如果人脸和场景太暗就调高，显得发白就调低。",
                      "Mid-tone brightness; 1.00 is untouched.\n\n"
                      "Raise it if faces and scenery look too dark. Lower it if they look washed out.",
                      &pic.gamma, 0.50, 2.00, 0.05, "%.2f", false, hint_tag(h_pic_gam))) {
        extras::set_picture_live(pic);
        mark(p);
    }

    card_group("贴图与渲染优化", "Textures & Rendering");
    if (card_slider_f("lod_bias", "贴图 LOD 偏移", "Texture LOD bias",
                      "负值（如 -0.50）会优先选用更清晰的贴图细节，正值更柔和。原生 1440p / 4K 下 0.00 ~ -0.50 最佳。",
                      "Negative values select sharper mip levels; 0.00 to -0.50 is ideal at 1440p / 4K.",
                      &d.lod_bias, -2.0, 2.0, 0.25, "%+.2f")) {
        mark(p);
    }
    int astc = 1;
    for (int i = 0; i < kAstcCount; ++i)
        if (d.astc_quality == kAstcValues[i]) astc = i;
    if (card_choice("astc", "ASTC 贴图转码质量", "ASTC texture quality",
                    "PC 显卡不支持主机 ASTC 压缩，需转码为 BC7。「高质量」会在后台精编并缓存到磁盘，画质与显存最均衡。",
                    "Converts Switch ASTC textures to BC7. High re-encodes cleanly in background and caches to disk.",
                    &astc, kAstcZh, kAstcEn, kAstcCount, true)) {
        d.astc_quality = kAstcValues[astc];
        mark(p);
    }
    if (card_toggle("fast_vram", "显存镜像加速", "Faster GPU memory",
                    "在独立显存保留常用缓冲副本（需额外最多 2 GiB 显存）。nxrt.ini 中的 [nvn] 设置优先于此项。",
                    "Keeps device-local copies of frequently read buffers. [nvn] in nxrt.ini takes priority.",
                    &d.fast_gpu_memory, true)) {
        mark(p);
    }
    if (card_toggle("barriers", "精简管线屏障", "Fewer GPU waits",
                    "减少冗余渲染屏障以略微提升性能；如遇老驱动花屏可关闭（使用完整屏障）。",
                    "Reduces redundant barriers for slightly higher speed; turn off if driver artifacts appear.",
                    &d.fewer_gpu_waits, true)) {
        mark(p);
    }

    card_group("后处理窗口缩放锐化 (可选)", "Post-Present Spatial Upscale (Optional)");
    {
        int sidx = 0;
        for (int i = 0; i < kSpatialUpCount; ++i)
            if (kSpatialUpModes[i] == up.mode) sidx = i;
        if (card_choice("up_mode", "窗口空间锐化器", "Spatial window sharpener",
                        "仅当游戏输出分辨率低于屏幕/窗口尺寸时触发（例如 1080p/1440p 游戏拉伸到 4K 全屏）；1:1 真原生输出时保持关闭即可。",
                        "Applies FSR 1 or NIS when upscaling a smaller game output to a larger window (no-op at 1:1 native).",
                        &sidx, kSpatialUpZh, kSpatialUpEn, kSpatialUpCount)) {
            up.mode = kSpatialUpModes[sidx];
            mark(p);
        }
    }
    if (up.mode == extras::UpscaleMode::Fsr1 || up.mode == extras::UpscaleMode::Nis) {
        if (card_slider_f("up_sharp", "空间锐化强度", "Spatial sharpness",
                          "调整 FSR 1 / NIS 窗口后处理锐化强度（0.00 关闭，1.00 最强）。",
                          "Sharpening strength for post-present FSR 1 / NIS.",
                          &up.sharpness, 0.0, 1.0, 0.05, "%.2f")) {
            mark(p);
        }
    }

    card_group("HDR 高动态范围输出", "HDR Output");
    // Native uses the HDR levels a game declares (nn::vi / NVN window metadata); offered only when the running game declares them
    const extras::HdrState hst = extras::hdr_state();
    const bool game_levels = hst.game_standard_nits >= 80.0f || hst.game_max_cll > 0.0f;
    // started in HDR: mode and format switch live; started with HDR off: turning it on needs a restart
    const bool hdr_live = hst.scene_hdr;
    int hmode = static_cast<int>(hdr.mode);
    if (card_choice("hdr_mode", "HDR 模式", "HDR mode",
                    "需要显示器和 Windows 都开启 HDR。游戏以 HDR 启动时可随时切换；以「关闭」启动时，开启 HDR 需要重启游戏。\n\n选「自动」，Windows 开启 HDR 时就会使用 HDR。",
                    "Needs an HDR display with Windows HDR turned on. Switches right away when the game started with HDR; if it started with HDR off, "
                    "turning HDR on needs a restart.\n\nChoose Auto to use HDR whenever Windows has HDR on.",
                    &hmode, kHdrModeZh, kHdrModeEn, game_levels || hmode == 3 ? 4 : 3, !hdr_live)) {
        hdr.mode = static_cast<extras::HdrMode>(hmode);
        mark(p);
    }
    int hstyle = static_cast<int>(hdr.style);
    if (card_choice("hdr_style", "HDR 风格", "HDR style",
                    "「准确」保留游戏原本的画面，只加上游戏里真实存在的高光亮度。「鲜艳」把画面拉伸得更亮、更有冲击力。\n\n想看到美术设计的原貌就选「准确」；想要更亮的画面就选「鲜艳」，再用「HDR 高光增强」调整。",
                    "Accurate keeps the game's own picture and adds only the brightness its highlights really have. Vivid stretches the picture for a brighter, punchier look.\n\n"
                    "Choose Accurate to see the game as its artists made it. Choose Vivid for a brighter look, then adjust it with HDR highlight boost.",
                    &hstyle, kHdrStyleZh, kHdrStyleEn, 2)) {
        hdr.style = static_cast<extras::HdrStyle>(hstyle);
        mark(p);
    }
    int hfmt = static_cast<int>(hdr.format);
    if (card_choice("hdr_fmt", "HDR 信号格式", "HDR format",
                    "发送给显示器的信号格式：HDR10 或 scRGB，自动会优先选用显示器原生支持的 HDR10。\n\n保持「自动」。只有显示器或录制软件需要 scRGB 时才修改。",
                    "Signal format sent to display (HDR10 or scRGB).\n\n"
                    "Leave this on Auto. Only change it if your display or recording software needs scRGB.",
                    &hfmt, kHdrFmtZh, kHdrFmtEn, 3, !hdr_live)) {
        hdr.format = static_cast<extras::HdrFormat>(hfmt);
        mark(p);
    }
    int peak = static_cast<int>(std::lround(hdr.peak_nits));
    const SliderHint h_peak = hint_peak(peak);
    if (card_slider_i("hdr_peak", "HDR 峰值亮度", "HDR peak brightness",
                      "高光能达到的最大亮度（尼特），设为自动则直接读取显示器上报的峰值亮度。\n\n把 HDR 测试图设为「峰值亮度」，然后调高此项，直到小方块消失。拿不准时，使用显示器规格中的最高亮度。",
                      "Maximum highlight brightness in nits (Auto reads display capability).\n\n"
                      "Set HDR test pattern to Peak brightness, then raise this until the small squares disappear. If you can't tell, use the maximum brightness from your display's specs.",
                      &peak, 0, 2000, 50, "%d nits", false, tr("自动", "Auto"), 200, hint_tag(h_peak))) {
        hdr.peak_nits = peak;
        mark(p);
    }
    int paper = static_cast<int>(std::lround(hdr.paper_white_nits));
    const SliderHint h_paper = hint_paper_white(paper);
    if (card_slider_i("hdr_paper", "HDR 纸白亮度", "HDR paper white",
                      "普通白色的亮度（尼特），自动会跟随系统 SDR 内容亮度设置。「HDR 界面亮度」为自动时，界面也使用此亮度。\n\n调整此项，直到云和雪等白色的东西明亮干净，看起来又不累眼。",
                      "Standard white luminance in nits. The UI uses it too while HDR UI brightness is on Auto.\n\n"
                      "Adjust this until white things like clouds and snow look bright and clean, but comfortable to look at.",
                      &paper, 0, 500, 10, "%d nits", false, tr("自动", "Auto"), 80, hint_tag(h_paper))) {
        hdr.paper_white_nits = paper;
        mark(p);
    }
    const SliderHint h_boost = hint_boost(hdr.highlight_boost);
    if (hdr.style == extras::HdrStyle::Vivid && card_slider_f("hdr_boost", "HDR 高光增强", "HDR highlight boost",
                      "控制高光向峰值亮度扩展的幅度，0.00 接近 SDR，1.00 标准 HDR。\n\n调高直到太阳和反光闪耀；如果明亮的天空变成一片白，就调低。",
                      "Expands highlights toward peak brightness.\n\n"
                      "Raise it until the sun and reflections sparkle. Lower it if bright skies turn into plain white.",
                      &hdr.highlight_boost, 0.0, 2.0, 0.10, "%.2f", false, hint_tag(h_boost))) {
        mark(p);
    }
    int ui_white = static_cast<int>(std::lround(hdr.ui_white_nits));
    const SliderHint h_ui = hint_ui_white(ui_white, hdr.paper_white_nits);
    if (card_slider_i("hdr_ui", "HDR 界面亮度", "HDR UI brightness",
                      "游戏菜单、HUD 与字幕的亮度（尼特），与画面其余部分分开调整。「自动」与纸白相同。\n\n调整此项，直到菜单和字幕清晰易读又不刺眼。",
                      "Brightness of the game's menus, HUD and subtitles in nits, separate from the rest of the picture. Auto matches paper white.\n\n"
                      "Adjust this until menus and subtitles are easy to read without glaring.",
                      &ui_white, 0, 500, 10, "%d nits", false, tr("自动", "Auto"), 80, hint_tag(h_ui))) {
        hdr.ui_white_nits = ui_white;
        mark(p);
    }
    if (card_toggle("hdr_deband", "HDR 去色带", "HDR debanding",
                    "用细微的噪点消除 HDR 拉伸后天空、雾气和光晕中出现的色带。\n\n保持开启。只有在画面中看到颗粒感时才关闭。",
                    "Hides the colour banding HDR can show in skies, fog and glows, using a very fine noise.\n\n"
                    "Leave this on. Turn it off only if you notice grain in the picture.", &hdr.deband)) {
        mark(p);
    }
    card_choice("hdr_pattern", "HDR 测试图", "HDR test pattern",
                "选择一张测试图，然后：\n- 峰值亮度：调高「HDR 峰值亮度」，直到小方块消失。\n- 亮度阶梯：把「HDR 峰值亮度」设为最后一格仍比左边更亮的那一格的亮度（从左到右 300 至 1000 尼特）。\n- 黑位：调整「黑位」，直到最暗的方块刚好勉强可见。",
                "Pick a test pattern, then:\n- Peak brightness: raise HDR peak brightness until the small squares disappear.\n- Brightness staircase: set HDR peak brightness to the last bar that is still brighter than the one to its left (bars go 300 to 1000 nits, left to right).\n- Black level: adjust Black level until the darkest squares are only just visible.",
                &pattern_index, kHdrPatternZh, kHdrPatternEn, 4);
    if (chosen_pattern() != extras::HdrPattern::None) extras::set_hdr_pattern(chosen_pattern(), static_cast<float>(hdr.peak_nits));

    // ---- Experimental: options of this PC version, not of the game, each with what it costs ----
    card_group("实验性功能", "Experimental");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));   // a plain note, not a warning
    ImGui::TextWrapped("%s", tr("实验性功能：并非在所有系统上效果都一样。",
                                "Experimental features: they may not work the same way on every system."));
    ImGui::PopStyleColor();
    {   // [nvn] mirror_capture: auto / on / off, with what it does and what it costs
        static constexpr const char* kCapKeys[] = {"auto", "on", "off"};
        static constexpr const char* kCapZh[] = {"自动 (显存足够时开启)", "开启", "关闭 (节省显存)"};
        static constexpr const char* kCapEn[] = {"Automatic (on when the card has room)", "On", "Off (saves video memory)"};
        int ci = 0;
        for (int i = 0; i < 3; ++i)
            if (g3d.capture == kCapKeys[i]) ci = i;
        if (card_choice("mirror_cap", "帧流水线 (Mirror Capture)", "Frame pipelining (mirror capture)",
                        "让游戏在当前画面还在绘制时就准备好下一帧，画面更流畅，也能消除部分显卡上的闪烁。代价：多占用约 2–3.5 GB 显存。重启后生效。",
                        "Lets the game get the next frame ready while the current one is still being drawn, for smoother play. It also "
                        "removes flicker on some graphics cards. The cost: about 2-3.5 GB of extra video memory. Takes effect after a restart.",
                        &ci, kCapZh, kCapEn, 3, true)) {
            g3d.capture = kCapKeys[ci];
            mark(p);
        }
    }

    pane_end();
}

// ---- Tab 2: Audio -------------------------------------------------------------------------------------------------------------------
void Menu::tab_audio(Page& p) {
    AudioSettings& a = p.edit.audio;
    if (!p.audio_loaded) load_audio_devices(p);

    pane_begin("tab_audio");

    card_group("音量控制", "Volume");
    int vol_pct = static_cast<int>(std::lround(a.volume * 100.0));
    if (card_slider_i("vol", "主音量", "Master volume",
                      "控制游戏整体输出音量（0% 静音 ~ 100% 满音量）。",
                      "Master audio output gain (0% to 100%).",
                      &vol_pct, 0, 100, 5, "%d%%")) {
        a.volume = std::clamp(vol_pct, 0, 100) / 100.0;
        mark(p);
    }
    if (card_toggle("mute_bg", "切出窗口时自动静音", "Mute when unfocused",
                    "当你 Alt+Tab 切换到桌面或其他软件时自动静音，切回游戏自动恢复。",
                    "Automatically mutes game audio when the window loses focus.", &a.mute_unfocused)) {
        mark(p);
    }


    {
        std::vector<std::string> devs;
        devs.emplace_back(tr("系统默认设备", "System default"));
        int cur = 0;
        for (std::size_t i = 0; i < p.audio_devices.size(); ++i) {
            devs.push_back(p.audio_devices[i]);
            if (a.device == p.audio_devices[i]) cur = static_cast<int>(i) + 1;
        }
        if (card_choice_vec("adev", "音频输出设备", "Output device",
                            "选择播放游戏声音的扬声器或耳机设备。更改输出设备需重启游戏生效。",
                            "Selects the audio output device (takes effect on next launch).",
                            &cur, devs, true)) {
            a.device = cur == 0 ? "default" : p.audio_devices[static_cast<std::size_t>(cur - 1)];
            mark(p);
        }
    }
    {
        char cnt[48];
        std::snprintf(cnt, sizeof cnt, tr("共 %d 个设备", "%d devices"), static_cast<int>(p.audio_devices.size()));
        if (card_button("refresh_audio", "刷新音频设备列表", "Refresh audio devices",
                        "如果刚插入耳机或切换了声卡，点击此项重新扫描可用输出设备。",
                        "Rescan available audio output devices.", cnt)) {
            load_audio_devices(p);
            set_notice(p, tr("音频设备列表已刷新", "Audio device list refreshed"), false);
        }
    }

    pane_end();
}

// ---- Tab 3: Controls ----------------------------------------------------------------------------------------------------------------
void Menu::tab_controls(UiHost& host, const LiveStatus& live, Page& p) {
    PadSettings& pad = p.edit.pad;

    pane_begin("tab_controls");

    card_group("手柄按键布局", "Gamepad layout");
    {
        static const char* const kLayoutZh[] = {"按位置 (Switch)", "按手柄标签"};
        static const char* const kLayoutEn[] = {"Position (Switch)", "Button labels"};
        int layout = pad.label_abxy ? 1 : 0;
        if (card_choice("face_layout", "ABXY 布局", "ABXY layout",
                        "按位置时右侧为 A、下方为 B、上方为 X、左侧为 Y。按标签时使用系统报告的字母。按 ZR 应用并保存。",
                        "Position maps right to A, bottom to B, top to X and left to Y. Labels use the letters reported by the system. Press ZR to apply and save.",
                        &layout, kLayoutZh, kLayoutEn, 2)) {
            pad.label_abxy = layout == 1;
            mark(p);
        }
    }
    if (card_toggle("swap_ab", "对调 A / B", "Swap A / B",
                    "确认与取消键相反时开启。按 ZR 应用并保存，游戏与本菜单同时生效。自定义按键映射优先。",
                    "Use when confirm and cancel are reversed. ZR applies this to the game and overlay. Custom button bindings take priority.",
                    &pad.swap_ab)) mark(p);
    if (card_toggle("swap_xy", "对调 X / Y", "Swap X / Y",
                    "仅对调 X 和 Y。按 ZR 应用并保存。自定义按键映射优先。",
                    "Exchange X and Y independently. Press ZR to apply and save. Custom button bindings take priority.",
                    &pad.swap_xy)) mark(p);


    {
        static const char* const kPromptZh[] = {"自动识别 (推荐)", "任天堂 Switch", "微软 Xbox", "索尼 PlayStation"};
        static const char* const kPromptEn[] = {"Auto (recommended)", "Nintendo Switch", "Xbox", "PlayStation"};
        int ps_idx = 0;
        switch (p.edit.prompts.style) {
            case PromptStyle::Switch:      ps_idx = 1; break;
            case PromptStyle::Xbox:        ps_idx = 2; break;
            case PromptStyle::PlayStation: ps_idx = 3; break;
            default:                       ps_idx = 0; break;
        }
        if (card_choice("prompt_style", "按键提示样式", "Button prompts",
                        "选择按键提示的图标样式。实际按键由上面的布局与对调设置控制。",
                        "Choose the button icon style. The layout and swap settings above control input.",
                        &ps_idx, kPromptZh, kPromptEn, 4)) {
            static const PromptStyle kMap[] = {PromptStyle::Auto, PromptStyle::Switch, PromptStyle::Xbox, PromptStyle::PlayStation};
            p.edit.prompts.style = kMap[ps_idx];
            Settings cur = host.settings();
            cur.prompts.style = p.edit.prompts.style;
            host.apply(cur);
        }
    }
    if (card_slider_f("ls_dz", "左摇杆死区", "Left stick dead zone",
                      "过滤左摇杆（移动）中心轻微漂移，数值越大需要推得越远才开始响应。",
                      "Filters minor left-stick drift near centre.", &pad.stick_deadzone, 0.0, 0.50, 0.02, "%.2f")) {
        mark(p);
    }
    if (card_slider_f("ls_max", "左摇杆满推量程", "Left stick outer range",
                      "达到满速奔跑所需的推杆幅度（0.50 ~ 1.00，实时生效）。如果摇杆推到底只报 0.90 导致人物只能慢走，调低此项即可。",
                      "Stick travel that counts as full deflection (0.50 - 1.00, live). Lower this if full tilt only reaches ~0.9 and makes the character walk.",
                      &pad.stick_max, 0.50, 1.00, 0.02, "%.2f")) {
        mark(p);
    }
    if (card_slider_f("rs_dz", "右摇杆死区", "Right stick dead zone",
                      "过滤右摇杆（旋转视角）中心轻微漂移。",
                      "Filters minor right-stick drift near centre.", &pad.right_deadzone, 0.0, 0.50, 0.02, "%.2f")) {
        mark(p);
    }
    card_group("摇杆校准", "Stick calibration");
    {   // Stick calibration (issue #76): a stick that rests off zero cannot be fixed by a dead zone - the dead zone
        // removes the small signal, but the axis still leans, so one direction walks slowly (left) or the camera
        // creeps (right). The measured rest position is subtracted from the raw axis before the dead zone.
        const nxrt::play::LivePadConfig lp = nxrt::play::live_pad_config();
        auto stick_calibration = [&](const char* id, const char* zh, const char* en, float rawX, float rawY, int* cx, int* cy) {
            ImGui::PushID(id);
            ImGui::TextColored(kDimText, "%s  x %+.2f  y %+.2f", tr(zh, en), rawX, rawY);
            if (ImGui::SmallButton(tr("以此为中位", "Set centre here"))) {
                *cx = static_cast<int>(std::lround(static_cast<double>(rawX) * 32767.0));
                *cy = static_cast<int>(std::lround(static_cast<double>(rawY) * 32767.0));
                mark(p);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton(tr("清除校准", "Clear"))) {
                *cx = *cy = 0;
                mark(p);
            }
            double dx = static_cast<double>(*cx), dy = static_cast<double>(*cy);
            const std::string sid_x = std::string(id) + "_x", sid_y = std::string(id) + "_y";
            if (card_slider_f(sid_x.c_str(), "中位 X", "Centre X",
                              "静止时摇杆报出的 X 值（原始单位）。手柄用久了会偏向一侧，把静止位置设成中位即可抵消。",
                              "The X the stick reports at rest, in raw units. A worn stick leans one way and that direction then walks slowly.",
                              &dx, -8000.0, 8000.0, 25.0, "%.0f")) {
                *cx = static_cast<int>(std::lround(dx));
                mark(p);
            }
            if (card_slider_f(sid_y.c_str(), "中位 Y", "Centre Y",
                              "同上，Y 轴。先按住不动，看上面的原始值稳定后点「以此为中位」。",
                              "Same for Y. Hold the stick still, watch the raw value settle, then press Set centre here.",
                              &dy, -8000.0, 8000.0, 25.0, "%.0f")) {
                *cy = static_cast<int>(std::lround(dy));
                mark(p);
            }
            ImGui::PopID();
        };
        stick_calibration("ls_cal", "左摇杆原始值:", "Left stick, raw:", lp.raw_ls_x, lp.raw_ls_y,
                          &p.edit.pad.ls_center_x, &p.edit.pad.ls_center_y);
        stick_calibration("rs_cal", "右摇杆原始值:", "Right stick, raw:", lp.raw_rs_x, lp.raw_rs_y,
                          &p.edit.pad.rs_center_x, &p.edit.pad.rs_center_y);
    }
    if (card_slider_f("look_s", "右摇杆视角灵敏度", "Right-stick look sensitivity",
                      "控制手柄右摇杆旋转镜头的速度倍率（0.25x ~ 3.00x，实时生效）。",
                      "Multiplier for right-stick camera rotation speed (0.25x - 3.00x).", &pad.look_sens, 0.25, 3.00, 0.05, "%.2fx")) {
        mark(p);
    }
    card_group("鼠标 (应用后实时生效)", "Mouse (Live)");
    if (card_toggle("mouse_cap", "鼠标锁定视角", "Mouse camera capture",
                    "开启：游戏聚焦时锁定指针并旋转视角。关闭：释放鼠标指针，适合纯手柄或窗口多任务（实时生效）。",
                    "On: capture pointer for mouse camera while focused. Off: leave the cursor free (applies live).",
                    &p.edit.mouse.camera_capture)) {
        mark(p);
    }
    if (card_slider_f("mouse_scale", "鼠标灵敏度", "Mouse sensitivity",
                      "鼠标移动多少计数让右摇杆满偏：数值越小转得越快（1 ~ 60）。",
                      "Mouse counts for a fully deflected right stick: smaller turns faster (1 - 60).",
                      &p.edit.mouse.stick_scale, 1.0, 60.0, 1.0, "%.0f")) {
        mark(p);
    }
    if (card_toggle("pad_invy", "反转手柄垂直视角", "Invert right-stick Y",
                    "开启后右摇杆向上推会向下看（实时生效）。",
                    "Pushing right stick up looks down (applies live).", &pad.invert_y)) {
        mark(p);
    }
    if (card_toggle("rumble", "手柄震动反馈", "Controller rumble",
                    "开启或关闭游戏内对手柄发送的震动反馈（实时生效）。",
                    "Enables or disables gamepad vibration (applies live).", &pad.rumble)) {
        mark(p);
    }
    if (card_slider_f("rumble_s", "震动强度", "Rumble strength",
                      "调整手柄震动的强弱（0.00x 静音 ~ 1.00x 标准强度，实时生效）。",
                      "Scales gamepad vibration intensity (0.00x - 1.00x).", &pad.rumble_scale, 0.0, 1.0, 0.10, "%.2fx")) {
        mark(p);
    }

    ImGui::Spacing();
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    if (ImGui::CollapsingHeader(tr("实时手柄 / 键盘输入状态测试", "Live Switch Pad Monitor"), ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::PushFont(nullptr, 15 * u / ImGui::GetStyle().FontScaleDpi);
        for (int i = 0; i < kSwitchButtonCount; ++i) {
            const bool on = (live.out.buttons & hid::btn(kSwitchButtons[i].bit)) != 0;
            ImGui::PushID(i);
            ImGui::PushStyleColor(ImGuiCol_Button, on ? kPressed : kReleased);
            ImGui::Button(kSwitchButtons[i].name, ImVec2(70 * u, 28 * u));
            ImGui::PopStyleColor();
            ImGui::PopID();
            if (i % 8 != 7) ImGui::SameLine();
        }
        ImGui::PopFont();
        ImGui::Text("LS (%.2f, %.2f)   RS (%.2f, %.2f)", live.out.lx, live.out.ly, live.out.rx, live.out.ry);
    }
    ImGui::PopItemFlag();

    // Generated from the bindings that are actually loaded, and editable in place: a key chip starts a capture for
    // that row, "x" removes it, "+" adds another key to the action. Conflicts unbind the other action (see
    // poll_capture), so one input never drives two things.
    card_group("按键绑定（点按键重新绑定 · × 移除 · + 增加）", "Key bindings (click a key to rebind · × remove · + add)");
    // Resetting the keys is its own action: the footer's Defaults button reloads every setting, which is a heavy way
    // to undo one bad rebind.
    ImGui::PushID("bindings");
    if (ImGui::SmallButton(tr("恢复默认按键", "Reset keys"))) {
        p.edit.bindings = host.factory().bindings;
        mark(p);
        set_notice(p, tr("按键已恢复默认，点「应用并保存」生效", "Keys back to the factory set; Apply & Save to keep it"), false);
    }
    {
        static const Act kOrder[] = {
            Act::MoveForward, Act::MoveBack, Act::MoveLeft, Act::MoveRight,
            Act::LookUp, Act::LookDown, Act::LookLeft, Act::LookRight,
            Act::BtnA, Act::BtnB, Act::BtnX, Act::BtnY,
            Act::BtnL, Act::BtnR, Act::BtnZL, Act::BtnZR,
            Act::DpadUp, Act::DpadDown, Act::DpadLeft, Act::DpadRight,
            Act::BtnPlus, Act::BtnMinus, Act::BtnLStick, Act::BtnRStick,
        };
        int erase_at = -1;
        auto binding_help = [&](Act action) {
            if (ImGui::IsItemFocused()) {
                shown = {0, act_label(action), tr("选择按键重新绑定，按 × 移除，按 + 添加。按 Esc 取消捕获。",
                                                  "Select a key to rebind it, × to remove or + to add. Escape cancels capture."), ""};
            }
        };
        for (Act a : kOrder) {
            std::vector<int> rows;
            for (int i = 0; i < static_cast<int>(p.edit.bindings.size()); ++i) {
                const Binding& b = p.edit.bindings[static_cast<std::size_t>(i)];
                if (b.act != a || b.in.kind == InKind::None) continue;
                if (b.ctx != Ctx::All && b.ctx != Ctx::Menu) continue;   // the layers that apply while the game runs
                rows.push_back(i);
            }
            const auto start = ImGui::GetCursorScreenPos();
            const float end = start.x + ImGui::GetContentRegionAvail().x;
            const float label_w = 218 * u;
            ImGui::Dummy({label_w, ImGui::GetTextLineHeight()});
            sky::text({start, {start.x + label_w, start.y + ImGui::GetTextLineHeight()}}, act_label(a), 17 * u, sky::white, 0);
            ImGui::SameLine(label_w);
            if (rows.empty()) {
                ImGui::TextColored(kDimText, "%s", tr("（未绑定）", "(unbound)"));
                ImGui::SameLine();
            }
            for (int idx : rows) {
                ImGui::PushID(idx);
                const std::string nm = pretty_input(p.edit.bindings[static_cast<std::size_t>(idx)].in);
                if (ImGui::GetCursorScreenPos().x + ImGui::CalcTextSize(nm.c_str()).x + 68*u > end)
                    ImGui::SetCursorPos({label_w, ImGui::GetCursorPosY() + ImGui::GetTextLineHeightWithSpacing()});
                if (ImGui::SmallButton(nm.c_str())) {
                    p.rebind = idx;
                    host.begin_capture();
                }
                binding_help(a);
                ImGui::SameLine();
                if (ImGui::SmallButton("×")) erase_at = idx;
                binding_help(a);
                ImGui::PopID();
                ImGui::SameLine();
            }
            ImGui::PushID(1000 + static_cast<int>(a));
            if (ImGui::GetCursorScreenPos().x + 35 * u > end)
                ImGui::SetCursorPos({label_w, ImGui::GetCursorPosY() + ImGui::GetTextLineHeightWithSpacing()});
            if (ImGui::SmallButton("+")) {
                p.edit.bindings.push_back(Binding{InputId{}, Ctx::All, a, Trig::Press, 0});
                p.rebind = static_cast<int>(p.edit.bindings.size()) - 1;
                host.begin_capture();
            }
            binding_help(a);
            last_id = ImGui::GetItemID();
            if (last_id == previous_last && focus_last) {
                focus_widget(last_id, ImGui::GetCurrentWindow());
                ImGui::SetScrollHereY(1.f);
            }
            ImGui::PopID();
        }
        if (erase_at >= 0) {
            p.edit.bindings.erase(p.edit.bindings.begin() + erase_at);
            mark(p);
            set_notice(p, tr("已删除该按键绑定", "Binding removed"), false);
        }
    }
    ImGui::PopID();
    ImGui::TextWrapped("%s", tr("鼠标灵敏度在「鼠标」分组里调；按 F1（或手柄同时按 - 与 +）呼出本菜单。",
                                         "Mouse sensitivity is in the Mouse group above; gamepad MINUS + PLUS opens this menu."));

    pane_end();
}

// ---- Tab 4: Overlay, Hotkeys & Language ---------------------------------------------------------------------------------------------
void Menu::tab_overlay(UiHost& host, const LiveStatus& live, Page& p) {
    const FpsSettings fps = host.settings().fps;

    pane_begin("tab_overlay");

    card_group("帧率与性能监控 (实时生效)", "Performance Overlay (Live)");
    bool show = fps.show;
    if (card_toggle("fps_show", "显示帧率监控", "Show FPS counter",
                    "在屏幕角落实时显示当前帧率，也可随时按 F10 开关。",
                    "Shows a live frame rate counter in the corner (hotkey F10).", &show)) {
        FpsSettings f = fps;
        f.show = show;
        set_fps_live(host, f);
    }

    int corner = static_cast<int>(fps.corner);
    if (card_choice("fps_corner", "监控显示位置", "Overlay corner",
                    "选择帧率监控卡片停靠在屏幕的哪一个角落。",
                    "Selects which corner displays the FPS counter.",
                    &corner, kCornerZh, kCornerEn, kCornerCount)) {
        FpsSettings f = fps;
        f.corner = static_cast<Corner>(corner);
        set_fps_live(host, f);
    }

    int detail = std::clamp(fps.detail, 0, kFpsDetailCount - 1);
    if (card_choice("fps_detail", "监控信息详细度", "Counter detail",
                    "可选仅显示 FPS、简洁统计，或开启「详细性能监控面板」实时查看 GPU/显存/CPU/内存、帧时间曲线、渲染管线耗时与当前分辨率/超分状态。",
                    "Choose compact FPS-only counter or the full Detailed Performance HUD (GPU/VRAM/CPU/RAM, frame-time graph, pipeline timings, resolution & scaling).",
                    &detail, kFpsDetailZh, kFpsDetailEn, kFpsDetailCount)) {
        FpsSettings f = fps;
        f.detail = detail;
        set_fps_live(host, f);
    }

    bool in_shots = fps.in_screenshots;
    if (card_toggle("fps_shots", "截图时包含帧率监控", "Include counter in screenshots",
                    "关闭（推荐）：按 F12 截图时会保存纯净无遮挡的游戏画面。",
                    "Off (recommended) keeps F12 screenshots clean without the FPS counter.", &in_shots)) {
        FpsSettings f = fps;
        f.in_screenshots = in_shots;
        set_fps_live(host, f);
    }

    {
        const std::string key = input_name(fps.key);
        const char* right = p.fps_capture ? tr("请按键盘按键...", "Press a key...") : (key.empty() ? "F10" : key.c_str());
        if (card_button("fps_key", "更改帧率监控快捷键", "Change FPS hotkey",
                        "点击后按任意键盘按键即可替换默认的 F10 帧率开关快捷键，按 Esc 取消。",
                        "Click and press any keyboard key to rebind the FPS overlay toggle.", right)) {
            stop_rebind(host, p);
            p.fps_capture = true;
            host.begin_capture();
        }
    }

    card_group("游戏与菜单语言", "Game & Menu Language");
    {
        static const char* const kLangs[] = {"简体中文", "English"};
        int lang = chinese ? 0 : 1;
        if (card_choice("menu_lang", "菜单界面语言", "Menu language",
                        "在简体中文与英文之间实时切换当前 F1 设置菜单的显示语言，并自动保存到 controls.ini。",
                        "Switches the F1 settings menu between Simplified Chinese and English (saved automatically).",
                        &lang, kLangs, kLangs, 2)) {
            chinese = (lang == 0);
            page.notice_until = 0;
            FpsSettings f = fps;
            f.menu_lang = chinese ? "zh" : "en";
            set_fps_live(host, f);
        }
    }

    {
        const auto& title = services::profile();
        auto& language = p.edit.fastboot.language;
        GameLanguageChoices choices(title, language);
        if (title.language_override) {
            row("game_lang", tr("游戏文字语言（已锁定）", "Game text (locked)"),
                          tr(choices.zh[choices.selected], choices.en[choices.selected]),
                          tr("请将 nxrt.ini 的 [system] language 设为 auto，取消 NXRT_SYSTEM_LANGUAGE 覆盖后重启。",
                             "Set [system] language to auto in nxrt.ini, remove any NXRT_SYSTEM_LANGUAGE override and restart."),
                          Kind::ReadOnly);
        } else if (card_choice("game_lang", "游戏文字语言", "Game text language",
                               "选择游戏文字语言，按 ZR 或「应用并保存」后重启游戏。设置菜单语言独立调整。",
                               "Choose the game text language. Press ZR or Apply & Save, then restart the game. Menu language is separate.",
                               &choices.selected, choices.zh, choices.en, choices.count, true)) {
            language = choices.keys[choices.selected];
            mark(p);
        }
    }

    card_group("常用快捷键速查", "Hotkeys Reference");
    auto shortcut = [&](const char* id, const char* zh, const char* en, const char* desc_zh, const char* desc_en, const char* keys) {
        row(id, tr(zh, en), keys, tr(desc_zh, desc_en), Kind::ReadOnly);
    };
    shortcut("hk_f1", "打开 / 关闭系统设置菜单", "Toggle settings menu",
                "同时按减号和加号键打开或关闭设置。菜单打开时会屏蔽游戏输入。",
                "Opens or closes this menu while blocking game input. Gamepad: Minus + Plus.", "F1 / Esc");
    const auto fps_key = input_name(fps.key);
    shortcut("hk_f10", "开关帧率性能监控", "Toggle FPS counter",
                "随时在右上角显示或隐藏实时帧率与帧时间监控。",
                "Toggles the live corner FPS overlay.", fps_key.empty() ? "F10" : fps_key.c_str());
    shortcut("hk_f11", "切换全屏 / 窗口模式", "Toggle fullscreen",
                "在无边框全屏与窗口模式之间瞬间切换。",
                "Instantly toggles borderless fullscreen and windowed mode.", "F11 / Alt+Enter");
    shortcut("hk_f12", "保存无损 PNG 截图", "Save PNG screenshot",
                "将当前原生高清画面保存为无损 PNG 到 xc2/build/boot/shots_manual/ 目录。",
                "Saves a lossless PNG screenshot into shots_manual/.", "F12");

    card_group("实时运行状态", "Live status");
    // Read-only rows stay reachable by D-pad, even below the fold.
    auto status = [&](const char* id, const char* zh, const char* en, const char* value) {
        row(id, tr(zh, en), value, tr("当前运行状态", "Current runtime status"), Kind::ReadOnly);
    };
    char value[128];
    std::snprintf(value, sizeof value, "%d x %d  (%.1f fps)", live.width, live.height, live.fps);
    status("output", "画面", "Output", value);
    std::snprintf(value, sizeof value, "%.1f Hz  |  %s", live.refresh_hz, cstr(live.present_mode));
    status("refresh", "显示器", "Display", value);
    const auto hdr = extras::hdr_state();
    std::snprintf(value, sizeof value, "%s (%s)", hdr.scene_hdr ? tr("开", "On") : tr("关", "Off"), extras::output_kind_name(hdr.output));
    status("hdr", "HDR", "HDR", value);
    const auto dlss = nvn::dlss_live_info();
    const auto& name = dlss.active_name.empty() ? dlss.upscaler : dlss.active_name;
    status("scaler", "3D 超分", "3D upscaler", name.empty() ? "-" : name.c_str());
    const auto vram = nvn::vram_live_info();
    if (vram.vram_total_mb > 0) {
        if (vram.budget_live)
            std::snprintf(value, sizeof value, "%llu / %llu MiB", static_cast<unsigned long long>(vram.vram_used_mb),
                          static_cast<unsigned long long>(vram.vram_total_mb));
        else std::snprintf(value, sizeof value, "%llu MiB", static_cast<unsigned long long>(vram.vram_total_mb));
        status("vram", "显存", "VRAM", value);
        std::snprintf(value, sizeof value, "%llu / %llu MiB%s", static_cast<unsigned long long>(vram.pool_copy_mb),
                      static_cast<unsigned long long>(vram.pool_cap_mb), vram.capture_on ? " (capture)" : "");
        status("copies", "拷贝池", "Copy pool", value);
    }
    const int backlog = gfx::shader_backlog();
    std::snprintf(value, sizeof value, tr("剩余 %d", "%d left"), backlog);
    status("shaders", "着色器缓存", "Shader cache", backlog > 0 ? value : tr("已就绪", "Ready"));
    status("pad", "手柄", "Controller", live.pads ? live.pad_name.c_str() : tr("未连接", "None"));
    pane_end();
}


// Only the option list and the actions participate in ImGui navigation. The remaining
// buttons have direct pad shortcuts and can be clicked without moving the list cursor.
bool hit(const char* id, ImRect rect, bool nav = false) {
    ImGui::SetCursorScreenPos(rect.Min);
    return ImGui::InvisibleButton(id, rect.GetSize(), nav ? ImGuiButtonFlags_EnableNav : ImGuiButtonFlags_None);
}

bool pressed(ImGuiKey k) { return ImGui::IsKeyPressed(k, false); }

void Menu::tabs(bool inputs) {
    static constexpr const char* names[][2] = {
        {"显示", "Display"}, {"画质", "Graphics"}, {"音频", "Audio"}, {"控制", "Controls"}, {"系统", "System"}
    };
    const int count = IM_ARRAYSIZE(names);
    auto* dl = ImGui::GetWindowDrawList();
    const float x = origin.x, y = origin.y, h = 69 * u;
    const float cy = y + h / 2;
    int next = page.active_tab;
    dl->AddRectFilledMultiColor({x, y}, {x + 1000*u, y + h}, 0xffba4a32, 0xffd36346, 0xffb14932, 0xffb94d31);
    dl->AddLine({x, y + h}, {x + 1000*u, y + h}, sky::pale);
    for (int direction : {-1, 1}) {
        const float cx = x + (direction < 0 ? 47 : 953) * u;
        const char* label = direction < 0 ? "L" : "R";
        const bool clicked = hit(label, {cx - 27*u, y, cx + 27*u, y + h});
        sky::key({cx, cy}, 21*u, label, true, ImGui::IsItemHovered());
        if (inputs && (clicked || pressed(direction < 0 ? ImGuiKey_GamepadL1 : ImGuiKey_GamepadR1) ||
                       pressed(direction < 0 ? ImGuiKey_Q : ImGuiKey_E) ||
                       pressed(direction < 0 ? ImGuiKey_PageUp : ImGuiKey_PageDown)))
            next = (page.active_tab + count + direction) % count;
    }
    for (int i = 0; i < count; ++i) {
        const float l = x + (85 + 166 * i) * u, r = l + 166*u;
        ImGui::PushID(i);
        if (hit("##category", {l, y, r, y + h}) && inputs) next = i;
        ImGui::PopID();
        const bool active = next == i;
        const ImU32 col = active ? sky::white : IM_COL32(233, 240, 255, 255);
        if (active) {
            const ImU32 t = IM_COL32(107, 174, 255, 30), b = IM_COL32(154, 226, 255, 117);
            dl->AddRectFilledMultiColor({l, y}, {r, y + h}, t, t, b, b);
            dl->AddRectFilled({l, y + h - 3*u}, {r, y + h}, sky::white);
            dl->AddTriangleFilled({(l+r)/2 - 7*u, y+h}, {(l+r)/2 + 7*u, y+h}, {(l+r)/2, y+h+4*u}, sky::white);
        } else if (ImGui::IsItemHovered()) dl->AddRectFilled({l,y}, {r,y+h}, 0x20ffffff);
        if (i) dl->AddLine({l, y + 22*u}, {l, y + h - 22*u}, 0x45ffffff);
        const float icon = (chinese ? 57 : 40) * u;
        sky::tab_icon({l + icon, cy}, 25*u, i, col);
        sky::text({l + icon + 20*u, y, r - 4*u, y+h}, names[i][!chinese], (chinese ? 20 : 18)*u,
                  col, 0, chinese ? fonts.normal : fonts.italic);
    }
    if (next != page.active_tab) {
        page.active_tab = next;
        shown = {};
        focus_first = true;
        focus_actions = false;
        drag_id = last_id = restore_focus = 0;
    }
}

// Lay out the same lines that will be drawn. ImGui's default tight leading makes
// adjacent rows of full-height Chinese glyphs touch on small displays.
std::vector<std::string_view> wrap_help(ImFont* font, float size, float width, const std::string& text) {
    std::vector<std::string_view> lines;
    const char* cursor = text.data();
    const char* end = cursor + text.size();
    while (cursor < end) {
        const char* newline = std::find(cursor, end, '\n');
        while (cursor < newline) {
            const char* next = font->CalcWordWrapPosition(size, cursor, newline, width);
            if (next <= cursor) {
                unsigned int cp;
                next = cursor + ImTextCharFromUtf8(&cp, cursor, newline);
            }
            lines.emplace_back(cursor, next - cursor);
            cursor = next;
            while (cursor < newline && *cursor == ' ') ++cursor;
        }
        if (cursor < end) ++cursor;
    }
    return lines;
}

void Menu::side(UiHost& host, gfx::Overlay* ov, const LiveStatus& live, bool inputs) {
    auto* dl = ImGui::GetWindowDrawList();
    const float l = origin.x + 670*u, r = origin.x + 966*u, top = origin.y + 89*u;
    const float bottom = origin.y + height - 69*u, actions = bottom - 81*u;
    dl->AddLine({l - 19*u, top}, {l - 19*u, bottom}, IM_COL32(209, 232, 255, 134));
    // A long explanation borrows height from the thumbnail. All actions stay pinned.
    std::string body = shown.body;
    if (!shown.value.empty()) body += "\n" + shown.value;
    const float restart_h = shown.restart ? 23*u : 0;
    float fs = std::round(17*u);
    const float width = r - l;
    ImFont* help_font = sky::device_font(fonts.normal, shown.value.c_str());
    auto lines = wrap_help(help_font, fs, width - 2*u, body);
    if (lines.size() * fs * 1.35f + restart_h > actions - top - 100*u) {
        fs = std::round(15*u);
        lines = wrap_help(help_font, fs, width - 2*u, body);
    }
    const float line_h = std::min(std::round(fs * 1.35f), (actions - top - restart_h - 42*u) / std::max<size_t>(1, lines.size()));
    const float picture_h = std::min(163*u, actions - top - line_h * lines.size() - restart_h - 57*u);
    float title_y = top;
    if (picture_h >= 65*u) {
        ImRect box(l, top, r, top + picture_h);
        title_y = box.Max.y + 12*u;
        if (page.active_tab == 2) {
            sky::volume(box, page.edit.audio.volume);
        } else if (page.active_tab == 3) {
            const auto& pad = page.edit.pad;
            constexpr PadSrc positions[] = {PadSrc::East, PadSrc::South, PadSrc::North, PadSrc::West};
            const char* names[4];
            for (int i = 0; i < 4; ++i) {
                uint64_t mask = pad.remap[static_cast<int>(positions[i])];
                if (mask == kPadDefault)
                    mask = pad_default_buttons(positions[i], pad.label_abxy && !live.switch_face_labels, pad.swap_ab, pad.swap_xy);
                names[i] = mask ? "+" : "-";
                for (const auto& button : kSwitchButtons)
                    if (mask == hid::btn(button.bit)) names[i] = button.name;
            }
            sky::pad(box, names, shown.face_pair);
        } else {
            if (hit("##zoom", box) && inputs) preview = true;
            const auto tex = ov ? ov->menu_preview() : 0;
            const float aspect = ImGui::GetIO().DisplaySize.x / ImGui::GetIO().DisplaySize.y;
            dl->AddRectFilled(box.Min, box.Max, IM_COL32(39, 68, 163, 192));
            if (tex) {
                // Preserve 16:10 and ultrawide proportions when fitting the thumbnail.
                const float w = std::min(width, picture_h * aspect);
                const float h = w / aspect;
                const auto c = box.GetCenter();
                dl->AddImage(tex, {c.x - w/2, c.y - h/2}, {c.x + w/2, c.y + h/2});
            } else {
                sky::text(box, tr("预览游戏画面", "View game picture"), 18*u);
            }
            dl->AddRect(box.Min, box.Max, ImGui::IsItemHovered() ? sky::yellow : sky::white, 0, std::max(1.f,u));
            const float x = r - 15*u, y = box.Max.y - 15*u;
            dl->AddRectFilled({x - 13*u,y - 13*u}, {x + 13*u,y + 13*u}, 0x66000000);
            for (float a : {-1.f,1.f}) for (float b : {-1.f,1.f}) {
                const ImVec2 corner(x + a*8*u, y + b*8*u);
                dl->AddLine(corner, {corner.x - a*6*u, corner.y}, sky::white, 2*u);
                dl->AddLine(corner, {corner.x, corner.y - b*6*u}, sky::white, 2*u);
            }
            if (page.active_tab == 0 && live.width > 0) {
                char status[80];
                std::snprintf(status, sizeof status, "%d x %d   %.1f fps", live.width, live.height, live.fps);
                dl->AddRectFilled(box.Min, {l + 171*u, top + 25*u}, 0xb0221620);
                sky::text({l, top, l + 171*u, top + 25*u}, status, 14*u);
            }
        }
    }
    const float title_w = sky::text({l, title_y, r, title_y + 29*u}, shown.title.c_str(), 21*u, sky::white, 0);
    if (title_w + 16*u < width)
        dl->AddLine({l + title_w + 11*u, title_y + 15*u}, {r, title_y + 15*u}, 0x96ffffff);
    const float body_y = title_y + 35*u;
    const float desc_end = actions - 4*u;
    dl->PushClipRect({l, body_y}, {r, desc_end}, true);
    float text_y = body_y;
    for (const auto line : lines) {
        const auto* end = line.data() + line.size();
        dl->AddText(help_font, fs, {l, text_y + u}, IM_COL32(12,31,122,170), line.data(), end);
        dl->AddText(help_font, fs, {l, text_y}, sky::white, line.data(), end);
        text_y += line_h;
    }
    if (shown.restart) {
        const float y = text_y + 3*u;
        sky::restart({l + 8*u, y + 10*u}, 16*u, sky::yellow);
        sky::text({l + 21*u, y, r, y + 20*u}, tr("重启游戏后生效", "Requires a restart"), 15*u, sky::yellow, 0);
    }
    dl->PopClipRect();

    const ImRect save(l, actions, r, actions + 44 * u);
    const bool apply = hit("##save", save, true);
    if (focus_actions && inputs) {
        focus_widget(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        focus_actions = false;
    }
    const bool focused = ImGui::IsItemFocused();
    if (focused && inputs && any_dir_pressed(true)) {
        focus_last = true;
        ImGui::NavMoveRequestCancel();
    }
    const bool light = page.dirty || focused;
    if (focused) ImGui::SetNavCursorVisible(true);
    sky::band(save, light, ImGui::IsItemHovered());
    sky::key({l + 84*u, save.GetCenter().y}, 21*u, "ZR", true, light);
    sky::text({l + 111*u, save.Min.y, r - 10*u, save.Max.y}, tr("应用并保存", "Apply & Save"), 18*u, light ? sky::ink : sky::white, 0);
    if (inputs && (apply || pressed(ImGuiKey_GamepadR2) || pressed(ImGuiKey_S))) apply_now(host, page);
    const float mid = (l + r) * .5f;
    for (int i = 0; i < 2; ++i) {
        ImRect area(i ? mid : l, actions + 48*u, i ? r : mid, bottom);
        ImGui::BeginDisabled(!i && !page.dirty);
        const bool click = hit(i ? "##reset" : "##revert", area, true);
        const bool hi = ImGui::IsItemHovered() || ImGui::IsItemFocused();
        sky::text(area, i ? tr("恢复默认", "Defaults") : tr("放弃修改", "Revert"), 16*u,
                  hi ? sky::yellow : i || page.dirty ? sky::white : sky::pale);
        ImGui::EndDisabled();
        if (click && inputs) {
            if (i) dialog = Dialog::Defaults;
            else revert_to_saved(host, page);
        }
    }
    dl->AddLine({mid + 3*u, bottom - 24*u}, {mid - 3*u, bottom - 9*u}, sky::pale);
}

void Menu::footer(UiHost& host, gfx::Overlay* ov) {
    auto* dl = ImGui::GetWindowDrawList();
    const float x = origin.x, y = origin.y + height - 49*u, cy = y + 24.5f*u;
    dl->AddRectFilled({x, y}, {x + 1000*u, y + 49*u}, IM_COL32(48, 75, 184, 242));
    dl->AddLine({x, y}, {x + 1000*u, y}, 0x88ffffff);
    auto prompt = [&](const char* id, float a, float b, const char* key, const char* label, bool nav = false) {
        ImRect rect(x + a*u, y + u, x + b*u, y + 48*u);
        bool clicked = hit(id, rect, nav);
        const auto color = ImGui::IsItemHovered() || ImGui::IsItemFocused() ? sky::yellow : sky::white;
        const ImVec2 c(rect.Min.x + 14*u, cy);
        if (key) sky::key(c, 21*u, key);
        else if (a < 100) sky::globe(c, 20*u);
        else if (a < 290) sky::exit_icon(c, 20*u);
        else sky::dpad(c, 23*u, a > 550);
        rect.Min.x += 30*u;
        sky::text(rect, label, 15.8f*u, color, 0);
        return clicked;
    };
    dl->AddLine({x + 148*u, cy - 9*u}, {x + 148*u, cy + 9*u}, 0x77ffffff);
    if (prompt("##language", 30, 147, nullptr, tr("简体中文", "English"), true)) {
        chinese = !chinese;
        page.notice_until = 0;
        auto fps = host.settings().fps;
        fps.menu_lang = chinese ? "zh" : "en";
        set_fps_live(host, fps);
        focus_first = true;
    }
    if (prompt("##quit", 161, 290, nullptr, tr("退出游戏", "Quit game"), true)) dialog = Dialog::Quit;

    if (host.capturing()) {
        sky::text({x + 300*u, y, x + 970*u, y + 49*u}, tr("请按下要绑定的按键，按 Esc 取消", "Press a key to bind, Esc to cancel"), 17*u, sky::yellow);
        return;
    }
    if (page.notice_until > ImGui::GetTime())
        sky::text({x + 285*u, y, x + 795*u, y + 49*u}, page.notice.c_str(), 16*u, page.notice_warn ? sky::yellow : sky::white);
    else {
        prompt("##move", 491, 590, nullptr, tr("选择", "Select"));
        prompt("##step", 596, 694, nullptr, tr("调整", "Adjust"));
        if (page.active_tab != 2 && page.active_tab != 3 &&
            prompt("##preview", 698, 805, "Y", tr("预览", "Preview"))) preview = true;
    }
    if (prompt("##accept", 810, 910, "A", tr("确定", "Confirm")) && shown.id)
        ImGui::ActivateItemByID(shown.id);
    if (prompt("##close", 915, 995, "B", tr("返回", "Back")) && ov) {
        if (page.dirty) dialog = Dialog::Leave;
        else ov->request_hide();
    }
}

void Menu::confirm(UiHost& host, gfx::Overlay* ov, bool back) {
    if (dialog == Dialog::None) return;
    constexpr auto id = "##settings_confirmation";
    if (!ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);
    ImGui::SetNextWindowPos({origin.x + 500*u, origin.y + height/2}, ImGuiCond_Always, {.5f,.5f});
    ImGui::SetNextWindowSize({520*u, 0});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {24*u, 22*u});
    ImGui::PushStyleColor(ImGuiCol_Border, sky::pale);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(49, 75, 180, 255));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(49, 75, 180, 255));
    if (ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        // The cancel action is always first, including for a controller-opened dialog.
        const bool quit = dialog == Dialog::Quit;
        if (ImGui::IsWindowAppearing()) ImGui::SetNavCursorVisible(true);
        const bool leave = dialog == Dialog::Leave;
        ImGui::TextWrapped("%s", quit ? tr("退出游戏？上次存档之后的进度将会丢失。", "Quit the game? Progress since the last save will be lost.")
                                      : leave ? tr("保存修改后返回游戏？", "Save changes before returning to the game?")
                                              : tr("恢复全部默认设置？保存前仍可放弃修改。", "Restore defaults? You can revert before saving."));
        ImGui::Dummy({0, 11*u});
        const float width = (ImGui::GetContentRegionAvail().x - (leave ? 2 : 1)*ImGui::GetStyle().ItemSpacing.x) / (leave ? 3 : 2);
        const auto window = ImGui::GetCurrentWindow();
        const bool outside = !ImGui::IsWindowAppearing() && ImGui::IsMouseClicked(0) && !window->Rect().Contains(ImGui::GetIO().MouseClickedPos[0]);
        bool done = ImGui::Button(tr("取消", "Cancel"), {width, 36*u}) || back || outside;
        ImGui::SetItemDefaultFocus();
        if (leave) {
            ImGui::SameLine();
            if (ImGui::Button(tr("放弃修改", "Discard"), {width,36*u}) && !done) {
                revert_to_saved(host, page);
                if (ov) ov->request_hide();
                done = true;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(quit ? tr("确认退出", "Quit") : leave ? tr("保存并返回", "Save & Back") : tr("恢复默认", "Restore"), {width,36*u}) && !done) {
            if (quit) host.request_exit();
            else if (leave) {
                apply_now(host, page);
                if (ov) ov->request_hide();
            } else load_factory(host, page);
            done = true;
        }
        if (done) {
            dialog = Dialog::None;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar();
}

void Menu::preview_picture(UiHost& host, bool compare) {
    auto& pic = page.edit.extras.picture;
    auto& sharpness = page.edit.game3d.sharpness;
    struct Adjustment { const char* zh; const char* en; double* value; double lo, hi, step; };
    const Adjustment rows[] = {
        {"锐化强度", "Sharpness", &sharpness, 0, 1, .05},
        {"对比度", "Contrast", &pic.contrast, .5, 1.5, .02},
        {"饱和度", "Saturation", &pic.saturation, 0, 2, .05},
        {"黑位调整", "Black level", &pic.black, -.25, .25, .01},
        {"伽马亮度", "Gamma", &pic.gamma, .5, 2, .05},
    };
    auto* dl = ImGui::GetWindowDrawList();
    const float x = origin.x, y = origin.y + height - 49*u;
    dl->AddRectFilled({x,y}, {x + 1000*u,y + 49*u}, IM_COL32(17, 35, 91, 205));
    if (hit("##compare", {x + 26*u, y, x + 375*u, y + 49*u})) compare = true;
    sky::key({x + 46*u,y + 24*u}, 21*u, "X");
    sky::text({x + 64*u, y, x + 385*u, y + 49*u}, comparing ? tr("查看调整效果", "View changes") :
              tr("对比已保存画面", "Compare with saved"), 16*u, sky::white, 0);
    sky::dpad({x + 613*u, y + 24*u}, 23*u, false);
    sky::text({x + 630*u, y, x + 774*u, y + 49*u}, tr("切换项目", "Select"), 16*u, sky::white, 0);
    sky::dpad({x + 776*u, y + 24*u}, 23*u, true);
    sky::text({x + 793*u, y, x + 885*u, y + 49*u}, tr("调整", "Adjust"), 16*u, sky::white, 0);
    if (hit("##end_preview", {x + 875*u, y, x + 990*u, y + 49*u})) preview = false;
    sky::key({x + 906*u, y + 24*u}, 21*u, "B");
    sky::text({x + 924*u, y, x + 990*u, y + 49*u}, tr("返回", "Back"), 16*u, sky::white, 0);
    if (compare || (!preview && comparing)) {
        comparing = preview && !comparing;
        const Settings source = comparing ? host.settings() : page.edit;
        extras::set_picture_live(source.extras.picture);
        nvn::set_dlss_live(nullptr, nullptr, static_cast<float>(source.game3d.sharpness));
    }
    if (!preview || comparing) return;
    const int n = IM_ARRAYSIZE(rows);
    if (any_dir_pressed(true)) picture_row = (picture_row + n - 1) % n;
    if (any_dir_pressed(false)) picture_row = (picture_row + 1) % n;
    const auto& a = rows[picture_row];
    ImGui::SetCursorScreenPos({x + 200*u, y - 73*u});
    ImGui::BeginChild("##preview_row", {600*u, 57*u}, 0, ImGuiWindowFlags_NoScrollbar);
    if (card_slider_f("slider", a.zh, a.en, "", "", a.value, a.lo, a.hi, a.step, "%.2f")) {
        if (a.value == &sharpness) nvn::set_dlss_live(nullptr, nullptr, static_cast<float>(sharpness));
        else extras::set_picture_live(pic);
        mark(page);
    }
    ImGui::EndChild();
}


void Menu::content(UiHost& host, gfx::Overlay* ov, bool opened) {
    if (!page.loaded) {
        // Start at the first picture control on the Graphics tab.
        page.edit = host.settings();
        chinese = page.edit.fps.menu_lang != "en";
        refresh_out_text(page);
        page.loaded = true;
    }
    const bool capture = host.capturing() || page.rebind >= 0 || page.fps_capture;
    poll_capture(host, page);
    // Captured keys must never double as menu commands.
    const bool inputs = !capture && dialog == Dialog::None;
    const uint64_t pad = ov ? ov->take_menu_buttons() : 0;
    const bool toggle = ov && ov->take_menu_close();
    const bool back = toggle || (!opened && !capture && (pressed(ImGuiKey_Escape) || pressed(ImGuiKey_GamepadFaceRight)));
    const bool zoom = inputs && (pressed(ImGuiKey_Y) || (pad & hid::btn(hid::kBtnY)));
    if (zoom && page.active_tab != 2 && page.active_tab != 3 && !preview) preview = true;
    else if (preview && (back || zoom || pressed(ImGuiKey_Enter) || pressed(ImGuiKey_GamepadFaceDown))) {
        preview = false;
        if (comparing) {
            comparing = false;
            extras::set_picture_live(page.edit.extras.picture);
            nvn::set_dlss_live(nullptr, nullptr, static_cast<float>(page.edit.game3d.sharpness));
        }
    } else if (back && inputs && ov) {
        if (page.dirty) dialog = Dialog::Leave;
        else ov->request_hide();
    }
    if (preview) {
        restore_focus = shown.id;
        if (chosen_pattern() != extras::HdrPattern::None) extras::set_hdr_pattern(chosen_pattern(), static_cast<float>(page.edit.extras.hdr.peak_nits));
        preview_picture(host, pressed(ImGuiKey_X) || (pad & hid::btn(hid::kBtnX)));
        if (ov) ov->defer_menu_close(preview || page.dirty);
        return;
    }
    auto* bg = ImGui::GetBackgroundDrawList();
    const auto display = ImGui::GetIO().DisplaySize;
    const bool pattern = extras::hdr_pattern().kind != extras::HdrPattern::None;
    if (!pattern) {
        bg->AddRectFilledMultiColor({0,0}, display, IM_COL32(68,100,220,232), IM_COL32(85,112,229,232),
                                   IM_COL32(101,132,242,230), IM_COL32(85,112,229,229));
        bg->AddRectFilledMultiColor({origin.x + 600*u,origin.y}, {origin.x + 1000*u, origin.y + height},
                                    0x00b04029, 0x42b04029, 0x54b04029, 0x00b04029);
    } else {
        bg->AddRectFilled({origin.x + 648*u, origin.y + 69*u}, {origin.x + 1000*u, origin.y + height - 49*u}, 0xdaab482c);
    }
    const auto live = host.status();
    tabs(inputs);
    switch (page.active_tab) {
        case 0: tab_display(live, page); break;
        case 1: tab_graphics(page); break;
        case 2: tab_audio(page); break;
        case 3: tab_controls(host, live, page); break;
        default: tab_overlay(host, live, page); break;
    }
    side(host, ov, live, inputs);
    footer(host, ov);
    confirm(host, ov, back && !inputs);
    if (request_preview) {
        preview = true;
        request_preview = false;
    }
    if (ov) ov->defer_menu_close(page.dirty || preview || dialog != Dialog::None);
}

void Menu::draw(UiHost& host, gfx::Overlay* ov) {
    const int frame = ImGui::GetFrameCount();
    const bool opened = frame != last_frame + 1;
    last_frame = frame;
    if (opened) {
        last_id = drag_id = 0;
        focus_first = true;
        focus_actions = focus_last = false;
    }
    if (ov) fonts.load();
    else fonts.normal = fonts.italic = ImGui::GetFont();
    const ImVec2 display = ov ? ImGui::GetIO().DisplaySize : ImGui::GetContentRegionAvail();
    if (display.x < 96 || display.y < 80) return;
    height = display.y;
    u = std::min(display.x / 1000.f, height / 562.5f);
    origin = ov ? ImVec2((display.x - 1000*u)*.5f, 0) : ImGui::GetCursorScreenPos();
    ImGui::PushFont(fonts.normal, std::max(1.f, std::round(18*u)) / ImGui::GetStyle().FontScaleDpi);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0,0});
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6*u);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {6 * u, 4 * u});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {6*u, 4*u});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0,0,0,0));
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0,0,0,0));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, IM_COL32(0,0,0,0));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, IM_COL32(182, 212, 255, 152));
    ImGui::PushStyleColor(ImGuiCol_Header, IM_COL32(47, 72, 177, 222));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(74, 119, 217, 255));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, IM_COL32(49, 96, 188, 255));
    ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(43, 65, 168, 231));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(74, 119, 217, 255));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, sky::yellow);
    if (ov) {
        ImGui::SetNextWindowPos(origin);
        ImGui::SetNextWindowSize({1000*u, height});
        if (opened) ImGui::SetNextWindowFocus();
        ImGui::Begin("##xc2_settings_modal", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    }
    content(host, ov, opened);
    if (ov) ImGui::End();
    ImGui::PopStyleColor(10);
    ImGui::PopStyleVar(4);
    ImGui::PopFont();
}

}  // namespace

void draw_settings_page(UiHost& host) {
    static Menu menu;
    menu.draw(host, nullptr);
}

std::function<void()> make_settings_menu(UiHost& host, gfx::Overlay& ov) {
    return [&host, &ov, menu = Menu{}]() mutable { menu.draw(host, &ov); };
}

}  // namespace nxrt::play
