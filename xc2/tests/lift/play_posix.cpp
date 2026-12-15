// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/xc2_play_posix.h"
#include "nxrt/abi.h"
#include "nxrt/controller.h"
#include <unistd.h>
#include "nxrt/dispatch.h"
#include "play_language.h"
#include "../../../third_party/fefw-recomp/runtime/src/services/hid_shm.h"
#include <SDL3/SDL.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

using namespace nxrt;
namespace {
using xc2::play_posix::Session;
using namespace std::chrono_literals;
using services::hidshm::NpadCommonState;

int fail(const char* message) {
    std::fprintf(stderr, "%s\n", message);
    return 1;
}

struct ControlsDir {
    std::filesystem::path path;
    ~ControlsDir() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};

bool settings_roundtrip(const std::string& path) {
    play::Settings factory, saved;
    std::string error;
    if (!play::load_settings(path, &factory, &error) ||
        factory.defaults_rev != 13 || factory.mouse.menu_cursor || factory.display.anisotropy != 16) return false;
    factory.mouse.stick_scale = 23.0;
    return play::save_settings(path, factory, &error) && play::load_settings(path, &saved, &error) &&
           saved.mouse.stick_scale == 23 && play::format_settings(saved) == play::format_settings(factory);
}

bool language_roundtrip(const std::string& path) {
    using Lang = services::Language;
    using Choices = play::GameLanguageChoices;
    unsetenv("NXRT_SYSTEM_LANGUAGE");
    unsetenv("NXRT_TITLE_SUPPORTED_LANGUAGES");
    config_set("title", "supported_languages", "BritishEnglish,Chinese,SimplifiedChinese,Taiwanese,Japanese");
    config_set("system", "language", "Auto");
    services::profile_reload();
    const auto& title = services::profile();
    const Choices choices(title, "");
    // Only one Simplified Chinese row, plus Traditional via the legacy Taiwanese code.
    if (title.language_override || choices.count != 5 || choices.selected ||
        Choices(title, "zh-CN").selected != 1 || Choices(title, "TraditionalChinese").selected != 2 ||
        Choices(title, "en-US").selected != 4) return false;
    play::Settings settings;
    std::string error;
    if (!play::load_settings(path, &settings, &error)) return false;
    settings.fps.menu_lang = "en";
    settings.fastboot.language = choices.keys[1];
    if (!play::save_settings(path, settings, &error) || !play::load_settings(path, &settings, &error) ||
        settings.fastboot.language != "SimplifiedChinese" || settings.fps.menu_lang != "en") return false;
    services::profile_reload();
    if (title.language != Lang::SimplifiedChinese) return false;
    config_set("system", "language", "Japanese");
    services::profile_reload();
    if (!title.language_override || title.language != Lang::Japanese ||
        Choices(title, settings.fastboot.language).selected != 3) return false;
    settings.fastboot.language = choices.keys[0];
    config_set("system", "language", "auto");
    if (!play::save_settings(path, settings, &error) || !play::load_settings(path, &settings, &error) ||
        !settings.fastboot.language.empty()) return false;
    const std::string commented = path + ".commented";
    std::ofstream(commented) << "\xEF\xBB\xBF[ tweaks ] ; retained\nlanguage = auto # retained\n";
    settings.fastboot.language = choices.keys[2];
    if (!play::save_settings(commented, settings, &error)) return false;
    config_set("play", "controls", commented.c_str());
    services::profile_reload();
    if (title.language_override || title.language != Lang::Taiwanese) return false;
    config_set("play", "controls", path.c_str());
    services::profile_reload();
    return !title.language_override && Choices(title, "").selected == 0;
}

bool face_layouts(const std::string& path) {
    play::Settings original;
    std::string error;
    if (!play::load_settings(path, &original, &error) || original.pad.label_abxy ||
        original.pad.swap_ab || original.pad.swap_xy) return false;
    // South, East, West, North. SDL may report a virtual Xbox pad even on a Switch-layout handheld.
    for (bool labels : {false, true}) for (bool ab : {false, true}) for (bool xy : {false, true}) {
        auto settings = original;
        settings.pad.label_abxy = labels;
        settings.pad.swap_ab = ab;
        settings.pad.swap_xy = xy;
        play::Settings saved;
        if (!play::save_settings(path, settings, &error) || !play::load_settings(path, &saved, &error) ||
            saved.pad.label_abxy != labels || saved.pad.swap_ab != ab || saved.pad.swap_xy != xy) return false;
        for (bool nintendo : {false, true}) for (int pos = 0; pos < 4; ++pos) {
            platform::GamepadRaw raw{};
            raw.buttons = 1u << pos;
            raw.face_label[pos] = nintendo ? (pos ^ 1) : pos;
            const int base = (labels && !nintendo) ? pos : (pos ^ 1);
            const int expected = base ^ (pos < 2 ? ab : xy);
            hid::NpadInput mapped{};
            play::map_pad(raw, saved.pad, &mapped);
            if (mapped.buttons != (1ull << expected)) return false;
            if (!nintendo && play::pad_default_buttons(static_cast<play::PadSrc>(pos), labels, ab, xy) != mapped.buttons)
                return false;
        }
        settings.pad.remap[0] = hid::btn(hid::kBtnX);
        platform::GamepadRaw raw{};
        raw.buttons = 1u | (1u << SDL_GAMEPAD_BUTTON_START) | (1u << SDL_GAMEPAD_BUTTON_BACK);
        hid::NpadInput mapped{};
        play::map_pad(raw, settings.pad, &mapped);
        if (mapped.buttons != (hid::btn(hid::kBtnX) | hid::btn(hid::kBtnPlus) | hid::btn(hid::kBtnMinus))) return false;
    }
    return play::save_settings(path, original, &error);
}

bool key(SDL_Scancode sc, bool down) {
    SDL_Event ev{};
    ev.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    ev.key.scancode = sc;
    ev.key.down = down;
    ev.key.key = SDL_GetKeyFromScancode(sc, SDL_KMOD_NONE, false);
    return SDL_PushEvent(&ev);
}

void pump() {
    SDL_Delay(10);  // the guest's blocked-wait event pump samples at most once every 8 ms
    Session::pump();
}

bool read_pad(NpadCommonState& state, uint32_t player = 0) {
    auto read = hle_lookup("_ZN2nn3hid6detail13GetNpadStatesEPiPNS0_16NpadFullKeyStateEiRKj");
    if (!read) return false;
    uint32_t count = 0;
    Ctx ctx{};
    ctx.x[0] = reinterpret_cast<uint64_t>(&count);
    ctx.x[1] = reinterpret_cast<uint64_t>(&state);
    ctx.x[2] = 1;
    ctx.x[3] = reinterpret_cast<uint64_t>(&player);
    read(&ctx);
    return !ctx.x[0] && count == 1 && state.attributes;
}

bool parser_cases() {
    using xc2::play_posix::press::parse;
    const auto edges = parse(" , quit#90;\n ls@.25+.5\tF1#60;  a#0 ");
    if (edges.size() != 6 || edges[0].at != 0s || edges[0].control->button != hid::btn(hid::kBtnA) ||
        !edges[1].release || edges[1].id != edges[0].id || edges[1].at != 120ms ||
        edges[2].control->button != hid::btn(hid::kBtnStickL) || edges[2].at != 250ms ||
        !edges[3].release || edges[3].at != 750ms || edges[3].id != edges[2].id ||
        edges[4].control->event != SDL_EVENT_KEY_DOWN || edges[4].at != 1s ||
        edges[5].control->event != SDL_EVENT_QUIT || edges[5].at != 1500ms) return false;

    // The first sixteen tokens are in HID bit order, followed by the short aliases.
    const auto buttons = parse("A@0 B@0 X@0 Y@0 LsTiCk@0 Rstick@0 L@0 R@0 ZL@0 ZR@0 PLUS@0 MINUS@0 "
                               "DPL@0 DPU@0 DPR@0 DPD@0 ls@0 rS@0");
    if (buttons.size() != 36) return false;
    for (unsigned i = 0; i < 18; ++i) {
        const auto mask = i < 16 ? 1ull << i : hid::btn(i == 16 ? hid::kBtnStickL : hid::kBtnStickR);
        if (buttons[i].release || buttons[i].control->button != mask ||
            !buttons[i + 18].release || buttons[i + 18].id != buttons[i].id) return false;
    }

    const auto sticks = parse("LSU@0 LSD@0 LSL@0 LSR@0 rsu@0 rsd@0 rsl@0 rsr@0");
    if (sticks.size() != 16) return false;
    constexpr hid::StickValue directions[] = {{0, 32767}, {0, -32767}, {-32767, 0}, {32767, 0}};
    for (unsigned i = 0; i < 8; ++i) {
        const auto& c = *sticks[i].control;
        const auto axis = i < 4 ? c.left : c.right;
        const auto other = i < 4 ? c.right : c.left;
        if (axis.x != directions[i % 4].x || axis.y != directions[i % 4].y || other.x || other.y) return false;
    }
    return parse("x unknown@0 A@ A@oops B#-1 B@1xx F1@nan quit@inf LS@1e999 "
                 "LS@1e80 LS@0+NAN A@0+ B@@2 B@0+-1 B@0+.2x X@1+2+3").empty();
}

template<class Predicate>
bool wait_for(Predicate ready) {
    const auto until = std::chrono::steady_clock::now() + 2s;
    do {
        pump();
        if (ready()) return true;
    } while (std::chrono::steady_clock::now() < until);
    return false;
}

bool both_pads(uint64_t buttons, int ly = 0, int rx = 0) {
    for (uint32_t slot : {0u, hid::kNpadHandheld}) {
        NpadCommonState state{};
        if (!read_pad(state, slot) || state.buttons != (buttons | hid::stick_buttons({0, ly}, {rx, 0})) ||
            state.lx || state.ly != ly || state.rx != rx || state.ry) return false;
    }
    return true;
}

bool unfocused_press() {
    // The offscreen renderer has no window. Supply the focus state that the window thread would sample.
    xc2::play_posix::LiveInput input("Y@0+.25,LSU@0+.25,RSR@0+.25", true);
    play::Settings settings;
    auto matches = [&](int value) {
        input.update(settings, false);
        const auto snap = input.get();
        for (auto slot : {0u, hid::kNpadSlotHandheld}) {
            const auto& pad = snap.npad[slot];
            if (!pad.connected || pad.style != (slot ? hid::NpadStyle::Handheld : hid::NpadStyle::FullKey) ||
                pad.buttons != (value ? hid::btn(hid::kBtnY) : 0) || pad.left.x || pad.left.y != value ||
                pad.right.x != value || pad.right.y) return false;
        }
        return true;
    };
    return wait_for([&] { return matches(32767); }) && wait_for([&] { return matches(0); });
}

bool draw_overlay(gfx::Renderer& renderer) {
    // The green rectangle uses ImGui's white atlas texel. Read it back from
    // the Vulkan attachment to check dynamic rendering, font upload and submit.
    play::set_hud_callback([](const gfx::HudCanvas& canvas) {
        canvas.rect_filled(2, 2, 32, 32, 0x00ff00ff);
    });
    gfx::FrameInfo frame;
    if (!renderer.begin_frame(&frame)) return false;
    // The overlay loads the scene color. Start with black on the fresh offscreen image.
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = frame.view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.clearValue.color = {{0.f, 0.f, 0.f, 1.f}};
    VkRenderingInfo scene{VK_STRUCTURE_TYPE_RENDERING_INFO};
    scene.renderArea.extent = frame.extent;
    scene.layerCount = 1;
    scene.colorAttachmentCount = 1;
    scene.pColorAttachments = &color;
    vkCmdBeginRendering(frame.cmd, &scene);
    vkCmdEndRendering(frame.cmd);
    std::vector<uint8_t> pixels;
    uint32_t w = 0, h = 0;
    renderer.capture_next_frame(&pixels, &w, &h);
    renderer.end_frame();
    if (w < 32 || h < 32 || pixels.size() != size_t(w) * h * 4) return false;
    const auto* pixel = &pixels[(16 * w + 16) * 4];
    return pixel[0] < 4 && pixel[1] > 250 && pixel[2] < 4;
}

int exercise_script(gfx::Device& device, gfx::Renderer& renderer, SDL_Joystick* joystick) {
    Session session;
    const bool key_was_enabled = SDL_EventEnabled(SDL_EVENT_KEY_DOWN);
    const bool mouse_was_enabled = SDL_EventEnabled(SDL_EVENT_MOUSE_BUTTON_DOWN);
    if (!session.start(device, renderer, "MINUS@0+60 PLUS@0+60 QUIT@.4", false)) return fail("script start failed");
    if (SDL_EventEnabled(SDL_EVENT_KEY_DOWN) || SDL_EventEnabled(SDL_EVENT_MOUSE_BUTTON_DOWN))
        return fail("live SDL events can still reach the overlay");
    if (!wait_for([] { return play::overlay_blocks_game() && both_pads(0); }))
        return fail("scripted pad chord did not reach the overlay");
    const auto before_stop = std::chrono::steady_clock::now();
    session.stop();
    if (std::chrono::steady_clock::now() - before_stop >= 2s || hid::input_source())
        return fail("stop did not interrupt pending script");
    if (SDL_EventEnabled(SDL_EVENT_KEY_DOWN) != key_was_enabled ||
        SDL_EventEnabled(SDL_EVENT_MOUSE_BUTTON_DOWN) != mouse_was_enabled)
        return fail("stop did not restore live SDL events");

    // A long hold outlives a second press of the same button and an opposing deflection on the same axis.
    if (!session.start(device, renderer, "X@0+.65 LSU@0+.65 RSR@0+.65 X@0+.22 LSD@0+.22", false))
        return fail("disabled-live-input start failed");
    if (!key(SDL_SCANCODE_E, true) || !key(SDL_SCANCODE_W, true) ||
        !SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_START, true)) return fail(SDL_GetError());
    input::mouse_delta_add(14, -9);
    const auto x = hid::btn(hid::kBtnX);
    if (!wait_for([&] { return both_pads(x, -32767, 32767); })) return fail("live input leaked into script");
    if (!wait_for([&] { return both_pads(x, 32767, 32767); })) return fail("overlapping release cleared active holds");
    if (!wait_for([] { return both_pads(0); })) return fail("scripted button or stick did not release");
    if (platform::quit_requested()) return fail("cancelled QUIT fired in the next session");
    session.stop();

