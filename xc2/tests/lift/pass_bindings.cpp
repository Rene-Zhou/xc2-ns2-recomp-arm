// SPDX-License-Identifier: GPL-3.0-or-later
#include "quad_draw.h"
#include "nvn_gpu_internal.h"
#include "nxrt/gauge.h"

NXTEST_GROUP(gfx_nvn_pass_bindings)

NXTEST(pipeline_survives_a_target_change_and_is_restored_after_a_masked_clear) {
    using namespace nxrt;
    using namespace nvn::be;
    nvnapp::App app;
    REQUIRE(app.init());
    REQUIRE(app.dev->validation_enabled());
    ShaderInfo vs, fs;
    quad_draw::position_shader(vs);
    quad_draw::solid_shader(fs);
    REQUIRE(reflect_spirv(vs.spirv.data(), vs.spirv.size(), vs.refl));
    REQUIRE(reflect_spirv(fs.spirv.data(), fs.spirv.size(), fs.refl));
    NVNprogram guest{};
    auto* program = new Program;
    program->stage[0] = &vs;
    program->stage[1] = &fs;
    program->linked = true;
    bind_guest(&guest, program);
    constexpr int side = 8, bytes = side * side * 4;
    const float vertices[][3] = {{-1,-1,.5f}, {3,-1,.5f}, {-1,3,.5f}};
    const auto vb = app.make_buffer(sizeof vertices, vertices);
    auto first = app.make_texture_2d(NVN_FORMAT_RGBA8, side, side);
    auto second = app.make_texture_2d(NVN_FORMAT_RGBA8, side, side);
    auto pixels = app.make_buffer(2 * bytes);
    auto cmd = app.make_cmdbuf();
    REQUIRE(vb.ptr && pixels.ptr && first && second && cmd);
    auto binds = [] {
        for (const auto& [name, count] : gauge_read_all())
            if (name == "nvn.cnt.pipeline_binds") return count;
        return int64_t{-1};
    };
    const auto before = binds();
    REQUIRE(before >= 0);
    auto& api = app.api;
    auto* c = cmd->obj.get();
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferSetViewport(c, 0, 0, side, side);
    api.nvnCommandBufferSetScissor(c, 0, 0, side, side);
    quad_draw::bind_quad_state(api, c, &guest, vb.address, vb.size);
    const float black[4] = {};
    for (const auto* target : {first->obj.get(), second->obj.get()}) {
        api.nvnCommandBufferSetRenderTargets(c, 1, &target, nullptr, nullptr, nullptr);
        api.nvnCommandBufferClearColor(c, 0, black, 15);
        api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    }
    // The helper binds a graphics pipeline of its own. The next guest draw
    // must bind its pipeline again even though the guest program did not change.
    api.nvnCommandBufferClearColor(c, 0, black, 1);
    api.nvnCommandBufferSetScissor(c, 0, 0, side / 2, side);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    api.nvnCommandBufferCopyTextureToBuffer(c, first->obj.get(), nullptr, nullptr, pixels.address, 0);
    api.nvnCommandBufferCopyTextureToBuffer(c, second->obj.get(), nullptr, nullptr, pixels.address + bytes, 0);
    app.end_and_submit(*cmd);
    app.finish();
    CHECK_EQ(binds() - before, 2);
    for (int i = 0; i < bytes; ++i) {
        CHECK_EQ(pixels.ptr[i], 255);
        CHECK_EQ(pixels.ptr[bytes + i], i % 4 == 0 && (i / 4) % side >= side / 2 ? 0 : 255);
    }
    api.nvnCommandBufferFinalize(c);
    api.nvnTextureFinalize(first->obj.get());
    api.nvnTextureFinalize(second->obj.get());
    unbind_guest(&guest);
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
}

NXTEST(disjoint_visibility_draws_share_a_pass_until_an_index_reads_the_report) {
    using namespace nxrt;
    using namespace nvn::be;
    nvnapp::App app;
    nvnapp::AppOpts opts;
    opts.allow_external_memory_host = false;
    REQUIRE(app.init(opts));
    REQUIRE(app.dev->validation_enabled());
    ShaderInfo vs, fs;
    quad_draw::position_shader(vs);
    quad_draw::solid_shader(fs);
    REQUIRE(reflect_spirv(vs.spirv.data(), vs.spirv.size(), vs.refl));
    REQUIRE(reflect_spirv(fs.spirv.data(), fs.spirv.size(), fs.refl));
    NVNprogram guest{};
    auto* program = new Program;
    program->stage[0] = &vs;
    program->stage[1] = &fs;
    program->linked = true;
    bind_guest(&guest, program);
    constexpr int side = 8;
    const float vertices[side * side + 1][3] = {{-1,-1,.5f}, {3,-1,.5f}, {-1,3,.5f}};
    auto vb = app.make_buffer(sizeof vertices, vertices);
    const uint16_t initial[24] = {0, 1, 2};
    auto reports = app.make_buffer(sizeof initial, initial);
    auto target = app.make_texture_2d(NVN_FORMAT_RGBA8, side, side);
    auto cmd = app.make_cmdbuf();
    REQUIRE(vb.ptr && reports.ptr && target && cmd);
    const auto before = gpu::counters().passes.load();
    auto& api = app.api;
    auto* c = cmd->obj.get();
    const NVNtexture* color = target->obj.get();
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferSetRenderTargets(c, 1, &color, nullptr, nullptr, nullptr);
    api.nvnCommandBufferSetViewport(c, 0, 0, side, side);
    api.nvnCommandBufferSetScissor(c, 0, 0, side, side);
    quad_draw::bind_quad_state(api, c, &guest, vb.address, vb.size);
    for (unsigned i = 0; i < 3; ++i) {
        api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
        if (i < 2) api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
        else {
            // The original three indices cover the target. The query result
            // has two zero high words, so these indices form a degenerate triangle.
            api.nvnCommandBufferDrawElements(c, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 3, reports.address);
        }
        api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, reports.address + 16 * i);
    }
    app.end_and_submit(*cmd);
    app.finish();
    const auto* words = reinterpret_cast<const uint64_t*>(reports.ptr);
    CHECK(words[0] && words[2]);
    CHECK_EQ(words[4], 0ull);
    CHECK_EQ(gpu::counters().passes.load() - before, 2ull);
    CHECK_EQ(app.validation().errors, 0ull);
    api.nvnCommandBufferFinalize(c);
    api.nvnTextureFinalize(target->obj.get());
    unbind_guest(&guest);
    app.shutdown();
}
