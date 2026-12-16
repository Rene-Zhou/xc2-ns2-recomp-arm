// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/xc2_modules.h"
#include "../../src/xc2_hooks_301.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/ftrace.h"
#include "nxrt/dispatch.h"
#include "nxrt/hooks.h"
#include "nxrt/kernel.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"
#include "nxrt/svc.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <thread>
#include <vector>
#include <signal.h>
#ifdef XC2_NATIVE_GRAPHICS
#include "nxrt/platform.h"
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_rect.h>
namespace xc2 {
SDL_Point initial_window_size(SDL_Point configured, SDL_Point saved, SDL_Rect bounds, SDL_Rect usable, float density);
}
#endif

extern "C" int xc2_rt_main(int argc, char** argv);

bool check_render_intent() {
    for (const char* var : {"NXRT_XC2_NATIVE_RES", "NXRT_XC2_NATIVE_W", "NXRT_XC2_NATIVE_H", "NXRT_XC2_RES_CLASS",
                            "NXRT_XC2_ULTRAWIDE", "NXRT_AM_RESOLUTION", "NXRT_UPSCALE_RENDER_QUALITY",
                            "NXRT_UPSCALE_LOCK_RENDER_SIZE", "NXRT_GFX_RENDER_SCALE", "NXRT_GFX_OUTPUT_SCALE",
                            "XC2_RENDER_SIZE_PIN"}) {
        unsetenv(var);
    }
    struct Entry { const char* s; const char* k; const char* v; };
    auto expect = [](std::initializer_list<Entry> cfg, int win_w, int win_h, int64_t mode, int64_t rcls,
                     int32_t w, int32_t h, int32_t aw, int32_t ah, bool from_q) {
        nxrt::config_clear();
        for (const auto& e : cfg) nxrt::config_set(e.s, e.k, e.v);
        const auto got = xc2::retail_301::resolve_xc2_render_intent(win_w, win_h);
        if (got.mode != mode || got.rcls != rcls || got.w != w || got.h != h ||
            got.adaptive_w != aw || got.adaptive_h != ah || got.from_quality != from_q) {
            std::fprintf(stderr,
                         "render-intent(%dx%d): got mode=%lld rcls=%lld %dx%d adaptive=%dx%d fq=%d, "
                         "expected mode=%lld rcls=%lld %dx%d adaptive=%dx%d fq=%d\n",
                         win_w, win_h, static_cast<long long>(got.mode), static_cast<long long>(got.rcls),
                         got.w, got.h, got.adaptive_w, got.adaptive_h, got.from_quality ? 1 : 0,
                         static_cast<long long>(mode), static_cast<long long>(rcls),
                         w, h, aw, ah, from_q ? 1 : 0);
            return false;
        }
        return true;
    };
    return expect({}, 0, 0, 0, 0, 1920, 1080, 0, 0, false)
        && expect({{"am", "resolution", "1920x1080"}}, 960, 540, 2, 3, 1920, 1080, 0, 0, false)
        && expect({}, 2560, 1440, 2, 2, 2560, 1440, 0, 0, false)
        && expect({}, 1920, 1080, 2, 3, 1920, 1080, 0, 0, false)
        && expect({{"am", "resolution", "1920x1080"}, {"upscale", "render_quality", "quality"}},
                  1920, 1080, 2, 3, 1280, 720, 0, 0, true)
        && expect({{"am", "resolution", "1920x1080"}, {"upscale", "render_quality", "console"}},
                  1920, 1080, 0, 3, 1920, 1080, 0, 0, false)
        && expect({{"am", "resolution", "1920x1080"}, {"xc2", "native_res", "0"}},
                  1920, 1080, 0, 3, 1920, 1080, 0, 0, false)
        && expect({{"am", "resolution", "1920x1080"}, {"xc2", "res_class", "0"}},
                  1920, 1080, 0, 0, 1920, 1080, 0, 0, false)
        && expect({{"am", "resolution", "3840x2160"}}, 3840, 2160, 0, 0, 3840, 2160, 0, 0, false)
        && expect({}, 3440, 1440, 2, 2, 3440, 1440, 3440, 1440, false);
}

