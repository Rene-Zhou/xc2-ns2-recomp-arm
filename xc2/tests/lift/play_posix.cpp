// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/xc2_play_posix.h"
#include "nxrt/abi.h"
#include "nxrt/controller.h"
#include <unistd.h>
#include "nxrt/dispatch.h"
#include "../../../third_party/fefw-recomp/runtime/src/services/hid_shm.h"
#include <SDL3/SDL.h>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

using namespace nxrt;
namespace {
using xc2::play_posix::Session;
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

int exercise(gfx::Device& device, gfx::Renderer& renderer) {
    Session session;
    if (!session.start(device, renderer)) return fail("play start failed");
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
    if (!key(SDL_SCANCODE_F1, true)) return fail(SDL_GetError());
    pump();
    if (!play::overlay_blocks_game()) return fail("F1 did not open the settings overlay");
    if (!draw_overlay(renderer)) return fail("ImGui frame readback failed");
    if (!key(SDL_SCANCODE_E, false) || !key(SDL_SCANCODE_W, false) || !key(SDL_SCANCODE_SPACE, true)) return fail(SDL_GetError());
    input::mouse_delta_add(20, -10);
    pump();
    NpadCommonState state{};
    if (!read_pad(state) || state.buttons || state.lx || state.ly || state.rx || state.ry) return fail("F1 leaked inputs");
    joystick.reset();
    if (!SDL_DetachVirtualJoystick(id)) return fail(SDL_GetError());
    if (!key(SDL_SCANCODE_F1, false) || !key(SDL_SCANCODE_F1, true)) return fail(SDL_GetError());
    pump();
    if (play::overlay_blocks_game() || !read_pad(state) || state.buttons || state.rx || state.ry)
        return fail("closing F1 left a binding or mouse movement active");
    if (!key(SDL_SCANCODE_SPACE, false) || !key(SDL_SCANCODE_SPACE, true)) return fail(SDL_GetError());
    pump();
    if (!read_pad(state) || !(state.buttons & hid::btn(hid::kBtnB))) return fail("game input did not resume");
    session.stop();
    if (hid::input_source()) return fail("HID source outlived play mode");
    return 0;
}
}

int main() {
    char dir[] = "play-posix-XXXXXX";
    if (!mkdtemp(dir)) return fail("cannot create test directory");
    ControlsDir controls{std::filesystem::absolute(dir)};
    const auto path = (controls.path / "controls.ini").string();
    config_set("play", "controls", path.c_str());
    if (!xc2::play_posix::load() || !settings_roundtrip(path)) return fail("controls.ini defaults or round-trip failed");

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
