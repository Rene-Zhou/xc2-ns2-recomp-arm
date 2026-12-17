// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the actual overlay and input paths without a window, game files or a user's settings.
#include "../../src/xc2_play_posix.h"
#include "nxrt/overlay.h"
#include "nxrt/platform.h"
#include "play_ui.h"
#include "nxrt/input_source.h"
#include "nxrt/extras.h"
#include <SDL3/SDL_scancode.h>
#include <string_view>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <stdexcept>

using namespace nxrt;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Host final : play::UiHost {
    play::Settings saved = play::default_settings();
    bool quit = false, capture = false;
    int saves = 0;
    play::Settings settings() const override { return saved; }
    play::Settings factory() const override { return play::default_settings(); }
    void apply(const play::Settings& s) override { saved = s; ++saves; }
    play::LiveStatus status() const override { return {}; }
    std::string settings_path() const override { return {}; }
    void begin_capture() override { capture = true; }
    bool capturing() const override { return capture; }
    bool capture_result(play::InputId*) override { return false; }
    void cancel_capture() override { capture = false; }
    void request_exit() override { quit = true; }
};

void exercise(gfx::Device& device, gfx::Renderer& renderer, const char* directory) {
    static auto profile = game::info();
    profile.play_defaults = &xc2::play_posix::xc2_play_defaults();
    game::set_current(&profile);
    Host host;
    host.saved.game3d.upscaler = "fsr3";
    host.saved.game3d.sharpness = .45;
    host.saved.fps.menu_lang = "zh";
    std::string error;
    auto overlay = gfx::Overlay::create({&device, &renderer, nullptr, false}, &error);
    require(bool(overlay), error.c_str());
    overlay->set_menu(play::make_settings_menu(host, *overlay));
    overlay->install_on_renderer();
    overlay->set_visible(true);
    VkFormatProperties src{}, dst{};
    vkGetPhysicalDeviceFormatProperties(device.physical(), renderer.format(), &src);
    vkGetPhysicalDeviceFormatProperties(device.physical(), VK_FORMAT_R8G8B8A8_UNORM, &dst);
    constexpr auto dest = VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    const bool thumbnail = (src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
                           (dst.optimalTilingFeatures & dest) == dest;
    auto frame = [&](const char* label = nullptr) {
        gfx::FrameInfo f;
        require(renderer.begin_frame(&f), "begin frame");
        VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        att.imageView = f.view;
        att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.clearValue.color = {{.14f, .71f, .62f, 1.f}};
        VkRenderingInfo pass{VK_STRUCTURE_TYPE_RENDERING_INFO};
        pass.renderArea.extent = f.extent;
        pass.layerCount = 1;
        pass.colorAttachmentCount = 1;
        pass.pColorAttachments = &att;
        vkCmdBeginRendering(f.cmd, &pass);
        vkCmdEndRendering(f.cmd);
        std::vector<uint8_t> pixels;
        uint32_t w = 0, h = 0;
        if (label) renderer.capture_next_frame(&pixels, &w, &h);
        renderer.end_frame();
        if (!label) return;
        require(w && h && pixels.size() == w * h * 4, "readback");
        if (directory) require(gfx::save_png_rgba((std::filesystem::path(directory) / label).string(), pixels.data(), w, h), "save frame");
        if (std::string_view(label).starts_with("graphics")) {
            const auto* sample = &pixels[(h / 4 * w + w * 8 / 10) * 4];
            if (thumbnail) require(sample[0] < 48 && sample[1] > 170 && sample[2] > 150, "preview did not sample the scene");
            const auto* bg = &pixels[(h / 2 * w + w / 100) * 4];
            require(bg[2] > 170 && bg[2] > bg[1], "menu backdrop");
        }
    };
    auto pad = [&](hid::NpadButtonBit button) {
        overlay->set_menu_pad(hid::btn(button), 0, 0);
        frame();
        overlay->set_menu_pad(0, 0, 0);
        frame();
        frame();
    };
    auto key = [&](int scancode) {
        input::Event e{};
        e.u.key.scancode = scancode;
        e.type = input::EventType::KeyDown;
        overlay->handle_event(e);
        frame();
        e.type = input::EventType::KeyUp;
        overlay->handle_event(e);
        frame();
        frame();
    };
    auto mouse = [&](input::EventType type, float x, float y) {
        input::Event e{};
        e.type = type;
        if (type == input::EventType::MouseMotion) e.u.motion = {0,0,x,y};
        else e.u.button = {1,1,x,y};
        overlay->handle_event(e);
        frame();
    };
    auto click = [&](float x, float y) {
        mouse(input::EventType::MouseButtonDown, x, y);
        mouse(input::EventType::MouseButtonUp, x, y);
        frame();
    };
    frame();
    frame("graphics-720.png");
    pad(hid::kBtnUp);
    pad(hid::kBtnDown);
    pad(hid::kBtnDown);
    frame("sharpness.png");
    pad(hid::kBtnA);
    pad(hid::kBtnA);  // accept a picture adjustment without losing the selected row
    pad(hid::kBtnRight);
    require(!host.saves && !host.quit, "stepping leaked into the host");
    pad(hid::kBtnZR);
    require(host.saves == 1 && std::abs(host.saved.game3d.sharpness - .50) < 1e-6, "D-pad or ZR");
    mouse(input::EventType::MouseButtonDown, 570, 293);
    mouse(input::EventType::MouseMotion, 790, 300);
    mouse(input::EventType::MouseButtonUp, 790, 300);
    pad(hid::kBtnZR);
    require(host.saves == 2 && host.saved.game3d.sharpness == 1, "drag past the end of the slider");
    pad(hid::kBtnY);
    frame("preview.png");
    pad(hid::kBtnDown);
    pad(hid::kBtnRight);
    require(extras::picture_live().contrast > 1.01f, "fullscreen adjustment did not reach the picture");
    pad(hid::kBtnX);
    require(extras::picture_live().contrast == 1.f, "X did not show the saved picture");
    pad(hid::kBtnB);
    require(extras::picture_live().contrast > 1.01f && overlay->visible(), "B did not restore the edited picture");
    key(SDL_SCANCODE_F1);
    require(overlay->visible(), "F1 bypassed unsaved changes");
    frame("unsaved.png");
    pad(hid::kBtnB);
    require(overlay->visible(), "B did not cancel close");
    click(935, 603);
    require(extras::picture_live().contrast == 1.f && host.saves == 2, "revert did not restore the saved state");
    pad(hid::kBtnR);
    frame("audio.png");
    const double original = host.saved.audio.volume;
    key(SDL_SCANCODE_LEFT);
    key(SDL_SCANCODE_S);
    require(std::abs(host.saved.audio.volume - original + .05) < 1e-6, "keyboard volume control");
    click(691, 220);
    click(691, 220);
    pad(hid::kBtnZR);
    require(host.saved.audio.mute_unfocused, "clicking On twice toggled it off");
    click(555, 220);
    pad(hid::kBtnZR);
    require(!host.saved.audio.mute_unfocused, "cannot choose Off");
    pad(hid::kBtnR);
    frame("controls.png");
    pad(hid::kBtnDown);
    pad(hid::kBtnRight);
    pad(hid::kBtnZR);
    require(host.saved.pad.swap_ab, "tab focus or toggle");
    pad(hid::kBtnR);
    frame("system.png");
    key(SDL_SCANCODE_Q);
    for (int i = 0; i < 26; ++i) pad(hid::kBtnDown);
    frame("bindings.png");
    pad(hid::kBtnA);
    require(host.capture, "key bindings unreachable by D-pad");
    host.cancel_capture();
    frame();
    key(SDL_SCANCODE_E);
    pad(hid::kBtnR);
    frame("display.png");
    pad(hid::kBtnR);
    click(87, 687);
    require(host.saved.fps.menu_lang == "en", "switch language");
    for (int i = 0; i < 22; ++i) pad(hid::kBtnDown);
    frame("hdr-settings.png");
    key(SDL_SCANCODE_Q);
    key(SDL_SCANCODE_E);
    require(renderer.resize_headless(1920, 1080), "resize to 1080p");
    frame();
    frame("graphics-1080.png");
    require(renderer.resize_headless(2560, 1080), "resize to ultrawide");
    frame();
    frame("wide.png");
    require(renderer.resize_headless(1280, 800), "resize to 16:10");
    frame();
    frame("graphics-800.png");
    key(SDL_SCANCODE_Y);
    frame("preview-800.png");
    key(SDL_SCANCODE_ESCAPE);
    require(overlay->visible(), "Esc should leave preview first");
    click(1157, 687);
    pad(hid::kBtnB);
    require(overlay->visible(), "B did not cancel restore defaults");
    click(254, 767);
    frame("quit.png");
    pad(hid::kBtnB);
    require(!host.quit && overlay->visible(), "B must cancel quit");
    pad(hid::kBtnB);
    require(!overlay->visible(), "B returns to game");
    overlay->set_menu_pad(0, 0, 0);  // the first poll after hiding masks any buttons still held
    key(SDL_SCANCODE_F1);
    require(overlay->visible(), "reopen with F1");
    key(SDL_SCANCODE_E);
    key(SDL_SCANCODE_LEFT);
    key(SDL_SCANCODE_F1);
    require(overlay->visible(), "pending edit must require a decision");
    pad(hid::kBtnRight);
    pad(hid::kBtnA);
    require(!overlay->visible() && std::abs(host.saved.audio.volume - original + .05) < 1e-6, "discard and return");
    game::set_current(nullptr);
    renderer.set_overlay_recorder({});
}
}  // namespace

int main(int argc, char** argv) {
    gfx::DeviceDesc desc{};
    desc.headless = true;
    desc.validation = true;
    std::string error;
    auto device = gfx::Device::create(desc, &error);
    if (!device) {
        std::fprintf(stderr, "%s\n", error.c_str());
        if (error.starts_with("no Vulkan loader") || error.starts_with("no Vulkan physical device") ||
            error.find("VK_ERROR_INCOMPATIBLE_DRIVER") != std::string::npos) return 77;
        return 1;
    }
    if (!device->validation_enabled() || !platform::init({.gamepads = true, .video = false})) return 1;
    int result = 0;
    try {
        auto renderer = gfx::Renderer::create(*device, {}, &error);
        require(bool(renderer), error.c_str());
        exercise(*device, *renderer, argc > 1 ? argv[1] : nullptr);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Settings UI: %s\n", e.what());
        result = 1;
    }
    platform::shutdown();
    const auto validation = device->validation_stats();
    std::printf("%s, %llu validation errors\n", device->properties().deviceName,
                static_cast<unsigned long long>(validation.errors));
    return result || validation.errors;
}