namespace {
namespace fs = std::filesystem;
constexpr uint64_t rtld = 0x7700000000, sdk = 0x7500000000;
constexpr uint64_t main_base = 0x7100000000;
constexpr uint32_t ok = 42;
std::string_view mode;
unsigned teardown_calls, boundary_calls;
void teardown(Ctx*) { ++teardown_calls; }
void boundary() { ++boundary_calls; }

#ifdef XC2_NATIVE_GRAPHICS
bool check_window_sizes() {
    struct Case {
        SDL_Point configured, saved;
        SDL_Rect bounds, usable;
        float density;
        SDL_Point expected;
    };
    const SDL_Rect desktop{0, 0, 2560, 1440}, usable{0, 24, 2560, 1360};
    const Case cases[] = {
        {{}, {}, {0, 0, 3840, 2160}, {0, 30, 3840, 2070}, 1, {2560, 1440}},
        {{}, {}, desktop, usable, 2, {1280, 720}},
        {{}, {}, desktop, usable, 1.5f, {1706, 960}},
        {{}, {}, {0, 0, 5120, 2160}, {0, 24, 5120, 2050}, 2, {1706, 720}},
        {{}, {}, {0, 0, 800, 600}, {0, 24, 800, 560}, 1, {704, 528}},
        {{}, {}, desktop, {0, 0, 1536, 1440}, 1, {1536, 864}},
        {{300, 200}, {1600, 900}, desktop, usable, 2, {300, 200}},
        {{1920, 0}, {2000, 1200}, desktop, usable, 2, {2000, 1200}},
        {{}, {320, 239}, desktop, usable, 2, {1280, 720}},
        {{}, {}, {}, {}, 0, {1280, 720}},
    };
    for (const auto& c : cases) {
        const auto size = xc2::initial_window_size(c.configured, c.saved, c.bounds, c.usable, c.density);
        if (size.x != c.expected.x || size.y != c.expected.y) {
            std::fprintf(stderr, "window %dx%d, expected %dx%d\n", size.x, size.y, c.expected.x, c.expected.y);
            return false;
        }
    }
    return true;
}
#endif

bool check_main_hooks() {
    const bool ini = mode == "ini";
    using nxrt::HookKind;
    if (nxrt::hook_count_at(main_base + 0xb78f80, HookKind::Entry) != (ini ? 1 : 0) ||
        nxrt::hook_count_at(sdk + 0x16dcc0, HookKind::Entry) != (ini ? 1 : 0)) return false;
    if (mode == "defaults")
        return !nxrt::fn_lookup(main_base + 0xba1320) && !nxrt::hook_count_at(main_base + 0xb8eaa0, HookKind::Entry);
    const auto cam_hook = main_base + 0xbbb0c0;
    if (mode == "ultrawide" || mode == "tall") {
        const bool tall = mode == "tall";
        const int w = tall ? 1920 : 3840, h = tall ? 1200 : 1080;
        const auto* dims = reinterpret_cast<const uint32_t*>(main_base + 0xc346cc);
        if (dims[0] != w || dims[1] != h || nxrt::hook_count_at(cam_hook, HookKind::Entry) != 1) return false;
        Ctx ctx{};
        if (nx_hook_entry(&ctx, main_base + 0x8d9ce0) != 1 || ctx.x[0] != 2) return false;
        const uint64_t camera = nxrt::mem::alloc_kernel(0x1000);
        if (!camera) return false;
        const uint64_t info = camera + 0x100;
        *reinterpret_cast<uint64_t*>(camera + (tall ? 0x78 : 0x80)) = info;
        auto& aspect = *reinterpret_cast<float*>(info + 0x200);
        ctx.x[0] = camera;
        aspect = 1.0f;
        if (nx_hook_entry(&ctx, cam_hook) || aspect != 1.0f) return false;
        aspect = 16.0f / 9;
        return !nx_hook_entry(&ctx, cam_hook) && std::fabs(aspect - static_cast<float>(w) / h) < 1e-6f;
    }
    if (nxrt::hook_count_at(cam_hook, HookKind::Entry)) return false;
    if (nxrt::hook_count_at(main_base + 0xb8eaa0, HookKind::Entry) != (ini ? 1 : 0)) return false;

    Ctx c{};
    const auto period = nxrt::fn_lookup(main_base + 0xba1320);
    if (!period) return false;
    c.x[30] = main_base + 0xb8eb4c;
    period(&c);
    int fps = ini ? 120 : 90;
#ifdef XC2_NATIVE_GRAPHICS
    // The CLI fixture starts in a real-time cutscene. Wait for the poller using the
    // actual PlayerGraphics limiter to apply its cap, even without a Vulkan window.
    if (!ini) {
        fps = 30;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::fabs(c.v[0].f[0] - 1.f / 60) > 1e-6f && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            period(&c);
        }
    }
#endif
    // The guest interval starts at two. The ini case explicitly overrides it to one.
    if (std::fabs(c.v[0].f[0] - 1.f / (fps * (ini ? 1 : 2))) > 1e-6f ||
        *reinterpret_cast<int32_t*>(main_base + 0xe95460) != (ini ? 1 : 2)) return false;
    // Repeated calls read the live interval, including across guest permission changes.
    if (ini) {
        const uint64_t addr = main_base + 0xe95460;
        constexpr auto bytes = nxrt::mem::kPage;
        auto protect = [&](uint32_t perm) {
            Ctx svc{};
            svc.x[0] = addr & ~(bytes - 1);
            svc.x[1] = bytes;
            svc.x[2] = perm;
            nxrt::svc_dispatch(&svc, 2);
            return svc.x[0] == 0;
        };
        *reinterpret_cast<int32_t*>(addr) = 3;
        if (!protect(1)) return false;
        period(&c);
        if (std::fabs(c.v[0].f[0] - 1.f / (fps * 3)) > 1e-6f || !protect(3)) return false;
        period(&c);
        if (*reinterpret_cast<int32_t*>(addr) != 1) return false;
    }
    if (nx_hook_entry(&c, main_base + 0x8d9ce0) != 1 || c.x[0] != (ini ? 2 : 0)) return false;
    const uint32_t* dims = reinterpret_cast<const uint32_t*>(main_base + 0xc346cc);
    if (dims[0] != (ini ? 1920 : 2560) || dims[1] != (ini ? 1080 : 1440)) return false;
    if (nx_hook_entry(&c, main_base + 0x84d230) != 1 || c.x[0] != (ini ? 1 : 0)) return false;
    uint64_t jitter = UINT64_MAX;
    c.x[0] = 0;
    c.x[8] = reinterpret_cast<uint64_t>(&jitter);
    if (nx_hook_entry(&c, main_base + 0x83f660) != (ini ? 1 : 0) || jitter != (ini ? 0 : UINT64_MAX)) return false;
    const uint64_t bank = nxrt::mem::alloc_kernel(0x2000);
    if (!bank) return false;
    c.x[0] = bank;
    // A manager without a view has no display dimensions to override.
    auto& scale = *reinterpret_cast<float*>(bank + 0x928);
    scale = 0.25f;
    if (nx_hook_entry(&c, main_base + 0x844120) != 0 || scale != 0.25f) return false;
    for (const auto offset : {0x821b40, 0x822570, 0x822600}) {
        auto& counter = *reinterpret_cast<uint16_t*>(bank + (offset == 0x822600 ? 4182 : 4184));
        counter = 3;
        nxrt::dispatch_call(&c, main_base + offset);
        if (counter != (fps > 60 ? 2 : 3)) return false;
    }
    xc2::arm_frame_boundary(main_base, boundary);
    if (nx_hook_entry(&c, main_base + 0xb8eaa0) || boundary_calls != (ini ? 1 : 0)) return false;
    return teardown_calls == 3 && nxrt::config_get_str("nvn", "mirror_capture") == "off" &&
        nxrt::config_get_str("nvn", "snapshot_instances") == "auto" &&
        nxrt::config_get_str("nvn", "present_ahead") == "auto" &&
        nxrt::config_get_str("nvn", "mirror_gfx_storage_writeback") == "0" &&
        nxrt::config_get_str("nvn", "early_fragment_tests") == "early";
}

