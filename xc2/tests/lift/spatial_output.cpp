// SPDX-License-Identifier: GPL-3.0-or-later
#include "nvn_gpu_internal.h"
#include "gfx/nvn_app.h"
#include "nxrt/config.h"
#include "nxrt/gfx_tuning.h"
#include "nvn_spatial_output.h"
#include "test_framework.h"

#include <cstring>

NXTEST_GROUP(gfx_spatial_output)
using namespace nxrt;
using namespace nxrt::nvn::be::gpu;

NXTEST(retail_dispatch_selection) {
    constexpr VkExtent2D window{3840, 2160};
    for (const auto hash : {"0794aaf86ae7fd58", "6139946183e76e3d", "9d2efe26d94e3ac0"}) {
        for (const uint32_t id : {0x44050000u, 0x44050001u, 0x44050a31u})
            CHECK(bypass_turnip_spatial_output(VK_DRIVER_ID_MESA_TURNIP, id, spatial_output_shader(hash), window));
    }
    CHECK(!bypass_turnip_spatial_output(VK_DRIVER_ID_MESA_TURNIP, 0x44050000, spatial_output_shader("unrelated"), window));
    CHECK(!bypass_turnip_spatial_output(VK_DRIVER_ID_MESA_TURNIP, 0x44050000, true, {1920, 1080}));
    CHECK(!bypass_turnip_spatial_output(VK_DRIVER_ID_MESA_TURNIP, 0x07030001, true, window));
    CHECK(!bypass_turnip_spatial_output(VK_DRIVER_ID_MOLTENVK, 0x44050000, true, window));
    CHECK(!bypass_turnip_spatial_output(VK_DRIVER_ID_MESA_LLVMPIPE, 0x44050000, true, window));
    nvn::GameViewportInfo native{1920, 1080, 1920, 1080, true, true};
    constexpr auto cs = "9d2efe26d94e3ac0", fs = "bf9de56bc2edcf37";
    CHECK(native_spatial_scene(native, cs, fs, {1920, 1080}));
    CHECK(!native_spatial_scene(native, cs, fs, {1280, 720}));
    CHECK(!native_spatial_scene(native, cs, "unrelated", {1920, 1080}));
    CHECK(!native_spatial_scene(native, "6139946183e76e3d", fs, {1920, 1080}));
    native.dlss_bypassed = false;
    CHECK(!native_spatial_scene(native, cs, fs, {1920, 1080}));
}

NXTEST(window_regions) {
    struct Case {
        nvn::GameViewportInfo vp;
        VkExtent3D image;
        float scale;
        VkExtent2D expected;
    };
    constexpr VkExtent3D window{3840, 2160, 1};
    const Case cases[] = {
        {{1920, 1080, 1920, 1080, true}, window, 1, {1920, 1080}},
        {{1920, 1080, 1920, 1080, true, true}, window, 1, {1920, 1080}}, // native_res=1, shader input is 720p
        {{1280, 720, 1920, 1080, true}, window, 1, {1920, 1080}},
        {{1280, 720, 1280, 720, true}, window, 1, {1280, 720}},
        {{2560, 1440, 2560, 1440, true}, window, 1, {2560, 1440}},
        {{3440, 1440, 3440, 1440, true}, window, 1, {3440, 1440}},
        {{1920, 1200, 1920, 1200, true}, window, 1, {1920, 1200}},
        {{1920, 1080, 1920, 1080, true}, {1280, 720, 1}, 1.f / 3, {640, 360}},
        {{1920, 1080, 1920, 1080, true}, {1920, 1080, 1}, .5f, {960, 540}},
        {{2560, 1440, 2560, 1440, true}, {2560, 1440, 1}, 2.f / 3, {1707, 960}},
        {{1920, 1080, 1920, 1080, true}, {7680, 4320, 1}, 2, {3840, 2160}},
        {{1280, 720, 1920, 1080, false}, window, 1, {3840, 2160}},
        {{1280, 720, 0, 0, true}, window, 1, {3840, 2160}},
        {{1920, 1080, 4096, 1080, true}, window, 1, {3840, 1080}},
    };
    for (const auto& c : cases) {
        const auto extent = window_base_extent(c.vp, c.image, c.scale);
        CHECK_EQ(extent.width, c.expected.width);
        CHECK_EQ(extent.height, c.expected.height);
        int32_t crop[4] = {0, 0, int32_t(c.image.width), int32_t(c.image.height)};
        apply_window_base_crop(crop, c.vp, c.image, c.scale, true);
        CHECK_EQ(crop[2], int32_t(c.expected.width));
        CHECK_EQ(crop[3], int32_t(c.expected.height));
    }
    const nvn::GameViewportInfo vp{1920, 1080, 1920, 1080, true};
    int32_t explicit_crop[4] = {8, 16, 320, 240};
    apply_window_base_crop(explicit_crop, vp, window, 1, true);
    CHECK(explicit_crop[0] == 8 && explicit_crop[1] == 16 && explicit_crop[2] == 320 && explicit_crop[3] == 240);
    int32_t docked_crop[4] = {0, 0, 1920, 1080};
    apply_window_base_crop(docked_crop, {1280, 720, 1280, 720, true}, window, 1, true);
    CHECK(docked_crop[2] == 1280 && docked_crop[3] == 720);
    int32_t default_crop[4]{};
    apply_window_base_crop(default_crop, vp, {1280, 720, 1}, 1.f / 3, false);
    CHECK(default_crop[2] == 0 && default_crop[3] == 0);
    apply_window_base_crop(default_crop, vp, {1280, 720, 1}, 1.f / 3, true);
    CHECK(default_crop[2] == 640 && default_crop[3] == 360);
}