    if (!session.start(device, renderer, "F1@0 RSR@0+60 F1@.45 QUIT@.55", false))
        return fail("scripted overlay start failed");
    if (!wait_for([] { return play::overlay_blocks_game() && both_pads(0); }))
        return fail("scripted F1 did not open and block game input");
    if (!draw_overlay(renderer)) return fail("scripted F1 overlay did not render");
    if (!wait_for([] { return !play::overlay_blocks_game() && both_pads(0, 0, 32767); }))
        return fail("scripted F1 did not close and restore game input");
    if (!wait_for([] { return platform::quit_requested(); })) return fail("scripted QUIT did not reach platform");
    return 0;
}

int exercise(gfx::Device& device, gfx::Renderer& renderer) {
    Session session;
    if (!session.start(device, renderer, nullptr)) return fail("play start failed");
    services::register_npad_readers();
    if (!key(SDL_SCANCODE_W, true) || !key(SDL_SCANCODE_E, true)) return fail(SDL_GetError());
    input::mouse_delta_add(6, -2);
    pump();
    Session::frame_boundary_tick();
    for (uint32_t slot : {0u, hid::kNpadHandheld}) {
        NpadCommonState state{};
        if (!read_pad(state, slot) || !(state.buttons & hid::btn(hid::kBtnA)) ||
            state.ly != 32767 || state.rx <= 0 || state.ry <= 0) return fail("keyboard/mouse did not reach NpadFullKeyState");
    }
    if (!unfocused_press()) return fail("unfocused scripted input did not press and release on both slots");
    SDL_VirtualJoystickDesc virtual_pad;
    SDL_INIT_INTERFACE(&virtual_pad);
    virtual_pad.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    virtual_pad.name = "XC2 play test pad";
    virtual_pad.naxes = SDL_GAMEPAD_AXIS_COUNT;
    virtual_pad.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    virtual_pad.axis_mask = (1u << virtual_pad.naxes) - 1;
    virtual_pad.button_mask = (1u << virtual_pad.nbuttons) - 1;
    const auto id = SDL_AttachVirtualJoystick(&virtual_pad);
    std::unique_ptr<SDL_Joystick, decltype(&SDL_CloseJoystick)> joystick(SDL_OpenJoystick(id), SDL_CloseJoystick);
    if (!joystick || !SDL_SetJoystickVirtualButton(joystick.get(), SDL_GAMEPAD_BUTTON_START, true))
        return fail(SDL_GetError());
    pump();
    NpadCommonState pad{};
    if (!read_pad(pad) || !(pad.buttons & hid::btn(hid::kBtnPlus))) return fail("SDL gamepad was not mapped");
    xc2::play_posix::LiveInput live;
    play::Settings swapped;
    swapped.pad.swap_ab = swapped.pad.swap_xy = true;
    if (!SDL_SetJoystickVirtualButton(joystick.get(), SDL_GAMEPAD_BUTTON_START, false)) return fail(SDL_GetError());
    for (int pos = 0; pos < 4; ++pos) {
        if (!SDL_SetJoystickVirtualButton(joystick.get(), pos, true)) return fail(SDL_GetError());
        pump();
        live.update(swapped, false);
        const auto sample = live.get();
        for (auto slot : {0u, hid::kNpadSlotHandheld})
            if (sample.npad[slot].buttons != (1ull << pos)) return fail("swapped SDL face button missed Npad");
        if (!SDL_SetJoystickVirtualButton(joystick.get(), pos, false)) return fail(SDL_GetError());
    }
    pump();
    if (!key(SDL_SCANCODE_F1, true)) return fail(SDL_GetError());
    pump();
    if (!play::overlay_blocks_game()) return fail("F1 did not open the settings overlay");
    if (!draw_overlay(renderer)) return fail("ImGui frame readback failed");
    if (!key(SDL_SCANCODE_E, false) || !key(SDL_SCANCODE_W, false) || !key(SDL_SCANCODE_SPACE, true)) return fail(SDL_GetError());
    input::mouse_delta_add(20, -10);
    pump();
    NpadCommonState state{};
    if (!read_pad(state) || state.buttons || state.lx || state.ly || state.rx || state.ry) return fail("F1 leaked inputs");
    if (!SDL_SetJoystickVirtualButton(joystick.get(), SDL_GAMEPAD_BUTTON_START, false)) return fail(SDL_GetError());
    if (!key(SDL_SCANCODE_F1, false) || !key(SDL_SCANCODE_F1, true)) return fail(SDL_GetError());
    pump();
    if (play::overlay_blocks_game() || !read_pad(state) || state.buttons || state.rx || state.ry)
        return fail("closing F1 left a binding or mouse movement active");
    if (!key(SDL_SCANCODE_SPACE, false) || !key(SDL_SCANCODE_SPACE, true)) return fail(SDL_GetError());
    pump();
    if (!read_pad(state) || !(state.buttons & hid::btn(hid::kBtnB))) return fail("game input did not resume");
    session.stop();
    if (hid::input_source()) return fail("HID source outlived play mode");
    const int result = exercise_script(device, renderer, joystick.get());
    joystick.reset();
    if (!SDL_DetachVirtualJoystick(id)) return fail(SDL_GetError());
    return result;
}
}

