// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "nxrt/config.h"
#include "nxrt/game.h"
#include "nxrt/input.h"
#include "nxrt/input_source.h"
#include "nxrt/platform.h"
#include "nxrt/play.h"
#include "pad_map.h"
#include "play_events.h"
#include "xc2_press_posix.h"
#include <algorithm>
#include <cmath>
#include <iterator>
#include <memory>

namespace xc2::play_posix {
inline constexpr const char* kXc2SettingsText = R"INI(
[meta]
defaults_rev = 13

[bindings.all]
# movement: WASD and the arrow keys
W = move_forward
S = move_back
A = move_left
D = move_right
Up = move_forward
Down = move_back
Left = move_left
Right = move_right
# camera by keyboard; the mouse drives the stick separately (see LiveInput)
I = look_up
K = look_down
J = look_left
L = look_right
# attack / confirm (A): E, and the left mouse button the way a PC port does it
E = btn_a
Mouse1 = btn_a
Return = btn_a
# jump / cancel (B)
Space = btn_b
Backspace = btn_b
Escape = btn_b
# lock-on (R): right click. SDL numbers the buttons 1 left, 2 middle, 3 right, so Mouse3 is the right one.
Mouse3 = btn_r
# the face buttons on the number row; Q/R page the arts palette (ZL/ZR)
1 = btn_y
2 = btn_a
3 = btn_b
4 = btn_x
Q = btn_zl
R = btn_zr
# the shoulders
F = btn_l
G = btn_r
# menu (Tab), map / minus (V); Esc stays cancel (B), which is what people expect. M carries the left-stick click.
Tab = btn_plus
V = btn_minus
M = btn_lstick
# the wheel scrolls up/down; Z/C drive d-pad left/right (blade switch, party commands, menus)
WheelUp = dpad_up
WheelDown = dpad_down
Z = dpad_left
C = dpad_right
# stick clicks (the left one sits on M, see above)
Left Ctrl = btn_rstick

[mouse]
# The mouse drives the camera and its buttons are bound above, so it must not also act as a menu pointer: with
# menu_cursor on, the game's touch path takes the left click before the binding sees it, and Mouse1 = btn_a does
# nothing (issue #69). Set it back to 1 to use the mouse as a pointer in menus.
menu_cursor = 0

[display]
# 16x anisotropic filtering keeps angled ground/distant textures sharp at negligible GPU cost (issue #79).
anisotropy = 16
)INI";

// The `all` layer, not `play`: play mode takes the engine's context from the game table's frame callback, and XC2
// declares no frame-step site, so the context never leaves `menu` - a `play` binding would never apply.
//
// controls.ini files written before those bindings existed carry empty [bindings.*] sections, and an empty section
// means "this file is the whole truth", so the factory text above never reaches them. The additions are what play
// mode appends to such a file (defaults_rev 3 -> 4), keeping the old one as .bak.
inline constexpr nxrt::play::GameDefaultAddition kXc2Additions[] = {
    {7, nxrt::play::Ctx::All, "W", nxrt::play::Act::MoveForward},
    {7, nxrt::play::Ctx::All, "S", nxrt::play::Act::MoveBack},
    {7, nxrt::play::Ctx::All, "A", nxrt::play::Act::MoveLeft},
    {7, nxrt::play::Ctx::All, "D", nxrt::play::Act::MoveRight},
    {7, nxrt::play::Ctx::All, "Up", nxrt::play::Act::MoveForward},
    {7, nxrt::play::Ctx::All, "Down", nxrt::play::Act::MoveBack},
    {7, nxrt::play::Ctx::All, "Left", nxrt::play::Act::MoveLeft},
    {7, nxrt::play::Ctx::All, "Right", nxrt::play::Act::MoveRight},
    {7, nxrt::play::Ctx::All, "I", nxrt::play::Act::LookUp},
    {7, nxrt::play::Ctx::All, "K", nxrt::play::Act::LookDown},
    {7, nxrt::play::Ctx::All, "J", nxrt::play::Act::LookLeft},
    {7, nxrt::play::Ctx::All, "L", nxrt::play::Act::LookRight},
    {7, nxrt::play::Ctx::All, "E", nxrt::play::Act::BtnA},
    {7, nxrt::play::Ctx::All, "Mouse1", nxrt::play::Act::BtnA},
    {7, nxrt::play::Ctx::All, "Return", nxrt::play::Act::BtnA},
    {7, nxrt::play::Ctx::All, "Space", nxrt::play::Act::BtnB},
    {7, nxrt::play::Ctx::All, "Backspace", nxrt::play::Act::BtnB},
    {7, nxrt::play::Ctx::All, "Escape", nxrt::play::Act::BtnB},
    {7, nxrt::play::Ctx::All, "Mouse3", nxrt::play::Act::BtnR},
    {11, nxrt::play::Ctx::All, "M", nxrt::play::Act::BtnLStick},
    {10, nxrt::play::Ctx::All, "WheelUp", nxrt::play::Act::DpadUp},
    {10, nxrt::play::Ctx::All, "WheelDown", nxrt::play::Act::DpadDown},
    {13, nxrt::play::Ctx::All, "Z", nxrt::play::Act::DpadLeft},
    {13, nxrt::play::Ctx::All, "C", nxrt::play::Act::DpadRight},
    {13, nxrt::play::Ctx::All, "V", nxrt::play::Act::BtnMinus},
    {9, nxrt::play::Ctx::All, "1", nxrt::play::Act::BtnY},
    {9, nxrt::play::Ctx::All, "2", nxrt::play::Act::BtnA},
    {9, nxrt::play::Ctx::All, "3", nxrt::play::Act::BtnB},
    {9, nxrt::play::Ctx::All, "4", nxrt::play::Act::BtnX},
    {7, nxrt::play::Ctx::All, "Q", nxrt::play::Act::BtnZL},
    {7, nxrt::play::Ctx::All, "R", nxrt::play::Act::BtnZR},
    {7, nxrt::play::Ctx::All, "F", nxrt::play::Act::BtnL},
    {7, nxrt::play::Ctx::All, "G", nxrt::play::Act::BtnR},
    {7, nxrt::play::Ctx::All, "Tab", nxrt::play::Act::BtnPlus},
    {7, nxrt::play::Ctx::All, "M", nxrt::play::Act::BtnMinus},
    {8, nxrt::play::Ctx::All, "V", nxrt::play::Act::BtnLStick},
    {7, nxrt::play::Ctx::All, "Left Ctrl", nxrt::play::Act::BtnRStick},
};