NXTEST(reduced_effects_keeps_the_scene_and_display_at_native_size) {
    if (config_get_str("upscale", "effects_quality", "full") != "reduced") {
        nxtest::skip("requires reduced effects quality");
        return;
    }
    struct RestoreState {
        bool game_quality = gfx::tuning().game_handles_render_quality.exchange(true);
        nvn::GameViewportInfo vp = nvn::game_viewport_info();
        ~RestoreState() {
            gfx::tuning().game_handles_render_quality.store(game_quality);
            nvn::set_game_viewport_info(vp.render_w, vp.render_h, vp.base_w, vp.base_h,
                                        vp.apply_present_crop, vp.dlss_bypassed);
        }
    } restore;
    nvn::set_game_viewport_info(1920, 1080, 1920, 1080, true);
    nvnapp::App app;
    REQUIRE(app.init());
    REQUIRE(app.dev->validation_enabled());
    auto check = [&](int w, int h, int flags, unsigned expected_w, unsigned expected_h) {
        auto tex = app.make_texture_2d(NVN_FORMAT_RGBA8, w, h, flags, 1, false);
        REQUIRE(tex);
        VkExtent3D extent{};
        run_frame_sync([&](Frame&) {
            auto* t = nvn::be::host_of<nvn::be::Texture>(tex->obj.get());
            if (tex_gpu_attachment(t)) extent = tex_image_extent(t);
        });
        CHECK_EQ(extent.width, expected_w);
        CHECK_EQ(extent.height, expected_h);
        app.api.nvnTextureFinalize(tex->obj.get());
    };
    check(960, 540, 0, 640, 360);
    check(1920, 1080, 0, 1920, 1080);
    check(640, 360, 0, 640, 360);
    check(960, 540, NVN_TEXTURE_FLAGS_DISPLAY, 960, 540);
    check(128, 128, 0, 128, 128);
    nvn::set_game_viewport_info(1280, 720, 1920, 1080, true);
    check(1280, 720, 0, 1280, 720);
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
}

