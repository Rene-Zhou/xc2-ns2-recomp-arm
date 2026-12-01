// SPDX-License-Identifier: GPL-3.0-or-later
#include "xc2_modules.h"
#include "xc2_sdk_boot.h"
#include "nvn_shaders.h"
#include "nvn_impl.h"
#include "nxrt/nvn.h"
#include "xc2ns2_game.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/services.h"
#ifdef XC2_NATIVE_INPUT
#include "nxrt/controller.h"
#endif
#ifdef XC2_NATIVE_GRAPHICS
#include "nxrt/gfx.h"
#include "nxrt/platform.h"
#endif
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/module.h"
#include "nxrt/nxmodule.h"
#include "nxrt/svc.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <span>
#include <string_view>

extern "C" void xc2_opus301_install();
#ifdef XC2_NATIVE_AUDIO
extern "C" void xc2_audio301_install();
#endif

namespace {
std::span<const ModEntry> modules;
#ifdef XC2_NATIVE_GRAPHICS
class PlayerWindow {
public:
    bool open() {
        if (!nxrt::platform::init({.gamepads = true, .video = true})) return false;
        active_ = true;
        if (!nxrt::platform::create_window({.title = "Xenoblade Chronicles 2"})) return false;
        nxrt::gfx::DeviceDesc desc;
        desc.app_name = "XC2";
        desc.headless = 0;
        std::string error;
        device_ = nxrt::gfx::Device::create(desc, &error);
        if (device_) renderer_ = nxrt::gfx::Renderer::create(*device_, {}, &error);
        if (!renderer_) NXLOG_E("boot", "Cannot start Vulkan presentation: %s", error.c_str());
        return renderer_ != nullptr;
    }
    ~PlayerWindow() {
        renderer_.reset();
        device_.reset();
        if (active_) nxrt::platform::shutdown();
    }
private:
    bool active_ = false;
    std::unique_ptr<nxrt::gfx::Device> device_;
    std::unique_ptr<nxrt::gfx::Renderer> renderer_;
};
#endif
}

extern "C" const char* xc2_rt_build_stamp() { return "static"; }

extern "C" void xc2_rt_set_modules(const ModEntry* entries, int count) {
    modules = {entries, static_cast<size_t>(count)};
}