// Readable names for the slots the F1 rebind page lists. The settings-file key stays act_info(a).name ("btn_a"); these
// are only what the page shows, so "1 = Y" reads as "Y" and "Mouse3 = R" as "锁定 (R)".
inline constexpr nxrt::play::GameActLabel kXc2Labels[] = {
    {nxrt::play::Act::MoveForward, "前进", "移动", "Forward"},
    {nxrt::play::Act::MoveBack, "后退", "移动", "Back"},
    {nxrt::play::Act::MoveLeft, "左移", "移动", "Move left"},
    {nxrt::play::Act::MoveRight, "右移", "移动", "Move right"},
    {nxrt::play::Act::LookUp, "视角上", "视角", "Look up"},
    {nxrt::play::Act::LookDown, "视角下", "视角", "Look down"},
    {nxrt::play::Act::LookLeft, "视角左", "视角", "Look left"},
    {nxrt::play::Act::LookRight, "视角右", "视角", "Look right"},
    {nxrt::play::Act::BtnA, "确认 / 攻击 (A)", "按键", "Confirm / Attack (A)"},
    {nxrt::play::Act::BtnB, "取消 / 跳跃 (B)", "按键", "Back / Jump (B)"},
    {nxrt::play::Act::BtnX, "X", "按键"},
    {nxrt::play::Act::BtnY, "Y", "按键"},
    {nxrt::play::Act::BtnL, "L", "按键"},
    {nxrt::play::Act::BtnR, "锁定 (R)", "按键", "Lock on (R)"},
    {nxrt::play::Act::BtnZL, "ZL (技能盘翻页)", "按键", "Previous (ZL)"},
    {nxrt::play::Act::BtnZR, "ZR (技能盘翻页)", "按键", "Next (ZR)"},
    {nxrt::play::Act::BtnPlus, "菜单 (+)", "按键", "Menu (+)"},
    {nxrt::play::Act::BtnMinus, "地图 (-)", "按键", "Map (-)"},
    {nxrt::play::Act::BtnLStick, "左摇杆按下", "按键", "Left stick"},
    {nxrt::play::Act::BtnRStick, "右摇杆按下", "按键", "Right stick"},
    {nxrt::play::Act::DpadUp, "十字键 上", "按键", "D-pad up"},
    {nxrt::play::Act::DpadDown, "十字键 下", "按键", "D-pad down"},
    {nxrt::play::Act::DpadLeft, "十字键 左", "按键", "D-pad left"},
    {nxrt::play::Act::DpadRight, "十字键 右", "按键", "D-pad right"},
};

