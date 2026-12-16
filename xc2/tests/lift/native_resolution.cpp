// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/xc2_hooks_301.h"
#include "test_framework.h"

NXTEST_GROUP(native_resolution)

namespace {
template<class T>
T& field(uint64_t addr) { return *reinterpret_cast<T*>(addr); }

struct Dimensions {
    uint32_t rw, rh, bw, bh;
    bool operator==(const Dimensions&) const = default;
};

void check_viewport(Dimensions expected, bool bypass) {
    const auto vp = nxrt::nvn::game_viewport_info();
    CHECK_EQ(vp.render_w, expected.rw);
    CHECK_EQ(vp.render_h, expected.rh);
    CHECK_EQ(vp.base_w, expected.bw);
    CHECK_EQ(vp.base_h, expected.bh);
    CHECK(vp.apply_present_crop);
    CHECK_EQ(vp.dlss_bypassed, bypass);
}

void exercise(int mode, uint32_t w, uint32_t h) {
    for (const char* var : {"NXRT_XC2_NATIVE_RES", "NXRT_XC2_NATIVE_W", "NXRT_XC2_NATIVE_H", "NXRT_XC2_RES_CLASS",
                            "NXRT_XC2_ULTRAWIDE", "NXRT_AM_RESOLUTION", "NXRT_UPSCALE_RENDER_QUALITY",
                            "NXRT_UPSCALE_LOCK_RENDER_SIZE", "NXRT_DLSS_UPSCALER", "XC2_RENDER_SIZE_PIN"})
        unsetenv(var);
    nxrt::config_clear();
    nxrt::config_set("xc2", "native_res", std::to_string(mode).c_str());
    nxrt::config_set("upscale", "lock_render_size", "1");
    nxrt::config_set("dlss", "upscaler", "taau");

    // Sparse synthetic main image and guest objects. No module, window or GPU required.
    const uint64_t base = nxrt::mem::alloc_kernel(0x1200000);
    REQUIRE(base);
    const uint64_t ctx = base + 0x1000, mgr = base + 0x3000, dlss = base + 0x4000;
    const uint64_t view = base + 0x5000, primary = base + 0x6000, preview = base + 0x7000;
    const uint64_t dynres = base + 0x8000, out = base + 0x9000;
    field<uint64_t>(base + 0x11c4090) = ctx;
    field<uint64_t>(ctx + 0x120) = primary;
    field<uint64_t>(ctx + 0x5e0) = view;
    field<uint64_t>(mgr + 8) = ctx;
    field<uint64_t>(mgr + 2336) = dlss;
    field<uint64_t>(dlss) = ctx;
    field<uint64_t>(dlss + 8) = mgr;
    auto& slot = field<uint32_t>(ctx + 0x1d54);
    auto& dims = field<Dimensions>(view + 0x18);
    auto& scale = field<float>(mgr + 0x928);
    auto& path = field<uint32_t>(mgr + 2316);
    auto& dlss_mode = field<uint32_t>(dlss + 28);
    auto& output_w = field<uint32_t>(dlss + 48);
    auto& output_h = field<uint32_t>(dlss + 52);
    auto& direct = field<uint8_t>(dlss + 64);
    xc2::arm_native_res(base, w, h);
    Ctx c{};
    auto enter = [&](uint64_t pc, uint64_t x0) {
        c.x[0] = x0;
        return nx_hook_entry(&c, base + pc);
    };
    auto rebuild = [&](uint32_t index, Dimensions size) {
        slot = index;
        dims = size;
        // The jitter and inline scale helpers use a separate base-size pair.
        field<uint32_t>(view + 40) = size.bw;
        field<uint32_t>(view + 44) = size.bh;
        scale = 0.25f;
        path = dlss_mode = 3;
        output_w = output_h = direct = 0;
        CHECK_EQ(enter(0x844120, mgr), 0);
    };
    auto check_preset = [&](bool active) {
        c.x[1] = out;
        c.x[3] = 3840;
        c.x[4] = 2160;
        field<uint32_t>(out) = field<uint32_t>(out + 4) = 0;
        CHECK_EQ(enter(0x8eab90, dlss), active);
        CHECK_EQ(field<uint32_t>(out), active ? w : 0u);
        CHECK_EQ(field<uint32_t>(out + 4), active ? h : 0u);
        c.x[19] = ctx;
        c.v[0].f[0] = 0.25f;
        nx_site_inline(&c, base + 0x7cfc2c);
        CHECK_EQ(c.v[0].f[0], active ? 1.f : 0.25f);
    };

    const Dimensions main{mode ? w : 1280, mode ? h : 720, w, h};
    rebuild(0, mode ? main : Dimensions{960, 540, w, h});
    CHECK(dims == main);
    check_viewport(main, mode == 1);
    if (mode == 2) {
        CHECK_EQ(scale, 1.f);
        CHECK_EQ(path, 0u);
        CHECK_EQ(dlss_mode, 0u);
        CHECK_EQ(output_w, w);
        CHECK_EQ(output_h, h);
        CHECK_EQ(direct, 1);
    }
    for (Dimensions size : {Dimensions{2560, 1440, 3840, 2160}, Dimensions{480, 360, 640, 480}}) {
        rebuild(2, size);
        check_viewport(main, mode == 1);
        CHECK(dims == size);
        CHECK_EQ(enter(0x83f660, dlss), 0);
        CHECK_EQ(scale, 0.25f);
        CHECK_EQ(path, 3u);
        CHECK_EQ(dlss_mode, 3u);
        CHECK_EQ(output_w, 0u);
        CHECK_EQ(output_h, 0u);
        CHECK_EQ(direct, 0);
    }
    if (mode) {
        CHECK_EQ(enter(0x84d230, mgr), 0);
        CHECK_EQ(c.x[0], mgr);
        // A secondary slot can reference the primary object. A preview object
        // can also be processed after the engine has already switched back.
        auto check_object = [&](uint64_t obj, bool active) {
            c.x[1] = dynres;
            c.x[2] = 7;
            c.x[3] = 3840;
            c.x[4] = 2160;
            CHECK_EQ(enter(0x85f090, obj), 0);
            CHECK_EQ(c.x[2], active ? mode - 1 : 7);
            CHECK_EQ(field<uint8_t>(obj + 0x57e), active && mode == 2);
            CHECK_EQ(field<uint8_t>(dynres), active && mode == 2);
            c.x[1] = out;
            c.x[2] = out + 4;
            field<uint32_t>(out) = 3840;
            field<uint32_t>(out + 4) = 2160;
            CHECK_EQ(enter(0x85f3c0, obj), active);
            CHECK_EQ(field<uint32_t>(out), active && mode == 2 ? w : 3840);
            CHECK_EQ(field<uint32_t>(out + 4), active && mode == 2 ? h : 2160);
            CHECK_EQ(field<float>(obj + 0x58c), active ? (mode == 2 ? w / 3840.f : 1.f) : 0.f);
        };
        check_object(primary, false);
        if (mode == 2) check_preset(false);
        slot = 0;
        check_object(preview, false);
        check_object(primary, true);
        CHECK_EQ(enter(0x84d230, mgr), 1);
        CHECK_EQ(c.x[0], mode - 1);
    }

    // The next display rebuild must publish even if the render size changed.
    const Dimensions next{mode ? 960u : w, mode ? 540u : h, w, h};
    rebuild(0, next);
    check_viewport(next, mode == 1);
    if (mode == 2) {
        CHECK_EQ(scale, 1.f);
        path = dlss_mode = 3;
        CHECK_EQ(enter(0x83f660, dlss), 0);
        CHECK_EQ(path, 0u);
        CHECK_EQ(dlss_mode, 0u);
        check_preset(true);
        field<uint32_t>(out) = 0;
        c.x[2] = out + 4;
        CHECK_EQ(enter(0x85f3c0, primary), 0);
        const Dimensions scaled{w, h, 3840, 2160};
        rebuild(0, scaled);
        check_viewport(scaled, false);
        CHECK_EQ(scale, w / 3840.f);
        const Dimensions small{640, 360, 640, 360};
        rebuild(0, small);
        check_viewport(small, false);
        rebuild(0, {640, 360, 0, 0});
        check_viewport(small, false);
        CHECK_EQ(scale, 0.25f);
    }
    nxrt::hooks_clear();
    nxrt::mem::shutdown();
}
}

NXTEST(pinned) { exercise(0, 1920, 1080); }
NXTEST(bypassed) { exercise(1, 1920, 1080); }
NXTEST(standard) { exercise(2, 1920, 1080); }
NXTEST(tall) { exercise(2, 1920, 1200); }
NXTEST(ultrawide) { exercise(2, 3440, 1440); }