extern "C" int xc2_rt_main(int argc, char** argv) {
    std::filesystem::path exefs, romfs;
#ifdef XC2_NATIVE_GRAPHICS
    bool windowed = false;
#endif
    nxrt::LogOptions logging;
    logging.stderr_all = true;
    for (int i = 1; i < argc; ++i) {
        const std::string_view key = argv[i];
        if (i + 1 < argc) {
            const char* value = argv[++i];
            if (key == "--exefs") { exefs = value; continue; }
            if (key == "--romfs") { romfs = value; continue; }
            if (key == "--log") { logging.path = value; continue; }
            if (key == "--link" && std::string_view(value) == "host") continue;
            if (key == "--gfx") {
#ifdef XC2_NATIVE_GRAPHICS
                if (std::string_view(value) == "window") { windowed = true; continue; }
                windowed = false;
#endif
                if (std::string_view(value) == "headless") continue;
            }
        }
        std::fprintf(stderr, "Unsupported option or value for %.*s\n", static_cast<int>(key.size()), key.data());
        return 2;
    }
    if (exefs.empty()) {
#ifdef XC2_NATIVE_GRAPHICS
        constexpr auto modes = "headless|window";
#else
        constexpr auto modes = "headless";
#endif
        std::fprintf(stderr, "Usage: xc2_boot --exefs DIR [--romfs DIR] [--link host] [--gfx %s] [--log FILE]\n", modes);
        return 2;
    }
    nxrt::log_init(logging);
    nxrt_register_game_xc2ns2_core();
    if (romfs.empty()) romfs = exefs.parent_path() / "romfs";
    nxrt::config_set("fs", "romfs", std::filesystem::absolute(romfs).string().c_str());
    nxrt::config_set("fs", "save_dir", std::filesystem::absolute(exefs.parent_path() / "save").string().c_str());
    nxrt::svc_init();
    nxrt::services::register_all();
    for (const auto& mod : modules) {
        nxrt::LoadOptions options;
        options.base = mod.nx->base;
        options.name = mod.file;
        const auto path = exefs / mod.file;
        std::string error;
        auto* image = nxrt::module_load_nso_file(path.c_str(), options, &error);
        if (!image || image->base() != options.base) {
            NXLOG_E("boot", "Cannot load %s at its lifted base: %s", path.c_str(), error.c_str());
            return 1;
        }
        const auto result = nxrt::nxmodule_register(image, mod.nx, *mod.abi);
        if (!result.ok()) return 1;
        NXLOG_I("boot", "%s: registered %zu functions", mod.file, result.functions);
    }
#ifdef XC2_NATIVE_INPUT
    nxrt::services::register_npad_readers();
#endif
#ifdef XC2_NATIVE_AUDIO
    if (std::getenv("XC2_301_AUDIO")) xc2_audio301_install();
#endif
    if (std::getenv("XC2_301_OPUS")) xc2_opus301_install();
    nxrt::nvn::install();
    nxrt::nvn::register_api_builders();
    nxrt::nvn::register_api_cmdbuf();
    nxrt::nvn::register_api_texture_builder();
    nxrt::nvn::register_api_texture_layout();
    nxrt::nvn::register_api_sampler();
    nxrt::nvn::register_api_cmd_state();
    nxrt::nvn::register_api_cmd_work();
    nxrt::nvn::register_api_blend_color();
    nxrt::nvn::register_api_depth_poly_ms();
    nxrt::nvn::register_api_vertex();
    nxrt::nvn::register_api_program();
    nxrt::nvn::be::shader_cache();
    nxrt::module_override_symbol("nvnBootstrapLoader");
    if (const auto addr = nxrt::nxmodule_find_export("nvnBootstrapLoader"))
        nxrt::fn_register(addr, nxrt::hle_lookup("nvnBootstrapLoader"));
    if (!nxrt::module_link_all()) return 1;
    const auto* rtld = nxrt::module_by_name("rtld");
    if (!rtld || !nxrt::fn_lookup(rtld->base())) {
        NXLOG_E("boot", "Missing lifted rtld entry");
        return 1;
    }
#ifdef XC2_NATIVE_GRAPHICS
    PlayerWindow window;
    if (windowed && !window.open()) return 1;
#endif
    const auto main_handle = nxrt::kernel::main_thread_adopt(1024 * 1024, "main");
    if (!main_handle) return 1;
    xc2::install_retail_sdk_boot(nxrt::module_by_name("sdk")->base(), main_handle);
    auto* ctx = nxrt::kernel::current_ctx();
    // Host relocation followed by entry at rtld+0, with the retail boot register state.
    ctx->x[0] = ctx->x[1] = ctx->x[2] = ctx->x[3] = ctx->x[30] = 0;
    NXLOG_I("boot", "Entering rtld at %#llx", static_cast<unsigned long long>(rtld->base()));
#ifdef XC2_NATIVE_INPUT
    nxrt::controller::Session controllers;
    if (controllers.open()) {
        nxrt::svc_set_busy_hook(nxrt::controller::pump);
        nxrt::kernel::set_blocked_hook(nxrt::kernel::current_thread()->host_tid, nxrt::controller::pump);
    }
#endif
    nxrt::dispatch_call(ctx, rtld->base());
    const auto status = static_cast<int>(ctx->x[0] & 0xff);
    NXLOG_I("boot", "rtld returned %d; %s", status, nxrt::svc_summary().c_str());
#ifdef XC2_NATIVE_INPUT
    nxrt::kernel::set_blocked_hook(0, nullptr);
    nxrt::svc_set_busy_hook(nullptr);
#endif
    nxrt::kernel::main_thread_release();
    return status;
}