int main() {
    if (!parser_cases()) return fail("XC2_PRESS parser cases failed");
    char dir[] = "play-posix-XXXXXX";
    if (!mkdtemp(dir)) return fail("cannot create test directory");
    ControlsDir controls{std::filesystem::absolute(dir)};
    const auto path = (controls.path / "controls.ini").string();
    unsetenv("NXRT_PLAY_CONTROLS");
    config_set("play", "controls", path.c_str());
    config_set("play", "quit_on_close", "0");  // Observe the quit flag and validate teardown in this process.
    if (!xc2::play_posix::load() || !settings_roundtrip(path)) return fail("controls.ini defaults or round-trip failed");
    if (!face_layouts(path)) return fail("face layout, swaps, overrides or persistence failed");
    if (!language_roundtrip(path)) return fail("game language choices, override or controls.ini round-trip failed");

    gfx::DeviceDesc desc;
    desc.headless = 1;
    desc.validation = 1;
    std::string error;
    auto device = gfx::Device::create(desc, &error);
    if (!device) {
        std::fprintf(stderr, "%s\n", error.c_str());
        if (error.starts_with("no Vulkan loader") || error.starts_with("no Vulkan physical device") ||
            error.find("VK_ERROR_INCOMPATIBLE_DRIVER") != std::string::npos) return 77;
        return 1;
    }
    if (!device->validation_enabled()) return fail("Khronos validation layer is required");
    if (!platform::init({.gamepads = true, .video = false})) return fail(SDL_GetError());
    auto renderer = gfx::Renderer::create(*device, {}, &error);
    const int result = renderer ? exercise(*device, *renderer) : fail(error.c_str());
    renderer.reset();
    platform::shutdown();
    const auto validation = device->validation_stats();
    if (validation.errors) return fail(validation.first_error.c_str());
    std::printf("%s, Khronos validation enabled, %llu errors\n", device->properties().deviceName,
                static_cast<unsigned long long>(validation.errors));
    return result;
}