inline const nxrt::play::GameVocabulary& xc2_vocabulary() {
    static const nxrt::play::GameVocabulary v = [] {
        nxrt::play::GameVocabulary g;
        g.labels = kXc2Labels;
        g.label_count = static_cast<unsigned>(sizeof kXc2Labels / sizeof kXc2Labels[0]);
        return g;
    }();
    return v;
}
// Settings a later revision changed, for a controls.ini that still holds the old factory value: the mouse pointer
// (rev 12) was on by default until the keyboard/mouse scheme made it take the left click.
inline constexpr nxrt::play::GameDefaultChange kXc2Changes[] = {
    {12, "mouse", "menu_cursor", "1", "0"},
    {13, "display", "anisotropy", "0", "16"},
};

inline const nxrt::play::GameDefaults& xc2_play_defaults() {
    static const nxrt::play::GameDefaults d = [] {
        nxrt::play::GameDefaults g;
        g.settings_text = kXc2SettingsText;
        g.defaults_rev = 13;
        g.additions = kXc2Additions;
        g.addition_count = static_cast<unsigned>(sizeof kXc2Additions / sizeof kXc2Additions[0]);
        g.vocabulary = &xc2_vocabulary();
        g.changes = kXc2Changes;
        g.change_count = static_cast<unsigned>(sizeof kXc2Changes / sizeof kXc2Changes[0]);
        return g;
    }();
    return d;
}

// Call after registering the XC2 game profile and before opening the window.
inline bool load() {
    static const nxrt::game::Info profile = [] {
        auto info = nxrt::game::info();
        info.play_defaults = &xc2_play_defaults();
        return info;
    }();
    nxrt::game::set_current(&profile);
    return nxrt::play::load();
}

// SDL handles belong to the window thread. HID's sampler and direct SDK
// readers copy a coherent snapshot via ManualInputSource::poll.
class LiveInput final : public nxrt::hid::ManualInputSource {
public:
    explicit LiveInput(const char* spec = nullptr, bool live_enabled = true) : script_(spec), live_enabled_(live_enabled) {}
    void stop() { script_.stop(); }

    void update(const nxrt::play::Settings& settings,
                bool focused = !nxrt::platform::has_window() || nxrt::platform::focused()) {
        using namespace nxrt;
        const bool window = platform::has_window();
        const bool blocked = play::overlay_blocks_game();
        const bool camera = live_enabled_ && focused && !blocked && mouse_enabled_ && settings.mouse.camera_capture;
        if (window && platform::relative_mouse() != camera) {
            platform::set_relative_mouse(camera);
            input::mouse_delta_take();
        }
        play::set_external_mouse_capture(camera);
        const auto delta = input::mouse_delta_take();
        hid::NpadInput pad;
        if (live_enabled_) pad = read_pads(settings.pad);
        if (live_enabled_ && focused && !blocked) {
            uint64_t keys = 0;
            float lx = 0, ly = 0, rx = 0, ry = 0;
            play::binding_output(FrameLimiter::now_ns(), &keys, &lx, &ly, &rx, &ry);
            pad.buttons |= keys;
            // Keep a short tail so a 60 Hz guest can observe mouse input sampled between frames.
            mouse_x_ = camera ? 0.55 * mouse_x_ + delta.dx : 0.0;
            mouse_y_ = camera ? 0.55 * mouse_y_ + delta.dy : 0.0;
            const double scale = std::max(1.0, settings.mouse.stick_scale);
            auto apply = [](int& axis, double input) {
                const int value = static_cast<int>(std::lround(32767 * std::clamp(input, -1.0, 1.0)));
                if (value) axis = value;
            };
            apply(pad.left.x, lx);
            apply(pad.left.y, ly);
            apply(pad.right.x, rx + mouse_x_ / scale);
            apply(pad.right.y, ry + (invert_mouse_ ? mouse_y_ : -mouse_y_) / scale);
        } else {
            mouse_x_ = mouse_y_ = 0;
        }
        script_.merge(pad);
        const auto mask = play::note_external_pad(pad.buttons, pad.left.x, pad.left.y, pad.right.x, pad.right.y);
        if (blocked || play::overlay_blocks_game()) pad = {};
        pad.buttons &= ~mask;
        pad.connected = true;
        hid::InputSnapshot snap{};
        snap.npad[0] = pad;
        pad.style = hid::NpadStyle::Handheld;
        snap.npad[hid::kNpadSlotHandheld] = pad;
        set(snap);
    }

private:
    static nxrt::hid::NpadInput read_pads(const nxrt::play::PadSettings& settings) {
        using namespace nxrt;
        input::GamepadInfo list[hid::kNpadPlayers];
        const size_t count = input::gamepad_list(list, hid::kNpadPlayers);
        // Merge all pads: a silent virtual controller can enumerate before the physical pad.
        platform::GamepadRaw merged;
        uint64_t buttons = 0;
        for (size_t i = 0; i < count; ++i) {
            platform::GamepadRaw raw;
            if (!platform::gamepad_poll(list[i].id, &raw)) continue;
            if (!raw.buttons && raw.raw_buttons) {
                // HID button order differs from SDL for the shoulders, Start, Back and stick clicks.
                constexpr int sdl_bits[] = {0, 1, 2, 3, 9, 10, 4, 6, 7, 8, 5, 11, 12, 13, 14};
                for (unsigned bit = 0; bit < std::size(sdl_bits); ++bit)
                    if (raw.raw_buttons & (1u << bit)) raw.buttons |= 1u << sdl_bits[bit];
            }
            hid::NpadInput mapped;
            play::map_pad(raw, settings, &mapped);
            buttons |= mapped.buttons;
            for (size_t axis = 0; axis < 4; ++axis)
                if (std::abs(raw.axes[axis]) > std::abs(merged.axes[axis])) merged.axes[axis] = raw.axes[axis];
        }
        play::publish_raw_left_stick(merged.axes[0] / 32768.f, -merged.axes[1] / 32768.f);
        play::publish_raw_right_stick(merged.axes[2] / 32768.f, -merged.axes[3] / 32768.f);
        if (count) {
            const int centers[] = {settings.ls_center_x, -settings.ls_center_y, settings.rs_center_x, -settings.rs_center_y};
            for (size_t i = 0; i < 4; ++i)
                merged.axes[i] = static_cast<int16_t>(std::clamp(merged.axes[i] - centers[i], -32768, 32767));
        }
        hid::NpadInput result;
        play::map_pad(merged, settings, &result);
        result.right = play::adjust_look_stick(result.right, settings);
        result.buttons = buttons;
        return result;
    }