bool check_page(Ctx* c, uint64_t addr, uint32_t state, uint32_t perm) {
    struct { uint64_t addr, size; uint32_t state, attr, perm, refs[3]; } info{};
    c->x[0] = reinterpret_cast<uint64_t>(&info);
    c->x[2] = addr;
    nxrt::svc_dispatch(c, 6);
    return !c->x[0] && info.addr == addr && info.size == nxrt::mem::kPage
        && info.state == state && info.perm == perm;
}

void guest_entry(Ctx* c) {
    namespace mem = nxrt::mem;
    if (mode == "diagnostics") {
        c->x[30] = rtld + 4;
        nxrt::ft::mark("synthetic-guest", 42);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        do {
            nxrt::diag_frame_tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::ifstream("soak.jsonl").peek() == EOF && std::chrono::steady_clock::now() < deadline);
        c->x[0] = ok;
        return;
    }
    if (mode.starts_with("signal-")) {
#ifdef XC2_NATIVE_GRAPHICS
        if (mode == "signal-headless" && !SDL_InitSubSystem(SDL_INIT_AUDIO)) std::_Exit(1);
        if (mode == "signal-sigint") {
            int width, height;
            nxrt::platform::pixel_size(&width, &height);
            if (width <= 0 || height <= 0 || height > 1440) {
                std::fprintf(stderr, "unexpected automatic drawable size %dx%d\n", width, height);
                std::_Exit(1);
            }
        }
#endif
        if (mode == "signal-ignored") {
            struct sigaction action{};
            if (sigaction(SIGINT, nullptr, &action) || action.sa_handler != SIG_IGN) std::_Exit(1);
        }
        nxrt::ft::mark("signal-fixture", 17);
        std::puts("signal fixture ready");
        std::fflush(stdout);
        // Exercise the window thread's blocked-wait pump, without a guest frame.
        nxrt::kernel::sleep_ns(5'000'000'000);
        std::fprintf(stderr, "guest sleep finished without signal termination\n");
        std::_Exit(1);
    }
    const bool defaults = mode == "defaults";
    auto path = [&](const char* key, const char* value) {
        return nxrt::config_get_str("fs", key) == fs::absolute(value).string();
    };
    bool config = nxrt::config_get_int("nvn", "gob_switch1") == (defaults ? 1 : 0)
        && nxrt::config_get_int("nvn", "present_interval_hz") == (defaults ? 30 : 60)
        && nxrt::config_get_int("process", "program_id") == (defaults ? 0x0100E95004038000LL : 123)
        && path("romfs", defaults ? "romfs" : mode == "cli" ? "cli-romfs" : "ini-romfs")
        && nxrt::config_get_str("aoc", "dir") == (defaults ? fs::absolute("dlc").string() :
                                                  mode == "cli" ? "env-dlc" : "ini-dlc")
        && path("save_dir", defaults ? "save" : "env-save");
    bool pages = check_page(c, rtld, mem::kMemCode, 5) && check_page(c, rtld + 0x2000, mem::kMemCode, 1)
        && check_page(c, rtld + 0x3000, mem::kMemCodeData, 3);
    bool hooks = check_main_hooks() && nx_hook_entry(c, rtld + 0x1470) == 1 && *reinterpret_cast<uint32_t*>(rtld + 0x3000) == 1
        && nx_spin_hook && nxrt::hle_lookup("_ZN2nn2os13LockBusyMutexEPNS0_13BusyMutexTypeE")
        && nxrt::hle_lookup("_ZN2nn5codec5video10InitializeEv") && nxrt::hle_lookup("_ZN2nn5codec5video8FinalizeEv")
        && nxrt::hle_lookup("_ZN2nn4nifm31HandleNetworkRequestErrorResultEv")
        && nxrt::hle_lookup("_ZN2nn4nifm17NetworkConnection31HandleNetworkRequestErrorResultEv")
        && nxrt::hle_lookup("_ZN2nn3hid6detail13GetNpadStatesEPiPNS0_16NpadFullKeyStateEiRKj");
    // The guest dynamic linker seals the 4 KiB data segment after setting the flag.
    c->x[0] = rtld + 0x3000;
    c->x[1] = mem::kPage;
    c->x[2] = 1;
    nxrt::svc_dispatch(c, 2);
    pages = !c->x[0] && pages && check_page(c, rtld + 0x3000, mem::kMemCodeData, 1);
    if (!(config && pages && hooks))
        std::fprintf(stderr, "boot checks: config=%d pages=%d hooks=%d\n", config, pages, hooks);
    c->x[0] = config && pages && hooks ? ok : 1;
}

// rtld and sdk share one Apple Silicon host page between all three segments.
// The synthetic main places the mode table, interval and cutscene flag at their hook offsets.
void write_nso(const fs::path& path, bool gameplay = false) {
    const uint32_t rodata_size = gameplay ? 0x4000 : 4;
    constexpr uint32_t flag_offset = 0xedf1a0 - 0xe95460;
    const uint32_t data_size = gameplay ? flag_offset + 1 : 4;
    std::vector<char> nso(0x104 + rodata_size + data_size);
    std::memcpy(nso.data(), "NSO0", 4);
    const uint32_t offsets[] = {0, gameplay ? 0xc34000u : 0x2000u, gameplay ? 0xe95460u : 0x3000u};
    const uint32_t file_offsets[] = {0x100, 0x104, 0x104 + rodata_size};
    const uint32_t sizes[] = {4, rodata_size, data_size};
    for (uint32_t i = 0; i < 3; ++i) {
        const uint32_t segment[] = {file_offsets[i], offsets[i], sizes[i]};
        std::memcpy(nso.data() + 0x10 + i * 16, segment, sizeof segment);
    }
    if (gameplay) {
        const uint32_t dims[] = {2560, 1440};
        const int32_t interval = 2;
        std::memcpy(nso.data() + file_offsets[1] + 0x6cc, dims, sizeof dims);
        std::memcpy(nso.data() + file_offsets[2], &interval, sizeof interval);
        nso[file_offsets[2] + flag_offset] = mode == "cli";
    }
    std::ofstream(path, std::ios::binary).write(nso.data(), nso.size());
}
}

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    mode = argv[1];
    if (mode == "render-intent") return check_render_intent() ? 0 : 1;
