// SPDX-License-Identifier: GPL-3.0-or-later
#include "xc2_modules.h"
#include "xc2_hooks_301.h"
#include "xc2_sdk_boot.h"
#include "nvn_shaders.h"
#include "nvn_impl.h"
#include "nxrt/nvn.h"
#include "xc2ns2_game.h"
#include "nxrt/config.h"
#include "../../third_party/fefw-recomp/runtime/platform/posix/diagnostics.h"
#include "nxrt/dispatch.h"
#include "nxrt/fiber.h"
#include "nxrt/services.h"
#include "nxrt/controller.h"
#if defined(XC2_NATIVE_GRAPHICS) || defined(XC2_NATIVE_INPUT)
#include "nxrt/platform.h"
#endif
#ifdef XC2_NATIVE_GRAPHICS
#include "xc2_play_posix.h"
#include "play_selftest.h"
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_video.h>
#include <atomic>
#include <pthread.h>
#include <signal.h>
#include "nxrt/gfx.h"
#include "nxrt/extras.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/nvn_backend.h"
#ifdef XC2_NATIVE_MEDIA
#include "nvn_core.h"
#endif
#endif
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/module.h"
#include "nxrt/nxmodule.h"
#include "nxrt/svc.h"
#include "nxrt/switch2_graphics.h"
#ifdef XC2_NATIVE_MEDIA
#include "nxrt/movie_vdec.h"
#include "nxrt/video_codec.h"
#endif

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <span>
#include <string_view>

#ifdef XC2_NATIVE_GRAPHICS
namespace xc2 {
SDL_Point initial_window_size(SDL_Point configured, SDL_Point saved, SDL_Rect bounds, SDL_Rect usable, float density) {
    if (configured.x > 0 && configured.y > 0) return configured;
    if (saved.x >= 320 && saved.y >= 240) return saved;
    if (bounds.w <= 0 || bounds.h <= 0) return {1280, 720};
    if (usable.w <= 0 || usable.h <= 0) usable = bounds;
    // SDL reports the work area in screen coordinates. Leave room for the title bar
    // when the work area, rather than the 1440-pixel render budget, limits the size.
    const int client_height = std::max(1, usable.h - 32);
    const double height = std::min({double(bounds.h), double(client_height),
        double(usable.w) * bounds.h / bounds.w, 1440.0 / (density > 0 ? density : 1.0f)});
    return {std::max(1, int(height * bounds.w / bounds.h)), std::max(1, int(height))};
}
}
#endif

extern "C" void xc2_opus301_install();
#ifdef XC2_NATIVE_AUDIO
#include "nxrt/audio_sink.h"
extern "C" void xc2_audio301_install();
#endif

namespace {
void flush_process_output() {
#ifdef XC2_NATIVE_GRAPHICS
    nxrt::nvn::backend_flush_caches();
#endif
    nxrt::stop_posix_diagnostics();
}

std::span<const ModEntry> modules;
#ifdef XC2_NATIVE_GRAPHICS
// A process-directed signal can land on a guest worker. Only the window thread
// may save play settings and flush the graphics backend.
std::atomic_flag window_quit_signal;
void note_window_quit(int) { window_quit_signal.test_and_set(std::memory_order_relaxed); }

class WindowSignalHandler {
public:
    bool install(int number) {
        if (sigaction(number, nullptr, &previous_) != 0) return false;
        // A shell may intentionally ignore SIGINT for a background job across exec.
        if (previous_.sa_handler != SIG_DFL) return true;
        struct sigaction action{};
        action.sa_handler = note_window_quit;
        action.sa_flags = SA_RESTART;
        sigemptyset(&action.sa_mask);
        if (sigaction(number, &action, nullptr) != 0) return false;
        number_ = number;
        sigemptyset(&set_);
        sigaddset(&set_, number);
        sigset_t old;
        if (pthread_sigmask(SIG_UNBLOCK, &set_, &old) != 0) return false;
        was_blocked_ = sigismember(&old, number) == 1;
        return true;
    }

