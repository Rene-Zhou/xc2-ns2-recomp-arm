// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "../../third_party/fefw-recomp/runtime/platform/posix/memory_copy.h"
#include "nxrt/render_quality.h"
#include "nxrt/services_api.h"
#ifdef XC2_NATIVE_GRAPHICS
#include "nxrt/nvn_backend.h"
#include "nxrt/gfx_tuning.h"
#endif
#ifdef XC2_NATIVE_MEDIA
#include "nxrt/movie_vdec.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__APPLE__) || defined(__unix__)
extern "C" char** environ;
#endif

namespace xc2 {
namespace retail_301 {

inline uint64_t fps_main_base = 0;
inline int32_t interval_override = 0;
inline std::atomic<uint64_t> interval_address{0};

inline std::atomic<float> limiter_step{1.f / 60};
inline std::atomic<float> game_step{1.f / 60};

inline void host_vsync_period_301(Ctx* c) {
    int32_t interval = 1;
    struct Mapping { uint64_t addr = 0, epoch = 0; bool readable = false, writable = false; };
    static thread_local Mapping mapping;
    const uint64_t addr = interval_address.load(std::memory_order_relaxed);
    const uint64_t epoch = nxrt::mem::fixed_mapping_epoch();
    if (mapping.addr != addr || mapping.epoch != epoch) {
        const bool readable = addr && nxrt::mem::is_mapped(addr, sizeof interval);
        mapping = {addr, epoch, readable, readable && (nxrt::mem::vm_query(addr).perm & 2)};
    }
    if (mapping.readable) {
        std::memcpy(&interval, reinterpret_cast<const void*>(addr), sizeof interval);
        if (interval_override && interval != interval_override && mapping.writable &&
            nxrt::mem::copy_to_guest(addr, &interval_override, sizeof interval)) interval = interval_override;
    }
    if (interval <= 0) interval = 2;
    // renderSyncSys waits on the target. Simulation follows the recent display time.
    const auto lr = c->x[30] - fps_main_base;
    const bool pacing = lr == 0xb8eb4c || lr == 0xb8ebd0;
    const float step = (pacing ? limiter_step : game_step).load(std::memory_order_relaxed);
    c->v[0] = {};
    c->v[0].f[0] = step / static_cast<float>(interval);
}

inline std::atomic<int64_t> g_teardown_fps{60};
inline nxrt::GuestFn g_orig_821b40 = nullptr;
inline nxrt::GuestFn g_orig_822570 = nullptr;
inline nxrt::GuestFn g_orig_822600 = nullptr;

// Scale guest-83's frame-counted 0x27d0 resource-bank teardown (main+0x820200 via 0x821b40/0x822570, and main+0x822600) back to <=60 Hz wall time.
// Main retires consumer nodes at 30 Hz (33.3 ms), while 60 fps teardown waits 4 rendered frames per stage (66.7 ms); above 60 fps,
// unmodified 2/4-frame thresholds finish in <=33.3 ms and unmap active pools during cutscene exit or fast travel.
inline bool hold_teardown_counter(uint64_t bank, uint16_t off, uint16_t trigger_minus_one, uint16_t hold_limit, uint16_t& held) {
    if (held < hold_limit) {
        ++held;
        const uint16_t back = static_cast<uint16_t>(trigger_minus_one - 1);
        std::memcpy(reinterpret_cast<void*>(bank + off), &back, 2);
        return true;
    }
    return false;
}

inline void handle_teardown_tick(uint64_t bank, bool is_820200) {
    if (!bank || !nxrt::mem::is_mapped(bank, 0x10c0)) return;
    const int64_t cur_fps = g_teardown_fps.load(std::memory_order_relaxed);
    const int64_t scale = (cur_fps > 60) ? (1 + (cur_fps - 1) / 60) : 1;

    struct TeardownHold {
        uint64_t bank = 0;
        uint16_t h4184_3 = 0;
        uint16_t h4182_1 = 0;
        uint16_t h4182_3 = 0;
    };
    static std::mutex mu;
    static std::vector<TeardownHold> holds;
    static std::atomic<bool> logged_once{false};

    uint32_t flags = 0;
    std::memcpy(&flags, reinterpret_cast<const void*>(bank + 4284), 4);
    const bool phase4184 = is_820200 && ((flags & 0x40000u) == 0);
    const bool phase4182 = !is_820200 || ((flags & 0x40000u) != 0 && (flags & 0x8000000u) != 0);
    if (!phase4184 && !phase4182) return;

    std::lock_guard<std::mutex> lk(mu);
    auto it = std::find_if(holds.begin(), holds.end(), [bank](const TeardownHold& e) { return e.bank == bank; });
    if (scale <= 1) {
        if (it != holds.end()) holds.erase(it);
        return;
    }

    const uint16_t extra2 = static_cast<uint16_t>(std::min<int64_t>(UINT16_MAX, 2 * (scale - 1)));
    const uint16_t extra4 = static_cast<uint16_t>(std::min<int64_t>(UINT16_MAX, 4 * (scale - 1)));
    bool held_now = false;
    if (phase4184) {
        uint16_t c4184 = 0;
        std::memcpy(&c4184, reinterpret_cast<const void*>(bank + 4184), 2);
        if (c4184 == 0) {
            if (it != holds.end()) it->h4184_3 = 0;
            return;
        }
        if (c4184 != 3) return;
        if (it == holds.end()) {
            holds.push_back({bank, 0, 0, 0});
            it = holds.end() - 1;
        }
        held_now = hold_teardown_counter(bank, 4184, 3, extra4, it->h4184_3);
    } else {
        uint16_t c4182 = 0;
        std::memcpy(&c4182, reinterpret_cast<const void*>(bank + 4182), 2);
        if (c4182 == 0) {
            if (it != holds.end()) {
                it->h4182_1 = 0;
                it->h4182_3 = 0;
            }
            return;
        }
        if (c4182 == 1) {
            if (it == holds.end()) {
                holds.push_back({bank, 0, 0, 0});
                it = holds.end() - 1;
            }
            held_now = hold_teardown_counter(bank, 4182, 1, extra2, it->h4182_1);
        } else if (c4182 == 3) {
            if (it == holds.end()) {
                holds.push_back({bank, 0, 0, 0});
                it = holds.end() - 1;
            }
            held_now = hold_teardown_counter(bank, 4182, 3, extra2, it->h4182_3);
            if (!held_now) holds.erase(it);
        }
    }
    if (held_now && !logged_once.exchange(true, std::memory_order_relaxed)) {
        NXLOG_I("xc2", "teardown cadence: scaling bank 0x%llx cleanup at %lld fps (%lldx)",
                static_cast<unsigned long long>(bank), static_cast<long long>(cur_fps), static_cast<long long>(scale));
    }
}

inline void wrap_teardown_821b40(::Ctx* c) {
    if (c) handle_teardown_tick(c->x[0], true);
    if (g_orig_821b40) g_orig_821b40(c);
}

inline void wrap_teardown_822570(::Ctx* c) {
    if (c) handle_teardown_tick(c->x[0], true);
    if (g_orig_822570) g_orig_822570(c);
}

inline void wrap_teardown_822600(::Ctx* c) {
    if (c) handle_teardown_tick(c->x[0], false);
    if (g_orig_822600) g_orig_822600(c);
}

inline void arm_teardown_cadence_301(uint64_t main_base, int64_t fps) {
    if (fps <= 60) return;
    g_teardown_fps.store(fps, std::memory_order_relaxed);
    if (auto fn = nxrt::fn_lookup(main_base + 0x821b40); fn != wrap_teardown_821b40) g_orig_821b40 = fn;
    if (auto fn = nxrt::fn_lookup(main_base + 0x822570); fn != wrap_teardown_822570) g_orig_822570 = fn;
    if (auto fn = nxrt::fn_lookup(main_base + 0x822600); fn != wrap_teardown_822600) g_orig_822600 = fn;
    if (g_orig_821b40) nxrt::fn_register(main_base + 0x821b40ull, wrap_teardown_821b40);
    if (g_orig_822570) nxrt::fn_register(main_base + 0x822570ull, wrap_teardown_822570);
    if (g_orig_822600) nxrt::fn_register(main_base + 0x822600ull, wrap_teardown_822600);
    NXLOG_I("xc2", "teardown cadence: wrapped indirect dispatch 821b40=%d 822570=%d 822600=%d for >60 fps safety (target %lld fps, scale %lldx)",
            g_orig_821b40 != nullptr, g_orig_822570 != nullptr, g_orig_822600 != nullptr,
            static_cast<long long>(fps), static_cast<long long>(1 + (fps - 1) / 60));
}

#ifdef XC2_NATIVE_GRAPHICS
struct FrameRatePoller {
    std::thread worker;
    std::atomic<bool> stopping{false};