#ifdef XC2_NATIVE_GRAPHICS
    if (mode == "window-size") return check_window_sizes() ? 0 : 1;
#endif
    fs::create_directories("exefs");
    fs::create_directories("dlc");
    for (auto name : {"NXRT_AOC_DIR", "NXRT_AOC_LIST", "NXRT_PROCESS_PROGRAM_ID", "NXRT_TITLE_PROGRAM_ID", "NXRT_INI"})
        unsetenv(name);
    if (mode == "cli") setenv("NXRT_AOC_DIR", "env-dlc", 1);
    if (mode == "ini") setenv("XC2_301_VAMM", "1", 1);
    else unsetenv("XC2_301_VAMM");
    write_nso("exefs/rtld");
    if (mode == "segments") {
        nxrt::svc_init();
        for (uint64_t base = 0x7000000000; base < nxrt::mem::kSdkBase; base += 1ull << 30) {
            if (!nxrt::mem::reserve_fixed(base, nxrt::mem::kAllocGranularity, "test range")) continue;
            if (!nxrt::mem::release_fixed(base)) return 1;
            if (!nxrt::module_load_nso_file("exefs/rtld", {.name="rtld", .base=base}) || !nxrt::module_link_all())
                return 1;
            Ctx c{};
            *reinterpret_cast<uint32_t*>(base + 0x3000) = 0x1234;
            const bool ok = check_page(&c, base, nxrt::mem::kMemCode, 5)
                && check_page(&c, base + 0x2000, nxrt::mem::kMemCode, 1)
                && check_page(&c, base + 0x3000, nxrt::mem::kMemCodeData, 3);
            c.x[0] = base + 0x3000;
            c.x[1] = nxrt::mem::kPage;
            c.x[2] = 1;
            nxrt::svc_dispatch(&c, 2);
            if (!ok || c.x[0] || !check_page(&c, base + 0x3000, nxrt::mem::kMemCodeData, 1)) return 1;
            if (*reinterpret_cast<uint32_t*>(base + 0x3000) != 0x1234) return 1;
            // Adjacent reprotectable blocks keep their distinct Horizon states.
            constexpr uint32_t alias_code_data = 9;
            nxrt::mem::vm_set(base + 0x2000, nxrt::mem::kPage, alias_code_data, 1);
            c.x[0] = base + 0x2000;
            c.x[1] = 2 * nxrt::mem::kPage;
            c.x[2] = 3;
            nxrt::svc_dispatch(&c, 2);
            return !c.x[0] && check_page(&c, base + 0x2000, alias_code_data, 3)
                && check_page(&c, base + 0x3000, nxrt::mem::kMemCodeData, 3) ? 0 : 1;
        }
        return 1;
    }
    setenv("NXRT_HID_NPAD_HLE", "1", 1);
    const bool signal_test = mode.starts_with("signal-");
    if (mode == "diagnostics") {
        std::ofstream("diagnostics.ini") << "[diag]\nhitch_summary_s=0.1\nhitch_ms=1\nsoak_csv=soak.jsonl\nsoak_interval_s=0.5\n"
            "[prof]\ntrace=frame.trace\ntrace_events=128\nsample_hz=100\nsample_out=profile.folded\n";
        fs::remove("soak.jsonl");
        fs::remove("profile.folded");
        fs::remove("frame.trace");
        setenv("NXRT_INI", "diagnostics.ini", 1);
    } else if (mode != "defaults" && !signal_test) {
        write_nso("exefs/sdk");
        write_nso("exefs/main", true);
        setenv("NXRT_INI", "custom.ini", 1);
        setenv("NXRT_FS_SAVE_DIR", fs::absolute("env-save").c_str(), 1);
        std::ofstream("custom.ini") << "[nvn]\ngob_switch1=0\npresent_interval_hz=60\n"
            "mirror_capture=off\n[process]\nprogram_id=123\n[fs]\nsave_dir=ini-save\nromfs=" << fs::absolute("ini-romfs").string()
            << "\n[aoc]\ndir=ini-dlc\n[xc2]\n" << (mode == "ini" ? "fps=120\nfps_interval=1\nnative_res=2\nnative_w=1920\nres_class=3\n"
                                               : (mode == "tall" || mode == "ultrawide") ? "ultrawide=auto\n"
                                               : "fps=90\ncutscene_fps=30\nfps_follow=0\nnative_res=1\nres_class=1\nframe_boundary=0\n")
            << (mode == "cli" ? "ultrawide=off\n" : "")
            << "[gfx]\nwindow_width=" << (mode == "tall" ? 1920 : mode == "ini" ? 1280 : 5120)
            << "\nwindow_height=" << (mode == "tall" ? 1200 : mode == "ini" ? 720 : 1440) << '\n'
            << "[dlss]\nupscaler=" << (mode == "ini" ? "spatial" : "taau") << '\n';
    }
    const FnEntry entry{rtld, guest_entry};
    const NxModule linker{.name="rtld", .index=0, .base=rtld, .text_end=rtld + 4, .fns=&entry, .nfns=1};
    const NxModule library{.name="sdk", .index=1, .base=sdk, .text_end=sdk + 4};
    const FnEntry ticks[] = {{main_base + 0x821b40, teardown}, {main_base + 0x822570, teardown}, {main_base + 0x822600, teardown}};
    const NxModule game{.name="main", .index=2, .base=main_base, .text_end=main_base + 0x822604, .fns=ticks, .nfns=3};
    const ModEntry modules[] = {{"rtld", &linker, &nxrt::kAbiVersion}, {"sdk", &library, &nxrt::kAbiVersion},
                                {"main", &game, &nxrt::kAbiVersion}};
    xc2_rt_set_modules(modules, mode == "defaults" || signal_test || mode == "diagnostics" ? 1 : 3);
    if (signal_test) {
        char program[] = "xc2_boot", exefs[] = "--exefs", folder[] = "exefs", gfx[] = "--gfx";
        char headless[] = "headless", window[] = "window";
        char* args[] = {program, exefs, folder, gfx, mode == "signal-headless" ? headless : window, nullptr};
        return xc2_rt_main(5, args);
    }
    char program[] = "xc2_boot", exefs[] = "--exefs", folder[] = "exefs", romfs[] = "--romfs", cli[] = "cli-romfs";
    char* args[] = {program, exefs, folder, romfs, cli, nullptr};
    if (xc2_rt_main(mode == "cli" ? 5 : 3, args) != ok) return 1;
    if (mode == "diagnostics") {
        auto contains = [](const char* file, const char* needle) {
            std::ifstream in(file);
            std::string line;
            while (std::getline(in, line)) if (line.find(needle) != line.npos) return true;
            std::fprintf(stderr, "%s missing %s\n", file, needle);
            return false;
        };
        nxrt::log_flush();
        return !nxrt::ft::on() && contains("soak.jsonl", "\"ft_p99\":") &&
            contains("frame.trace", "synthetic-guest") && contains("profile.folded", ";main;guest_lr_0x") &&
            contains("nxrt.log", "hitch: ") && contains("nxrt.log", "config: [memory] heap_section") ? 0 : 1;
    }
    return 0;
}