    ~WindowSignalHandler() {
        if (number_) {
            if (was_blocked_) pthread_sigmask(SIG_BLOCK, &set_, nullptr);
            sigaction(number_, &previous_, nullptr);
        }
    }

private:
    int number_ = 0;
    struct sigaction previous_{};
    sigset_t set_{};
    bool was_blocked_ = false;
};
#endif
#if defined(XC2_NATIVE_GRAPHICS) || defined(XC2_NATIVE_INPUT)
// SVCs also run on guest workers. Only the thread that owns SDL pumps its events.
thread_local void (*host_events)() = nullptr;
void pump_host_events() {
    if (!host_events) return;
    using Clock = std::chrono::steady_clock;
    static thread_local auto next = Clock::time_point::min();
    const auto now = Clock::now();
    if (now < next) return;
    next = now + std::chrono::milliseconds(5);
#ifdef XC2_NATIVE_GRAPHICS
    if (window_quit_signal.test(std::memory_order_relaxed))
        nxrt::play::exit_process(0, "pass", "exit requested");
#endif
    host_events();
    if (nxrt::platform::quit_requested()) {
        NXLOG_I("boot", "Exit requested");
#ifdef XC2_NATIVE_GRAPHICS
        nxrt::watchdog_stop();
#endif
        flush_process_output();
        nxrt::log_flush();
        // Guest and shader workers can still be running. Avoid tearing down their shared state.
        std::_Exit(0);
    }
}
#endif
#ifdef XC2_NATIVE_GRAPHICS

class PlayerGraphics {
public:
    nxrt::FrameLimiter* limiter() { return play_started_ ? nxrt::play::limiter() : &limiter_; }

    PlayerGraphics() {
        instance_ = this;
        nxrt::nvn::set_device_initializer(initialize_guest_device);
    }

    bool open_window(int& width, int& height) {
        xc2::play_posix::load();
        if (!nxrt::platform::init({.gamepads = true, .video = true})) return false;
        active_ = true;
        const auto display = nxrt::play::display();
        nxrt::platform::WindowDesc window{.title = "Xenoblade Chronicles 2"};
        const SDL_DisplayID primary = SDL_GetPrimaryDisplay();
        SDL_Rect bounds{}, usable{};
        SDL_GetDisplayBounds(primary, &bounds);
        SDL_GetDisplayUsableBounds(primary, &usable);
        // Mode density converts coordinates to pixels. Content scale alone can
        // represent a UI preference even on a desktop whose coordinates are pixels.
        const auto* mode = SDL_GetDesktopDisplayMode(primary);
        const float density = mode && mode->pixel_density > 0 ? mode->pixel_density : SDL_GetDisplayContentScale(primary);
        const auto size = xc2::initial_window_size({width, height}, {display.width, display.height}, bounds, usable, density);
        window.width = size.x;
        window.height = size.y;
        if (!nxrt::platform::create_window(window)) return false;
        if (!create_device(false)) return false;
        std::string error;
        renderer_ = nxrt::gfx::Renderer::create(*device_, {}, &error);
        if (!renderer_) {
            NXLOG_E("boot", "Cannot start Vulkan presentation: %s", error.c_str());
            return false;
        }
        play_started_ = play_session_.start(*device_, *renderer_);
        nxrt::platform::pixel_size(&width, &height);
        if (!play_started_) NXLOG_E("boot", "Cannot start POSIX play session");
        return play_started_;
    }

    ~PlayerGraphics() {
        nxrt::nvn::set_device_initializer(nullptr);
        play_session_.stop();
        play_started_ = false;
        if (backend_) nxrt::nvn::shutdown_backend();
        renderer_.reset();
        device_.reset();
        if (active_) nxrt::platform::shutdown();
        instance_ = nullptr;
    }

private:
    bool create_device(bool headless) {
        nxrt::gfx::DeviceDesc desc;
        desc.app_name = "XC2";
        desc.headless = headless;
        std::string error;
        device_ = nxrt::gfx::Device::create(desc, &error);
        if (!device_) NXLOG_E("boot", "Cannot create a Vulkan device: %s", error.c_str());
        return device_ != nullptr;
    }

    static bool initialize_guest_device() {
        auto& player = *instance_;
        std::lock_guard lock(player.mutex_);
        if (player.backend_) return true;
        if (!player.device_ && !player.create_device(true)) return false;
        nxrt::nvn::BackendDesc desc;
        desc.device = player.device_.get();
        desc.renderer = player.renderer_.get();
        desc.limiter = player.limiter();
        desc.keep_aspect = true;
        desc.register_entry_points = false;
#ifdef XC2_NATIVE_MEDIA
        desc.movie_tick = nxrt::media::movie_tick;
        desc.movie_tick_guest = nxrt::media::movie_tick_guest;
#endif
        player.backend_ = nxrt::nvn::install_backend(desc);
        if (!player.backend_) NXLOG_E("boot", "Cannot initialize the NVN replay backend");
        return player.backend_;
    }

    static inline PlayerGraphics* instance_;
    std::mutex mutex_;
    bool active_ = false;
    bool backend_ = false;
    bool play_started_ = false;
    nxrt::FrameLimiter limiter_;
    std::unique_ptr<nxrt::gfx::Device> device_;
    std::unique_ptr<nxrt::gfx::Renderer> renderer_;
    xc2::play_posix::Session play_session_;
};
#endif
}

extern "C" const char* xc2_rt_build_stamp() { return "static"; }