    void stop() {
        stopping.store(true);
        if (worker.joinable()) worker.join();
    }
    ~FrameRatePoller() { stop(); }
};
inline FrameRatePoller poller;
#endif

inline void set_frame_target(int64_t fps, nxrt::FrameLimiter* limiter) {
    g_teardown_fps.store(fps, std::memory_order_relaxed);
    nxrt::services::viapi::set_display_vsync_hz(static_cast<double>(fps));
#ifdef XC2_NATIVE_GRAPHICS
    nxrt::set_present_interval_hz(static_cast<double>(fps));
    if (limiter) limiter->set_target_fps(static_cast<double>(fps));
#else
    (void)limiter;
#endif
}

}  // namespace retail_301

inline void stop_retail_main_hooks() {
    retail_301::interval_address.store(0, std::memory_order_relaxed);
#ifdef XC2_NATIVE_GRAPHICS
    retail_301::poller.stop();
#endif
}

inline void arm_frame_rate(uint64_t main_base, nxrt::FrameLimiter* limiter = nullptr) {
    using namespace retail_301;
    stop_retail_main_hooks();
#if defined(__APPLE__) || defined(__unix__)
    std::string switches;
    for (char** entry = ::environ; entry && *entry; ++entry) {
        const std::string_view setting(*entry);
        if (!setting.starts_with("NXRT_")) continue;
        const auto key = setting.substr(0, setting.find('='));
        if (key == "NXRT_NVN_SHADER_CACHE" || key == "NXRT_FS_ROMFS" || key == "NXRT_FS_SAVE_DIR" ||
            key == "NXRT_AOC_DIR" || key == "NXRT_NVN_DUMP_MISSING" || key == "NXRT_INI" ||
            key == "NXRT_DLSS_HOT_FILE" || key == "NXRT_NVN_SKIP_FS_FILE" || key == "NXRT_NVN_HOT_STATE_FILE") continue;
        if (!switches.empty()) switches += ' ';
        switches += setting;
    }
    NXLOG_I("xc2", "launch switches: %s", switches.empty() ? "(none)" : switches.c_str());
#endif
    for (const char* key : {"mirror_capture", "snapshot_instances", "present_ahead"}) {
        if (!nxrt::config_has("nvn", key)) nxrt::config_set("nvn", key, "auto");
    }
    if (!nxrt::config_has("nvn", "mirror_gfx_storage_writeback"))
        nxrt::config_set("nvn", "mirror_gfx_storage_writeback", "0");
    if (!nxrt::config_has("nvn", "early_fragment_tests"))
        nxrt::config_set("nvn", "early_fragment_tests", "early");

    const int64_t fps = nxrt::config_get_int("xc2", "fps", 0);
    if (fps <= 0) return;
    fps_main_base = main_base;
    interval_override = nxrt::config_has("xc2", "fps_interval")
        ? static_cast<int32_t>(std::clamp<int64_t>(nxrt::config_get_int("xc2", "fps_interval", 2), 1, INT32_MAX)) : 0;
    interval_address.store(main_base + 0xe95460, std::memory_order_relaxed);
    limiter_step = game_step = 1.f / static_cast<float>(fps);
    nxrt::fn_register(main_base + 0xba1320, host_vsync_period_301);
    arm_teardown_cadence_301(main_base, fps);
    set_frame_target(fps, limiter);
    NXLOG_I("xc2", "frame rate: hooked retail vsync period at main+0xba1320 for %lld fps", static_cast<long long>(fps));
#ifdef XC2_NATIVE_GRAPHICS
    const int64_t cutscene_fps = nxrt::config_get_int("xc2", "cutscene_fps", fps > 60 ? 60 : 0);
    const bool follow = nxrt::config_get_bool("xc2", "fps_follow", true);
    if (!limiter || (!follow && cutscene_fps <= 0)) return;
    poller.stopping = false;
    poller.worker = std::thread([=] {
        int64_t current = fps;
        while (!poller.stopping.load()) {
            uint8_t flag = 0;
            const auto address = main_base + 0xedf1a0;
            if (nxrt::mem::is_mapped(address, 1))
                std::memcpy(&flag, reinterpret_cast<const void*>(address), 1);
            bool cutscene = (flag & 1) != 0;
#ifdef XC2_NATIVE_MEDIA
            cutscene = cutscene || nxrt::media::is_movie_playing();
#endif
            const auto target = cutscene && cutscene_fps > 0 ? std::min(cutscene_fps, fps) : fps;
            if (current != target) {
                set_frame_target(target, limiter);
                current = target;
                NXLOG_I("xc2", "frame rate: %lld fps (%s)", static_cast<long long>(target), cutscene ? "cutscene" : "gameplay");
            }
            const double step = 1.0 / static_cast<double>(target);
            limiter_step.store(static_cast<float>(step), std::memory_order_relaxed);
            double measured = step;
            if (follow)
                measured = std::min(1.0 / 15.0, std::max(step, limiter->recent_mean_ms(5, 250.0) / 1000.0));
            game_step.store(static_cast<float>(measured), std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
    });
#endif
}

namespace retail_301 {

struct Xc2RenderIntent {
    int64_t mode = 0;
    int64_t rcls = 0;
    int32_t w = 2560;
    int32_t h = 1440;
    int32_t adaptive_w = 0, adaptive_h = 0;  // aligned mode-5 output before render-quality scaling
    uint32_t pin_w = 0, pin_h = 0;
    bool from_quality = false;
    const char* quality_key = "";
};

// Resolve effective XC2 render mode & target dimensions:
// 1. Explicit [xc2] native_res > 0 takes precedence with [xc2] native_w/native_h / [xc2] res_class.
// 2. When [xc2] native_res == 0 (the default), [upscale] render_quality uses the NVN attachment scaling path in
//    nvn_gpu_texture.cpp (quality_scales) with a fixed render size.
inline Xc2RenderIntent resolve_xc2_render_intent(int window_w, int window_h) {
    Xc2RenderIntent r;
    int32_t am_w = 1920, am_h = 1080;
    const bool have_am_res = [&] {
        const std::string am_res = nxrt::config_get_str("am", "resolution", "");
        const size_t xpos = am_res.find_first_of("xX");
        if (xpos == std::string::npos) return false;
        const int32_t pw = std::atoi(am_res.c_str());
        const int32_t ph = std::atoi(am_res.c_str() + xpos + 1);
        if (pw >= 1280 && ph >= 720 && pw <= 7680 && ph <= 4320) {
            am_w = pw;
            am_h = ph;
            return true;
        }
        return false;
    }();
    const bool has_explicit_mode = nxrt::config_has("xc2", "native_res");
    const bool has_explicit_rcls = nxrt::config_has("xc2", "res_class");
    const std::string q_key = nxrt::config_get_str("upscale", "render_quality", "");
    const bool explicit_console_quality = q_key == "console";
    const bool custom_nvn_scale = nxrt::config_has("gfx", "render_scale") || nxrt::config_has("gfx", "output_scale");
    int64_t explicit_mode = nxrt::config_get_int("xc2", "native_res", 0);
    int64_t explicit_rcls = nxrt::config_get_int("xc2", "res_class", 0);
    const double aspect = window_h > 0 ? static_cast<double>(window_w) / window_h : 0.0;
    if (window_w >= 1280 && window_h >= 720 && (aspect > 1.85 || aspect < 1.72) &&
        nxrt::config_get_bool("xc2", "ultrawide", true)) {
        const double scale = std::min({1.0, 3840.0 / window_w, 2160.0 / window_h});
        r.adaptive_w = std::clamp((static_cast<int>(std::lround(window_w * scale)) + 8) & ~15, 640, 3840);
        r.adaptive_h = std::clamp((static_cast<int>(std::lround(window_h * scale)) + 4) & ~7, 360, 2160);
        if (explicit_mode <= 0) explicit_mode = 2;
    } else if (!has_explicit_rcls && (have_am_res || (window_w >= 1280 && window_h >= 720))) {
        const int32_t out_w = have_am_res ? am_w : window_w;
        const int32_t out_h = have_am_res ? am_h : window_h;
        if (out_w <= 1920 && out_h <= 1080) explicit_rcls = 3;
        else if (out_w <= 2560 && out_h <= 1440) explicit_rcls = 2;
        if (explicit_rcls > 0 && !has_explicit_mode && !explicit_console_quality && !custom_nvn_scale)
            explicit_mode = 2;
    }
    if (explicit_mode > 0) {
        r.mode = explicit_mode;
        r.rcls = r.adaptive_w ? 2 : explicit_rcls;
        const int32_t def_w = r.adaptive_w ? r.adaptive_w : have_am_res ? am_w : (r.rcls == 3 ? 1920 : 2560);
        const int32_t def_h = r.adaptive_h ? r.adaptive_h : have_am_res ? am_h : (r.rcls == 3 ? 1080 : 1440);
        const int64_t cw = nxrt::config_get_int("xc2", "native_w", 0);
        const int64_t ch = nxrt::config_get_int("xc2", "native_h", 0);
        const nxrt::RenderQualityMode* rq = nxrt::render_quality_mode(q_key.c_str());
        if (cw <= 0 && ch <= 0 && explicit_mode == 2 && rq && rq->share > 0.0) {
            // Honor [upscale] render_quality % when native_res=2 has no explicit native_w/native_h override (issue #94).
            r.w = std::clamp<int32_t>(static_cast<int32_t>(std::llround(static_cast<double>(def_w) * rq->share * 0.5) * 2), 640, def_w);
            r.h = std::clamp<int32_t>(static_cast<int32_t>(std::llround(static_cast<double>(def_h) * rq->share * 0.5) * 2), 360, def_h);
            r.from_quality = true;
            r.quality_key = rq->key;
        } else {
            r.w = cw > 0 ? static_cast<int32_t>(cw) : def_w;
            r.h = ch > 0 ? static_cast<int32_t>(ch) : def_h;
        }
    } else {
        r.rcls = explicit_rcls;
        r.w = am_w;
        r.h = am_h;
    }
    if (r.mode == 0) {
        unsigned w = 0, h = 0;
        const char* pin = std::getenv("XC2_RENDER_SIZE_PIN");
        if (pin && std::sscanf(pin, "%ux%u", &w, &h) == 2 && w && h) {
            r.pin_w = w;
            r.pin_h = h;
        } else {
            const auto quality = nxrt::config_get_str("upscale", "render_quality", "");
            const auto* preset = nxrt::render_quality_mode(quality.c_str());
            if ((preset && preset->share > 0) || nxrt::config_get_bool("upscale", "lock_render_size", false)) {
                r.pin_w = 1280;
                r.pin_h = 720;
            }
        }
    }
    return r;
}

inline bool upscaler_is_spatial() {
#ifdef XC2_NATIVE_GRAPHICS
    std::string up = nxrt::nvn::dlss_live_info().upscaler;
#else
    std::string up = nxrt::config_get_str("dlss", "upscaler", "taau");
#endif
    for (char& ch : up) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return up == "bilinear" || up == "spatial" || up == "nearest" || up == "none";
}

// Retail 3.0.1 uses slot zero for the display. Preview targets scale with
// output resolution, so their dimensions cannot identify the active view.
inline uint64_t render_pointer(uint64_t base, uint64_t offset) {
    uint64_t ptr = 0;
    if (base) nxrt::mem::copy_from_guest(&ptr, base + offset, sizeof ptr);
    return ptr;
}

inline uint64_t render_context(uint64_t main_base) {
    return render_pointer(main_base, 0x11c4090);
}

inline bool is_main_view(uint64_t ctx) {
    uint32_t index = 0;
    // Keep the original startup behavior until the slot is available.
    return !ctx || !nxrt::mem::copy_from_guest(&index, ctx + 0x1d54, sizeof index) || index == 0;
}

inline bool is_main_view_object(uint64_t main_base, uint64_t obj) {
    const uint64_t ctx = render_context(main_base);
    if (!is_main_view(ctx)) return false;
    // A queued preview object can outlive the switch back to slot zero.
    const uint64_t primary = render_pointer(ctx, 0x120);
    return !obj || !primary || obj == primary;
}

}  // namespace retail_301

// [xc2] native_res = 0 (off) | 1 (native 100%, DLSS off) | 2 (DLSS/FSR 1:1 Native AA at [xc2] native_w x native_h)
// [xc2] native_w / native_h: target 3D render size for native_res=2 (defaults to [am] resolution, fallback 2560x1440)
// [xc2] res_class  = 0 (auto) | 2 (force mode 5: 2560x1440) | 1 (force mode 1: 3840x2160)
inline void arm_native_res(uint64_t main_base, int window_w, int window_h) {
    using namespace retail_301;
    static Xc2RenderIntent ri;
    static uint64_t render_base;
    render_base = main_base;
    ri = resolve_xc2_render_intent(window_w, window_h);
#ifdef XC2_NATIVE_GRAPHICS
    if (ri.mode > 0 && !nxrt::config_has("gfx", "render_scale") && !nxrt::config_has("gfx", "output_scale"))
        nxrt::gfx::tuning().game_handles_render_quality.store(true, std::memory_order_relaxed);
#endif
    const auto mode = ri.mode;
    const auto rcls = ri.rcls;
    // Report dimensions on the first three rebuilds and whenever they change.
    nxrt::hook_add_entry(main_base + 0x844120, [](::Ctx* c, uint64_t, void*) -> int {
        static std::mutex log_mutex;
        static int last_rw = -1, last_rh = -1, last_bw = -1, last_bh = -1, count = 0;
        const uint64_t rtmgr = c->x[0];
        int32_t d[4] = {};
        const uint64_t ctx = render_pointer(rtmgr, 8);
        if (!is_main_view(ctx)) return 0;
        const uint64_t view = render_pointer(ctx, 0x5e0);
        if (!view || !nxrt::mem::copy_from_guest(d, view + 0x18, sizeof d) || d[2] <= 0 || d[3] <= 0) return 0;
        // Clamp dynamic-resolution drops before publishing or logging the main viewport (#55).
        if (ri.mode == 0 && ri.pin_w && d[0] > 0 && d[1] > 0 && d[0] <= 1920 && d[1] <= 1080 &&
            (d[0] < static_cast<int32_t>(ri.pin_w) || d[1] < static_cast<int32_t>(ri.pin_h))) {
            const uint32_t pinned[2] = {ri.pin_w, ri.pin_h};
            if (nxrt::mem::copy_to_guest(view + 0x18, pinned, sizeof pinned)) {
                d[0] = static_cast<int32_t>(ri.pin_w);
                d[1] = static_cast<int32_t>(ri.pin_h);
            }
        }
#ifdef XC2_NATIVE_GRAPHICS
        if (d[0] > 0 && d[1] > 0) {
            nxrt::nvn::set_game_viewport_info(static_cast<uint32_t>(d[0]), static_cast<uint32_t>(d[1]),
                                              static_cast<uint32_t>(d[2]), static_cast<uint32_t>(d[3]),
                                              ri.rcls > 0, ri.mode == 1);
        }
#endif
        {
            std::lock_guard lock(log_mutex);
            if (d[0] != last_rw || d[1] != last_rh || d[2] != last_bw || d[3] != last_bh || count < 3) {
                last_rw = d[0]; last_rh = d[1]; last_bw = d[2]; last_bh = d[3];
                ++count;
                NXLOG_I("xc2", "native_res: rt_rebuild #%d render=%dx%d base=%dx%d w1=%llu", count, d[0], d[1], d[2], d[3],
                        static_cast<unsigned long long>(c->x[1]));
            }
        }
        if (ri.mode == 2 && nxrt::mem::is_mapped(rtmgr + 0x928, 4)) {
            const float denom = static_cast<float>(d[2]);
            const float s = (std::min)(1.0f, static_cast<float>(ri.w) / denom);
            std::memcpy(reinterpret_cast<void*>(rtmgr + 0x928), &s, 4);
            // Switch dlss_rt+28 to XC2's direct-to-swapchain DLSS/FSR mode (0) with output = base (d[2] x d[3]),
            // so both 1:1 true native (4K/1440p/1080p) AND locked temporal upscaling (e.g. 1440p -> 4K) feed
            // FSR/TAAU cleanly into the full output swapchain without the spatial-blit black-screen bug.
            if (nxrt::mem::is_mapped(rtmgr + 2316, 28)) {
                const uint32_t zero32 = 0;
                std::memcpy(reinterpret_cast<void*>(rtmgr + 2316), &zero32, 4);
                uint64_t dlss_rt = 0;
                std::memcpy(&dlss_rt, reinterpret_cast<const void*>(rtmgr + 2336), 8);
                if (dlss_rt && nxrt::mem::is_mapped(dlss_rt, 88)) {
                    const uint8_t one8 = 1;
                    const uint32_t bw = static_cast<uint32_t>(d[2]);
                    const uint32_t bh = static_cast<uint32_t>(d[3]);
                    std::memcpy(reinterpret_cast<void*>(dlss_rt + 28), &zero32, 4);
                    std::memcpy(reinterpret_cast<void*>(dlss_rt + 48), &bw, 4);
                    std::memcpy(reinterpret_cast<void*>(dlss_rt + 52), &bh, 4);
                    std::memcpy(reinterpret_cast<void*>(dlss_rt + 64), &one8, 1);
                }
            }
        }
        return 0;
    });
    if (rcls > 0) {
        // XC2 3.0.1 docked mode table (c_00a6.cpp:5208-5223): 0x8d9ce0 returning 0 selects mode 1 (3840x2160),
        // returning 1 selects mode 4 (3072x1728), and returning 2 selects mode 5 (2560x1440).
        // For res_class=1 we return 0 (mode 1: 3840x2160); for res_class=3 (Native 1080p with full docked quality)
        // we select mode 5 (return 2) and patch its rodata dimensions at main+0xc346cc from 2560x1440 to 1920x1080.
        int64_t effective_rcls = rcls;
        if (rcls == 1) {
            effective_rcls = 0;
        } else if (rcls == 3 || ri.adaptive_w) {
            effective_rcls = 2;
            const uint64_t dim_addr = main_base + 0xc346ccULL;
            if (nxrt::mem::is_mapped(dim_addr, 8)) {
                uint32_t cur[2] = {};
                std::memcpy(cur, reinterpret_cast<const void*>(dim_addr), 8);
                if (cur[0] == 2560 && cur[1] == 1440) {
                    const auto page_size = nxrt::mem::protection_page_size();
                    const auto page = dim_addr & ~(page_size - 1);
                    const auto rodata = nxrt::mem::vm_query(dim_addr);
                    if (nxrt::mem::protect(page, page_size, nxrt::mem::Prot::RW)) {
                        const int32_t target[2] = {ri.adaptive_w ? ri.adaptive_w : 1920, ri.adaptive_h ? ri.adaptive_h : 1080};
                        std::memcpy(reinterpret_cast<void*>(dim_addr), target, sizeof target);
                        if (rodata.perm == 1 && page >= rodata.addr && page + page_size <= rodata.addr + rodata.size)
                            nxrt::mem::protect(page, page_size, nxrt::mem::Prot::R);
                        NXLOG_I("xc2", "native_res: patched docked mode 5 base dimensions 2560x1440 -> %dx%d", target[0], target[1]);
                    } else {
                        NXLOG_W("xc2", "native_res: cannot make the mode 5 dimensions writable");
                    }
                }
            }
        }
        nxrt::hook_add_entry(main_base + 0x8d9ce0, [](::Ctx* c, uint64_t, void* u) -> int {
            c->x[0] = static_cast<uint64_t>(reinterpret_cast<intptr_t>(u));
            return 1;
        }, reinterpret_cast<void*>(static_cast<intptr_t>(effective_rcls)));
        NXLOG_I("xc2", "native_res: display res_class forced to %lld (effective %lld)",
                static_cast<long long>(rcls), static_cast<long long>(effective_rcls));
    }
    // Per-frame hook on getHaltonJitter (0x83f660, x0 = dlss_rt). Installed for every native_res mode: the jitter
    // the game adds is the same whether or not we are driving the render size, and #94 measured it on the
    // default native_res = 0 path, where nothing used to be hooked at all.
    // 1) mode 2 only: when target == base (e.g. true native 4K), keep dlss_rt+28 = 0 (direct-to-swapchain
    //    output) even if f_710084d250 re-sets mode 1/3 on a scene or display transition.
    // 2) always: zero the Halton(2,3) sub-pixel projection jitter when the upscaler that is actually running is
    //    spatial, and leave it alone for TAAU / FSR / DLSS, which need it.
    nxrt::hook_add_entry(main_base + 0x83f660, [](::Ctx* c, uint64_t, void*) -> int {
        if (ri.mode == 2) {
            const uint64_t dlss_rt = c->x[0];
            if (dlss_rt && nxrt::mem::is_mapped(dlss_rt, 88)) {
                uint64_t ctx = 0;
                std::memcpy(&ctx, reinterpret_cast<const void*>(dlss_rt), 8);
                if (ctx && is_main_view(ctx) && nxrt::mem::is_mapped(ctx + 0x5e0, 8)) {
                    uint64_t view = 0;
                    std::memcpy(&view, reinterpret_cast<const void*>(ctx + 0x5e0), 8);
                    if (view && nxrt::mem::is_mapped(view + 40, 8)) {
                        int32_t bw = 0, bh = 0;
                        std::memcpy(&bw, reinterpret_cast<const void*>(view + 40), 4);
                        std::memcpy(&bh, reinterpret_cast<const void*>(view + 44), 4);
                        if (bw > 0 && bh > 0 && ri.w >= bw && ri.h >= bh) {
                            uint32_t cur_mode = 0;
                            std::memcpy(&cur_mode, reinterpret_cast<const void*>(dlss_rt + 28), 4);
                            if (cur_mode != 0) {
                                const uint32_t zero32 = 0;
                                const uint8_t one8 = 1;
                                const uint32_t ubw = static_cast<uint32_t>(bw);
                                const uint32_t ubh = static_cast<uint32_t>(bh);
                                std::memcpy(reinterpret_cast<void*>(dlss_rt + 28), &zero32, 4);
                                std::memcpy(reinterpret_cast<void*>(dlss_rt + 48), &ubw, 4);
                                std::memcpy(reinterpret_cast<void*>(dlss_rt + 52), &ubh, 4);
                                std::memcpy(reinterpret_cast<void*>(dlss_rt + 64), &one8, 1);
                                uint64_t rtmgr = 0;
                                std::memcpy(&rtmgr, reinterpret_cast<const void*>(dlss_rt + 8), 8);
                                if (rtmgr && nxrt::mem::is_mapped(rtmgr + 2316, 4)) {
                                    std::memcpy(reinterpret_cast<void*>(rtmgr + 2316), &zero32, 4);
                                }
                            }
                        }
                    }
                }
            }
        }
        if (upscaler_is_spatial()) {
            const uint64_t out = c->x[8];
            if (out && nxrt::mem::is_mapped(out, 8)) {
                const uint64_t zero = 0;
                std::memcpy(reinterpret_cast<void*>(out), &zero, 8);
            }
            return 1;
        }
        return 0;
    });
    if (mode <= 0) return;
    if (mode == 1) {
        nxrt::hook_add_entry(main_base + 0x84d230, [](::Ctx* c, uint64_t, void*) -> int {
            if (!is_main_view(render_pointer(c->x[0], 8))) return 0;
            c->x[0] = 0;
            return 1;
        });
        nxrt::hook_add_entry(main_base + 0x85f090, [](::Ctx* c, uint64_t, void*) -> int {
            if (!is_main_view_object(render_base, c->x[0])) return 0;
            c->x[2] = 0;
            return 0;
        });
        nxrt::hook_add_entry(main_base + 0x85f3c0, [](::Ctx* c, uint64_t, void*) -> int {
            const uint64_t obj = c->x[0];
            if (!is_main_view_object(render_base, obj)) return 0;
            if (obj && nxrt::mem::is_mapped(obj + 0x58c, 8)) {
                const float one = 1.0f;
                std::memcpy(reinterpret_cast<void*>(obj + 0x58c), &one, 4);
                std::memcpy(reinterpret_cast<void*>(obj + 0x590), &one, 4);
            }
            return 1;
        });
    } else if (mode == 2) {
        // When native_w x native_h == base (3840x2160), f_71008442e0 sets [fb+440]=0 (render==base),
        // causing f_710084d230 to return 0 and the tonemapper to write into t10 instead of the DLSS
        // input RT (t54), leaving DLSS reading a black t54. Keep f_710084d230 returning 1 so the
        // tonemapper always feeds DLSS cleanly, including at true native 4K (3840x2160).
        nxrt::hook_add_entry(main_base + 0x84d230, [](::Ctx* c, uint64_t, void*) -> int {
            if (!is_main_view(render_pointer(c->x[0], 8))) return 0;
            c->x[0] = 1;
            return 1;
        });
        // Keep DLSS/FSR slot active and let 0x85f090 execute normally (including 0x85ee70 state sync and
        // half-res scale copies at +0x5a0/+0x5a8), feeding it our locked target scale via dynres (+0x24/+0x28).
        nxrt::hook_add_entry(main_base + 0x85f090, [](::Ctx* c, uint64_t, void*) -> int {
            const uint64_t obj = c->x[0];
            const uint64_t dynres = c->x[1];
            const int32_t bw = static_cast<int32_t>(c->x[3]);
            const int32_t bh = static_cast<int32_t>(c->x[4]);
            if (!obj || bw <= 0 || bh <= 0 || !is_main_view_object(render_base, obj) ||
                !nxrt::mem::is_mapped(obj + 0x57c, 0x40)) return 0;
            const int32_t tw = (std::min)(bw, ri.w) & ~1;
            const int32_t th = (std::min)(bh, ri.h) & ~1;
            const float sx = static_cast<float>(tw) / static_cast<float>(bw);
            const float sy = static_cast<float>(th) / static_cast<float>(bh);
            const uint8_t one_b = 1;
            const float one_f = 1.0f;
            std::memcpy(reinterpret_cast<void*>(obj + 0x57e), &one_b, 1);
            std::memcpy(reinterpret_cast<void*>(obj + 0x584), &sx, 4);
            std::memcpy(reinterpret_cast<void*>(obj + 0x588), &sy, 4);
            std::memcpy(reinterpret_cast<void*>(obj + 0x598), &one_f, 4);
            std::memcpy(reinterpret_cast<void*>(obj + 0x59c), &one_f, 4);
            c->x[2] = 1;
            if (dynres && nxrt::mem::is_mapped(dynres, 0x44)) {
                const uint32_t zero_w = 0;
                const uint32_t preset3 = 3;
                std::memcpy(reinterpret_cast<void*>(dynres + 0x00), &one_b, 1);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x24), &sx, 4);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x28), &sy, 4);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x38), &zero_w, 4);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x3c), &zero_w, 4);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x40), &preset3, 4);
            }
            return 0;
        });
        // Lock dynres::update (0x7b8b30) so heavy scenes (e.g. Gormott) never step [dynres+0x38] (0..4)
        // or toggle U_POST ENABLE_SHARPEN/ENABLE_SAMPLE_BLOOM shader permutations mid-frame.
        nxrt::hook_add_entry(main_base + 0x7b8b30, [](::Ctx* c, uint64_t, void*) -> int {
            const uint64_t dynres = c->x[0];
            if (dynres && nxrt::mem::is_mapped(dynres, 0x44)) {
                const uint8_t one_b = 1;
                const uint32_t zero_w = 0;
                const uint32_t preset3 = 3;
                std::memcpy(reinterpret_cast<void*>(dynres + 0x00), &one_b, 1);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x38), &zero_w, 4);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x3c), &zero_w, 4);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x40), &preset3, 4);
            }
            return 1;
        });
        // Ensure nvn_dlss::getPresetInputSize (0x8eab90) returns native_w x native_h even on Frame 1
        // (when 0x844ad0 queries mode_idx=7 -> 1920x1080), so secondary RTs [x27+0x190..0x1b0] match
        // the 2560x1440 primary RTs and preserve NVN memory-pool VkImage aliasing.
        nxrt::hook_add_entry(main_base + 0x8eab90, [](::Ctx* c, uint64_t, void*) -> int {
            if (!is_main_view(render_context(render_base))) return 0;
            const uint64_t out = c->x[1];
            const int32_t bw = static_cast<int32_t>(c->x[3]);
            const int32_t bh = static_cast<int32_t>(c->x[4]);
            if (out && bw > 0 && bh > 0 && nxrt::mem::is_mapped(out, 8)) {
                const int32_t tw = (std::min)(bw, ri.w) & ~1;
                const int32_t th = (std::min)(bh, ri.h) & ~1;
                std::memcpy(reinterpret_cast<void*>(out), &tw, 4);
                std::memcpy(reinterpret_cast<void*>(out + 4), &th, 4);
                return 1;
            }
            return 0;
        });
        nxrt::hook_add_entry(main_base + 0x85f3c0, [](::Ctx* c, uint64_t, void*) -> int {
            const uint64_t obj = c->x[0], pw = c->x[1], ph = c->x[2];
            if (!is_main_view_object(render_base, obj)) return 0;
            if (pw && ph && nxrt::mem::is_mapped(pw, 4) && nxrt::mem::is_mapped(ph, 4)) {
                int32_t bw = 0, bh = 0;
                std::memcpy(&bw, reinterpret_cast<const void*>(pw), 4);
                std::memcpy(&bh, reinterpret_cast<const void*>(ph), 4);
                if (bw <= 0 || bh <= 0) return 0;
                const int32_t tw = (std::min)(bw, ri.w) & ~1;
                const int32_t th = (std::min)(bh, ri.h) & ~1;
                std::memcpy(reinterpret_cast<void*>(pw), &tw, 4);
                std::memcpy(reinterpret_cast<void*>(ph), &th, 4);
                if (obj && nxrt::mem::is_mapped(obj + 0x58c, 8)) {
                    const float sx = static_cast<float>(tw) / static_cast<float>(bw);
                    const float sy = static_cast<float>(th) / static_cast<float>(bh);
                    std::memcpy(reinterpret_cast<void*>(obj + 0x58c), &sx, 4);
                    std::memcpy(reinterpret_cast<void*>(obj + 0x590), &sy, 4);
                }
            }
            return 1;
        });
        nxrt::hook_add_inline(main_base + 0x7cfc2c, [](::Ctx* c, uint64_t, void*) {
            if (!is_main_view(c->x[19])) return;
            // s0 was 0.5f; override to native_w / base_w (e.g. 2560/3840 = 0.6667f, or 1.0f at 1:1 native).
            const uint64_t view = render_pointer(c->x[19], 0x5e0);
            int32_t dims[2] = {};
            if (view) nxrt::mem::copy_from_guest(dims, view + 40, sizeof dims);
            const float denom = dims[0] > 0 ? static_cast<float>(dims[0]) : 3840.0f;
            c->v[0].f[0] = (std::min)(1.0f, static_cast<float>(ri.w) / denom);
        });
    }
    if (ri.adaptive_w) {
        nxrt::hook_add_entry(main_base + 0xbbb0c0, [](::Ctx* c, uint64_t, void*) -> int {
            const uint64_t camera = c->x[0];
            if (!camera) return 0;
            const float target = static_cast<float>(ri.adaptive_w) / ri.adaptive_h;
            for (uint64_t offset : {0x80u, 0x78u}) {
                uint64_t info = 0;
                float aspect = 0;
                if (nxrt::mem::copy_from_guest(&info, camera + offset, sizeof info) && info &&
                    nxrt::mem::copy_from_guest(&aspect, info + 0x200, sizeof aspect) &&
                    aspect >= 1.70f && aspect <= 1.85f)
                    nxrt::mem::copy_to_guest(info + 0x200, &target, sizeof target);
            }
            return 0;
        });
    }
    if (ri.from_quality) {
        NXLOG_I("xc2", "native_res: armed mode %lld from [upscale] render_quality=%s (target %dx%d, res_class %lld)",
                static_cast<long long>(mode), ri.quality_key, ri.w, ri.h, static_cast<long long>(rcls));
    } else {
        NXLOG_I("xc2", "native_res: armed mode %lld (target %dx%d)", static_cast<long long>(mode), ri.w, ri.h);
    }
}

inline void arm_frame_boundary(uint64_t main_base, void (*on_boundary)() = nullptr) {
    if (!nxrt::config_get_bool("xc2", "frame_boundary", true)) return;
    nxrt::hook_add_entry(main_base + 0xb8eaa0, [](Ctx*, uint64_t, void* user) -> int {
        if (auto tick = reinterpret_cast<void (*)()>(user)) tick();
        return 0;
    }, reinterpret_cast<void*>(on_boundary));
}

inline void install_retail_main_hooks(uint64_t main_base, nxrt::FrameLimiter* limiter = nullptr,
                                      void (*on_boundary)() = nullptr, int window_w = 0, int window_h = 0) {
    arm_frame_rate(main_base, limiter);
    arm_native_res(main_base, window_w, window_h);
    arm_frame_boundary(main_base, on_boundary);
}
}  // namespace xc2
