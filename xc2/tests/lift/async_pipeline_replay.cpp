// SPDX-License-Identifier: GPL-3.0-or-later
#include "quad_draw.h"
#include "nvn_gpu_internal.h"
#include "nvn_pipeline.h"
#include <algorithm>

NXTEST_GROUP(gfx_nvn_async_replay)

NXTEST(scene_draws_resume_and_required_draws_render_on_first_use) {
    using namespace nvnapp;
    using namespace nxrt::nvn::be;
    constexpr int side = 8;
    ShaderInfo vs, fs;
    quad_draw::position_shader(vs);
    quad_draw::solid_shader(fs);
    REQUIRE(reflect_spirv(vs.spirv.data(), vs.spirv.size(), vs.refl));
    REQUIRE(reflect_spirv(fs.spirv.data(), fs.spirv.size(), fs.refl));
    App app;
    App::Opts opts;
    opts.width = opts.height = side;
    REQUIRE(app.init(opts));
    auto cmd = app.make_cmdbuf();
    auto scene = app.make_texture_2d(NVN_FORMAT_RGBA8, side, side, 0, 1, false);
    const float vertices[][3] = {{-1,-1,.5}, {3,-1,.5}, {-1,3,.5}};
    const uint8_t indices[] = {0,1,2,0,1,2,0,1,2};
    auto vb = app.make_buffer(sizeof vertices, vertices), ib = app.make_buffer(sizeof indices, indices);
    auto rb = app.make_buffer(side * side * 4);
    REQUIRE(cmd && scene && vb.ptr && ib.ptr && rb.ptr);
    NVNprogram guest{};
    auto* program = new Program;
    program->stage[0] = &vs;
    program->stage[1] = &fs;
    program->linked = true;
    bind_guest(&guest, program);

    auto& api = app.api;
    auto* c = cmd->obj.get();
    auto draw = [&](const NVNtexture* target, int count, int mask, uint32_t expected, const NVNtextureView* view = nullptr) {
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferSetRenderTargets(c, 1, &target, view ? &view : nullptr, nullptr, nullptr);
        api.nvnCommandBufferSetViewport(c, 0, 0, side, side);
        api.nvnCommandBufferSetScissor(c, 0, 0, side, side);
        constexpr float black[4] = {0,0,0,1};
        api.nvnCommandBufferClearColor(c, 0, black, 15);
        if (count) {
            quad_draw::bind_quad_state(api, c, &guest, vb.address, vb.size);
            NVNchannelMaskState state{};
            api.nvnChannelMaskStateSetDefaults(&state);
            api.nvnChannelMaskStateSetChannelMask(&state, 0, mask & 1, (mask >> 1) & 1, (mask >> 2) & 1, 1);
            api.nvnCommandBufferBindChannelMaskState(c, &state);
            api.nvnCommandBufferDrawElements(c, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_BYTE, count, ib.address);
        }
        NVNcopyRegion area{0,0,0,side,side,1};
        api.nvnCommandBufferCopyTextureToBuffer(c, target, view, &area, rb.address, NVN_COPY_FLAGS_NONE);
        app.end_and_submit(*cmd);
        app.finish();
        const auto* pixels = reinterpret_cast<const uint32_t*>(rb.ptr);
        CHECK(std::all_of(pixels, pixels + side * side, [expected](uint32_t p) { return p == expected; }));
    };

    const int index = app.acquire();
    REQUIRE(index >= 0);
    draw(app.window_textures[index]->obj.get(), 0, 0, 0xff000000);
    api.nvnQueuePresentTexture(app.queue.get(), app.window.get(), index);
    app.finish();
    REQUIRE(gpu::counters().presents > 0);

    draw(scene->obj.get(), 9, 7, 0xff000000);  // the clear survives the deferred geometry
    REQUIRE(gpu::counters().whole_pipeline_draws_deferred == 1);
    draw(scene->obj.get(), 3, 7, 0xffffffff);  // a full-screen triangle needs the same key immediately
    draw(scene->obj.get(), 9, 7, 0xffffffff);  // subsequent geometry takes the settled handle
    draw(scene->obj.get(), 3, 1, 0xff0000ff);  // a new full-screen key renders on its first use
    const int next = app.acquire();
    REQUIRE(next >= 0);
    draw(app.window_textures[next]->obj.get(), 9, 2, 0xff00ff00); // a new display key also renders immediately

    // Each layer uses a cold pipeline key and the same draw count as the skippable 2D scene.
    struct LayerCase { NVNtextureTarget target; int layers, mask; uint32_t expected; };
    constexpr LayerCase cases[] = {{NVN_TEXTURE_TARGET_CUBEMAP, 6, 3, 0xff00ffff},
                                   {NVN_TEXTURE_TARGET_2D_ARRAY, 2, 4, 0xffff0000},
                                   {NVN_TEXTURE_TARGET_CUBEMAP_ARRAY, 12, 5, 0xffff00ff}};
    for (const auto& layer : cases) {
        NVNtextureBuilder b{};
        api.nvnTextureBuilderSetDevice(&b, app.device.get());
        api.nvnTextureBuilderSetDefaults(&b);
        api.nvnTextureBuilderSetTarget(&b, layer.target);
        api.nvnTextureBuilderSetSize3D(&b, side, side, layer.layers);
        api.nvnTextureBuilderSetFormat(&b, NVN_FORMAT_RGBA8);
        const auto offset = app.pool_main->take(api.nvnTextureBuilderGetStorageSize(&b), api.nvnTextureBuilderGetStorageAlignment(&b));
        api.nvnTextureBuilderSetStorage(&b, app.pool_main->obj.get(), offset);
        NVNtexture tex{};
        REQUIRE(api.nvnTextureInitialize(&tex, &b));
        NVNtextureView view{};
        api.nvnTextureViewSetDefaults(&view);
        api.nvnTextureViewSetLayers(&view, 1, 1);
        draw(&tex, 9, layer.mask, layer.expected, &view);
        api.nvnTextureFinalize(&tex);
    }
    CHECK(gpu::prewarm_stats().requested_at_draw == 1);
    CHECK(gpu::counters().whole_pipeline_draws_deferred == 1);
    CHECK_EQ(app.validation().errors, 0ull);
    unbind_guest(&guest);
    app.shutdown();
}