extern "C" void xc2_rt_set_modules(const ModEntry* entries, int count) {
    modules = {entries, static_cast<size_t>(count)};
}

extern "C" int xc2_rt_main(int argc, char** argv) {
    nxrt_register_game_xc2ns2_core();
    std::filesystem::path exefs, romfs;
    bool warm_cache = false;
#ifdef XC2_NATIVE_GRAPHICS
    bool windowed = false;
#endif
    nxrt::LogOptions logging;
    logging.stderr_all = true;
    for (int i = 1; i < argc; ++i) {
        const std::string_view key = argv[i];
#ifdef XC2_NATIVE_GRAPHICS
        if (key == "--warm-pipeline-cache") { warm_cache = true; continue; }
#endif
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
    if (exefs.empty() && !warm_cache) {
#ifdef XC2_NATIVE_GRAPHICS
        constexpr auto modes = "headless|window";
        std::fprintf(stderr, "Cache preparation: xc2_boot --warm-pipeline-cache [--log FILE]\n");
#else
        constexpr auto modes = "headless";
#endif
        std::fprintf(stderr, "Usage: xc2_boot --exefs DIR [--romfs DIR] [--link host] [--gfx %s] [--log FILE]\n", modes);
        return 2;
    }
    const char* ini = std::getenv("NXRT_INI");
    const bool loaded = nxrt::config_load_file(ini && *ini ? ini : "nxrt.ini");
    nxrt::log_init(logging);
#ifdef XC2_NATIVE_GRAPHICS
    if (warm_cache) return nxrt::nvn::warm_pipeline_cache() ? 0 : 1;
    WindowSignalHandler interrupt, terminate;
    if (windowed) {
        // Install before any SDL subsystem starts. SDL leaves existing handlers alone.
        window_quit_signal.clear(std::memory_order_relaxed);
        if (!interrupt.install(SIGINT) || !terminate.install(SIGTERM)) {
            NXLOG_E("boot", "Cannot install window quit signal handlers");
            return 1;
        }
    } else {
        // The headless graphics path has no event pump. An SDL audio device
        // must not divert terminal signals into an unread SDL event queue.
        SDL_SetHintWithPriority(SDL_HINT_NO_SIGNAL_HANDLERS, "1", SDL_HINT_OVERRIDE);
    }
#endif
    NXLOG_I("config", "%s: %s", nxrt::config_file_path().c_str(), loaded ? "loaded" : "using defaults");
    if (!nxrt::config_has("nvn", "gob_switch1")) nxrt::config_set("nvn", "gob_switch1", "1");
    if (!nxrt::config_has("process", "program_id")) nxrt::config_set("process", "program_id", "0x0100E95004038000");
    if (!nxrt::config_has("nvn", "present_interval_hz")) nxrt::config_set("nvn", "present_interval_hz", "30");
    if (!romfs.empty() || !nxrt::config_has("fs", "romfs")) {
        if (romfs.empty()) romfs = exefs.parent_path() / "romfs";
        nxrt::config_set("fs", "romfs", std::filesystem::absolute(romfs).string().c_str());
    }
    if (!nxrt::config_has("fs", "save_dir"))
        nxrt::config_set("fs", "save_dir", std::filesystem::absolute(exefs.parent_path() / "save").string().c_str());
    if (!nxrt::config_has("aoc", "dir")) {
        // Both prefill and xc2-play pass the installed ExeFS link. Keep the
        // runtime's game/dlc fallback when no native add-ons are installed.
        std::error_code ec;
        const auto dlc = exefs.parent_path() / "dlc";
        if (std::filesystem::is_directory(dlc, ec))
            nxrt::config_set("aoc", "dir", std::filesystem::absolute(dlc).c_str());
    }
    nxrt::mem::Config memory_config;
    memory_config.heap_section = nxrt::config_get_str("memory", "heap_section", "auto");
    if (!nxrt::mem::init(memory_config)) {
        NXLOG_E("boot", "Cannot reserve the guest address space");
        return 1;
    }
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
    nxrt::kernel::install_spin_hint();
    nxrt::kernel::install_busy_mutex_hle();
    nxrt::install_switch2_sdk_hle();
    nxrt::install_fiber_hle();
#ifdef XC2_NATIVE_INPUT
    nxrt::services::register_npad_readers();
#else
    nxrt::services::install_npad_hle();
#endif
#ifdef XC2_NATIVE_AUDIO
    nxrt::audio::install_device_sink();
    if (std::getenv("XC2_301_AUDIO")) xc2_audio301_install();
#endif
#ifdef XC2_NATIVE_MEDIA
    nxrt::media::install_video_codec_hle();
    nxrt::media::install_movie_decoder_hle();
    nxrt::svc_set_media_hook(nxrt::media::media_drain_signals);
#ifdef XC2_NATIVE_GRAPHICS
    nxrt::media::set_movie_texture_callbacks(nxrt::nvn::be::textures_cpu_wrote, nxrt::nvn::be::film_texture_begin_film);
#endif
#endif
    if (std::getenv("XC2_301_OPUS")) xc2_opus301_install();
#ifdef XC2_NATIVE_GRAPHICS
    nxrt::install_switch2_graphics_hle(nxrt::extras::hdr_note_layer_luminance);
#else
    nxrt::install_switch2_graphics_hle();
#endif
    nxrt::nvn::install();
#ifdef XC2_NATIVE_GRAPHICS
    nxrt::nvn::register_all_impls();
#else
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
#endif
    nxrt::module_override_symbol("nvnBootstrapLoader");
    if (const auto addr = nxrt::nxmodule_find_export("nvnBootstrapLoader"))
        nxrt::fn_register(addr, nxrt::hle_lookup("nvnBootstrapLoader"));
    if (!nxrt::module_link_all()) return 1;
    const auto* rtld = nxrt::module_by_name("rtld");
    if (!rtld || !nxrt::fn_lookup(rtld->base())) {
        NXLOG_E("boot", "Missing lifted rtld entry");
        return 1;
    }
    int window_w = static_cast<int>(nxrt::config_get_int("gfx", "window_width", 0));
    int window_h = static_cast<int>(nxrt::config_get_int("gfx", "window_height", 0));
#ifdef XC2_NATIVE_GRAPHICS
    PlayerGraphics graphics;
    if (windowed && !graphics.open_window(window_w, window_h)) return 1;
#endif
    const auto main_handle = nxrt::kernel::main_thread_adopt(1024 * 1024, "main");
    if (!main_handle) return 1;
    xc2::install_rtld_flag_hook(rtld->base());
    const auto* main_module = nxrt::module_by_name("main");
    if (const auto* sdk = nxrt::module_by_name("sdk"))
        xc2::install_retail_sdk_boot(sdk->base(), main_handle, main_module ? main_module->base() : 0);
    if (main_module) {
        nxrt::FrameLimiter* limiter = nullptr;
        void (*on_boundary)() = nullptr;
#ifdef XC2_NATIVE_GRAPHICS
        limiter = graphics.limiter();
        if (windowed) on_boundary = xc2::play_posix::Session::frame_boundary_tick;
#endif
        xc2::install_retail_main_hooks(main_module->base(), limiter, on_boundary, window_w, window_h);
    }
    auto* ctx = nxrt::kernel::current_ctx();
    // Host relocation followed by entry at rtld+0, with the retail boot register state.
    ctx->x[0] = ctx->x[1] = ctx->x[2] = ctx->x[3] = ctx->x[30] = 0;
    NXLOG_I("boot", "Entering rtld at %#llx", static_cast<unsigned long long>(rtld->base()));
    void (*pump)() = nullptr;
#ifdef XC2_NATIVE_GRAPHICS
    if (windowed) {
        host_events = xc2::play_posix::Session::pump;
        pump = pump_host_events;
    }
#endif
#if defined(XC2_NATIVE_INPUT) && !defined(XC2_NATIVE_GRAPHICS)
    nxrt::controller::Session controllers;
    if (!pump && controllers.open()) {
        host_events = nxrt::controller::pump;
        pump = pump_host_events;
    }
#endif
    if (pump) {
        nxrt::svc_set_busy_hook(pump);
        nxrt::kernel::set_blocked_hook(nxrt::kernel::current_thread()->host_tid, pump);
    }
    nxrt::config_log_effective();
    nxrt::hitch_start();
    nxrt::soak_start();
    nxrt::prof_sampler_start();
    nxrt::ft::start_from_config();
    nxrt::svc_set_exit_hook(flush_process_output);
#ifdef XC2_NATIVE_GRAPHICS
    nxrt::watchdog_start();
#endif
    nxrt::dispatch_call(ctx, rtld->base());
    nxrt::svc_set_exit_hook(nullptr);
    nxrt::stop_posix_diagnostics();
    xc2::stop_retail_main_hooks();
    const auto status = static_cast<int>(ctx->x[0] & 0xff);
    NXLOG_I("boot", "rtld returned %d; %s", status, nxrt::svc_summary().c_str());
    if (pump) {
        nxrt::kernel::set_blocked_hook(0, nullptr);
        nxrt::svc_set_busy_hook(nullptr);
    }
#ifdef XC2_NATIVE_GRAPHICS
    nxrt::watchdog_stop();
#endif
#if defined(XC2_NATIVE_GRAPHICS) || defined(XC2_NATIVE_INPUT)
    host_events = nullptr;
#endif
    nxrt::services::stop_hid_sampling();
    nxrt::kernel::main_thread_release();
    return status;
}