NXTEST(transfer_readback) {
    gfx::DeviceDesc desc;
    desc.validation = 1;
    desc.headless = true;
    std::string error;
    auto dev = gfx::Device::create(desc, &error);
    REQUIRE(dev && dev->validation_enabled());

    // The source gradient verifies orientation, sampling of the entire source,
    // and linear filtering. A green sentinel covers the rest of the allocation.
    constexpr VkExtent3D src_size{4, 2, 1}, dst_size{20, 12, 1};
    uint8_t pixels[2][4][4]{};
    for (unsigned y = 0; y < 2; ++y)
        for (unsigned x = 0; x < 4; ++x) {
            pixels[y][x][0] = x * 64;
            pixels[y][x][2] = y * 128;
            pixels[y][x][3] = 255;
        }
    gfx::ImageDesc id;
    id.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    id.create_view = false;
    id.width = src_size.width;
    id.height = src_size.height;
    gfx::Image src, dst;
    REQUIRE(dev->create_image(id, &src) == VK_SUCCESS);
    id.width = dst_size.width;
    id.height = dst_size.height;
    REQUIRE(dev->create_image(id, &dst) == VK_SUCCESS);
    gfx::Buffer upload, readback;
    REQUIRE(dev->create_buffer(sizeof pixels, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, gfx::MemoryUse::Upload, &upload) == VK_SUCCESS);
    REQUIRE(dev->create_buffer(dst_size.width * dst_size.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               gfx::MemoryUse::Readback, &readback) == VK_SUCCESS);
    std::memcpy(upload.mapped, pixels, sizeof pixels);
    dev->flush_buffer(upload);
    constexpr VkImageAspectFlags color = VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageSubresourceRange range{color, 0, 1, 0, 1};
    const VkImageSubresourceLayers layer{color, 0, 0, 1};
    constexpr auto write = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, read = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    REQUIRE(dev->submit_once([&](VkCommandBuffer cb) {
        image_barrier(cb, src.image, VK_IMAGE_LAYOUT_UNDEFINED, write, color, 0, 1, 0, 1);
        VkBufferImageCopy region{};
        region.imageSubresource = layer;
        region.imageExtent = src_size;
        vkCmdCopyBufferToImage(cb, upload.buffer, src.image, write, 1, &region);
        image_barrier(cb, src.image, write, read, color, 0, 1, 0, 1);
    }));
    VkImageLayout old = VK_IMAGE_LAYOUT_UNDEFINED;
    for (const uint32_t factor : {1u, 2u}) {
        const VkExtent2D to = window_base_extent({4, 2, 8 * factor, 4 * factor, true}, dst_size, .5f);
        REQUIRE(dev->submit_once([&](VkCommandBuffer cb) {
            image_barrier(cb, dst.image, old, write, color, 0, 1, 0, 1);
            const VkClearColorValue sentinel{{0, 1, 0, 1}};
            vkCmdClearColorImage(cb, dst.image, write, &sentinel, 1, &range);
            memory_barrier(cb);
            record_spatial_transfer(cb, src.image, dst.image, src_size, to, color, color, true, VK_FILTER_LINEAR);
            image_barrier(cb, dst.image, write, read, color, 0, 1, 0, 1);
            VkBufferImageCopy region{};
            region.imageSubresource = layer;
            region.imageExtent = dst_size;
            vkCmdCopyImageToBuffer(cb, dst.image, read, readback.buffer, 1, &region);
        }));
        old = read;
        dev->invalidate_buffer(readback);
        unsigned wrong = 0;
        for (uint32_t y = 0; y < dst_size.height; ++y)
            for (uint32_t x = 0; x < dst_size.width; ++x) {
                const auto* p = static_cast<const uint8_t*>(readback.mapped) + 4 * (y * dst_size.width + x);
                const bool inside = x < 4 * factor && y < 2 * factor;
                const int r = inside ? int(64 * std::clamp((x + .5) / factor - .5, 0., 3.)) : 0;
                const int b = inside ? int(128 * std::clamp((y + .5) / factor - .5, 0., 1.)) : 0;
                const int tolerance = inside ? 1 : 0;
                wrong += std::abs(p[0] - r) > tolerance || p[1] != (inside ? 0 : 255) ||
                         std::abs(p[2] - b) > tolerance || p[3] != 255;
            }
        CHECK_EQ(wrong, 0u);
    }
    dev->destroy_buffer(readback);
    dev->destroy_buffer(upload);
    dev->destroy_image(dst);
    dev->destroy_image(src);
    const auto validation = dev->validation_stats();
    std::printf("    %s: validation %llu errors, %llu warnings\n", dev->properties().deviceName,
                static_cast<unsigned long long>(validation.errors), static_cast<unsigned long long>(validation.warnings));
    CHECK_EQ(validation.errors, 0ull);
    CHECK_EQ(validation.warnings, 0ull);
}