    ScriptedInput script_;
    const bool live_enabled_;
    double mouse_x_ = 0, mouse_y_ = 0;
    const bool mouse_enabled_ = nxrt::config_get_bool("xc2", "mouse_capture", true);
    const bool invert_mouse_ = nxrt::config_get_bool("xc2", "mouse_invert_y", false);
};

// Keep the session inside the lifetime of its renderer and device.
class Session {
public:
    Session() = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    ~Session() { stop(); }

    bool start(nxrt::gfx::Device& device, nxrt::gfx::Renderer& renderer) {
        const char* no_input = std::getenv("XC2_NO_INPUT");
        return start(device, renderer, std::getenv("XC2_PRESS"), !(no_input && std::string_view(no_input) == "1"));
    }

    bool start(nxrt::gfx::Device& device, nxrt::gfx::Renderer& renderer, const char* spec, bool live_enabled = true) {
        if (input_) return true;
        nxrt::play::StartOptions options;
        options.device = &device;
        options.renderer = &renderer;
        options.window = nxrt::platform::has_window();
        options.external_frame_boundary = true;
        if (!nxrt::play::start(options)) return false;
        // SDL sends physical key and mouse events directly to the overlay, outside LiveInput.
        // Disable device-generated events during a script-only run. SDL_PushEvent still queues scripted F1.
        if (!live_enabled) {
            for (auto event : {SDL_EVENT_KEY_DOWN, SDL_EVENT_KEY_UP, SDL_EVENT_TEXT_INPUT, SDL_EVENT_MOUSE_MOTION,
                               SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_EVENT_MOUSE_BUTTON_UP, SDL_EVENT_MOUSE_WHEEL}) {
                if (SDL_EventEnabled(event)) {
                    disabled_events_.push_back(event);
                    SDL_SetEventEnabled(event, false);
                }
            }
        }
        input_ = std::make_shared<LiveInput>(spec, live_enabled);
        nxrt::hid::set_input_source(input_);
        nxrt::play::set_external_input_update([input = input_](const auto& settings) { input->update(settings); });
        return true;
    }

    // The SDL thread may also reach pump() from blocked waits or the busy SVC hook.
    static void pump() { nxrt::play::pump_external_input(); }
    static void frame_boundary_tick() { nxrt::play::frame_boundary_tick(); }

    void stop() {
        if (!input_) return;
        input_->stop();
        if (nxrt::hid::input_source() == input_) nxrt::hid::set_input_source(nullptr);
        nxrt::play::set_external_mouse_capture(false);
        nxrt::play::stop();
        input_.reset();
        for (auto event : disabled_events_) SDL_SetEventEnabled(event, true);
        disabled_events_.clear();
    }

private:
    std::shared_ptr<LiveInput> input_;
    std::vector<SDL_EventType> disabled_events_;
};
}  // namespace xc2::play_posix
