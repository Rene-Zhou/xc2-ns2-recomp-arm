// SPDX-License-Identifier: GPL-3.0-or-later
#include "gfx/nvn_app.h"
#include "nvn_gpu_internal.h"
#include "nxrt/config.h"

NXTEST_GROUP(gfx_nvn_quad_visibility)

NXTEST(subdivided_boxes_respect_vertex_stride_and_depth) {
    using namespace nvnapp;
    using namespace nxrt::nvn::be;
    nxrt::config_set("nvn", "quad_split", "4");
    REQUIRE(nxrt::config_get_int("nvn", "quad_split", 0) == 4);
    ShaderInfo vs, fs;
    vs.stage = ShaderStage::Vertex;
    vs.hash = "unit-box-position";
    // Synthetic vertex main copies location 0 to Position. RGB32F supplies w=1.
    vs.set_spirv({0x07230203, 0x10000, 0, 12, 0, 0x20011, 1, 0x3000e, 0, 1,
        0x7000f, 0, 1, 0x6e69616d, 0, 2, 3, 0x40047, 2, 30, 0, 0x40047, 3, 11, 0,
        0x20013, 4, 0x30021, 5, 4, 0x30016, 6, 32, 0x40017, 7, 6, 4, 0x40020, 8, 1, 7,
        0x40020, 9, 3, 7, 0x4003b, 8, 2, 1, 0x4003b, 9, 3, 3, 0x50036, 4, 1, 0, 5,
        0x200f8, 10, 0x4003d, 7, 11, 2, 0x3003e, 3, 11, 0x100fd, 0x10038});
    fs.stage = ShaderStage::Fragment;
    fs.hash = "unit-box-depth";
    fs.set_spirv({0x07230203, 0x10000, 0, 5, 0, 0x20011, 1, 0x3000e, 0, 1,
        0x5000f, 4, 3, 0x6e69616d, 0, 0x30010, 3, 7, 0x20013, 1, 0x30021, 2, 1,
        0x50036, 1, 3, 0, 2, 0x200f8, 4, 0x100fd, 0x10038});
    REQUIRE(reflect_spirv(vs.spirv.data(), vs.spirv.size(), vs.refl));
    REQUIRE(reflect_spirv(fs.spirv.data(), fs.spirv.size(), fs.refl));
    App app;
    REQUIRE(app.init());
    NVNprogram guest{};
    auto* program = new Program;
    program->stage[0] = &vs;
    program->stage[1] = &fs;
    program->linked = true;
    bind_guest(&guest, program);
    const float vertices[][3] = {
        {-0.5f,-0.5f,0.25f}, {0.5f,-0.5f,0.25f}, {-0.5f,0.5f,0.25f}, {0.5f,0.5f,0.25f},
        {-0.5f,-0.5f,0.75f}, {0.5f,-0.5f,0.75f}, {-0.5f,0.5f,0.75f}, {0.5f,0.5f,0.75f},
    };
    const uint8_t faces[] = {0,1,3,2, 4,6,7,5, 0,4,5,1, 2,3,7,6, 0,2,6,4, 1,5,7,3};
    const auto vb = app.make_buffer(sizeof vertices, vertices);
    const auto ib = app.make_buffer(sizeof faces, faces);
    const uint16_t back_face[] = {4,5,7,6};
    const uint32_t direct_and_indirect[] = {0,0,0,0, 0,1,3,2};
    const uint32_t indirect_args[] = {4, 1, 4, 0, 0};
    const auto ib16 = app.make_buffer(sizeof back_face, back_face);
    const auto ib32 = app.make_buffer(sizeof direct_and_indirect, direct_and_indirect);
    const auto args = app.make_buffer(sizeof indirect_args, indirect_args);
    const auto reports = app.make_buffer(11 * 16);
    REQUIRE(vb.ptr && ib.ptr && ib16.ptr && ib32.ptr && args.ptr && reports.ptr);
    std::memset(reports.ptr, 0xff, reports.size);
    auto depth = app.make_texture_2d(NVN_FORMAT_DEPTH32F, 16, 16);
    auto cmd = app.make_cmdbuf();
    REQUIRE(depth && cmd);
    auto* c = cmd->obj.get();
    auto& api = app.api;
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferSetRenderTargets(c, 0, nullptr, nullptr, depth->obj.get(), nullptr);
    api.nvnCommandBufferSetViewport(c, 0, 0, 16, 16);
    api.nvnCommandBufferSetScissor(c, 0, 0, 16, 16);
    api.nvnCommandBufferBindProgram(c, &guest, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    NVNpolygonState polygon{};
    api.nvnPolygonStateSetDefaults(&polygon);
    api.nvnPolygonStateSetCullFace(&polygon, NVN_FACE_NONE);
    api.nvnCommandBufferBindPolygonState(c, &polygon);
    NVNvertexAttribState attr{};
    api.nvnVertexAttribStateSetDefaults(&attr);
    api.nvnVertexAttribStateSetFormat(&attr, NVN_FORMAT_RGB32F, 0);
    NVNvertexStreamState stream{};
    api.nvnVertexStreamStateSetDefaults(&stream);
    api.nvnVertexStreamStateSetStride(&stream, sizeof vertices[0]);
    api.nvnCommandBufferBindVertexAttribState(c, 1, &attr);
    api.nvnCommandBufferBindVertexStreamState(c, 1, &stream);
    api.nvnCommandBufferBindVertexBuffer(c, 0, vb.address, vb.size);
    NVNdepthStencilState state{};
    api.nvnDepthStencilStateSetDefaults(&state);
    api.nvnDepthStencilStateSetDepthTestEnable(&state, 1);
    api.nvnDepthStencilStateSetDepthFunc(&state, NVN_DEPTH_FUNC_LEQUAL);
    auto query = [&](unsigned report, auto draw) {
        api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
        draw();
        api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, reports.address + report * 16);
    };
    auto query_box = [&](unsigned report, bool write_depth, float clear_depth) {
        api.nvnDepthStencilStateSetDepthWriteEnable(&state, write_depth);
        api.nvnCommandBufferBindDepthStencilState(c, &state);
        api.nvnCommandBufferClearDepthStencil(c, clear_depth, 1, 0, 0);
        query(report, [&] {
            api.nvnCommandBufferDrawElements(c, NVN_DRAW_PRIMITIVE_QUADS, NVN_INDEX_TYPE_UNSIGNED_BYTE, sizeof faces, ib.address);
        });
    };
    query_box(0, true, 1.0f);
    query_box(1, false, 1.0f);
    query_box(2, false, 0.0f);
    query_box(3, true, 1.0f);  // reuse the immutable grid
    // Exercise the six-index upload across equivalent and distinct four-corner lists.
    // The near face passes at depth 0.7 in both NVN clip-depth conventions.
    api.nvnDepthStencilStateSetDepthWriteEnable(&state, 0);
    api.nvnCommandBufferBindDepthStencilState(c, &state);
    api.nvnCommandBufferClearDepthStencil(c, 0.7f, 1, 0, 0);
    constexpr auto quads = NVN_DRAW_PRIMITIVE_QUADS;
    query(5, [&] { api.nvnCommandBufferDrawElements(c, quads, NVN_INDEX_TYPE_UNSIGNED_BYTE, 4, ib.address); });
    query(6, [&] { api.nvnCommandBufferDrawElementsBaseVertex(c, quads, NVN_INDEX_TYPE_UNSIGNED_BYTE, 4, ib.address, 4); });
    query(7, [&] { api.nvnCommandBufferDrawElementsBaseVertex(c, quads, NVN_INDEX_TYPE_UNSIGNED_SHORT, 4, ib16.address, -4); });
    query(8, [&] { api.nvnCommandBufferDrawElements(c, quads, NVN_INDEX_TYPE_UNSIGNED_INT, 4, ib32.address); });
    query(9, [&] { api.nvnCommandBufferDrawElementsIndirect(c, quads, NVN_INDEX_TYPE_UNSIGNED_INT, ib32.address, args.address); });
    query(10, [&] { api.nvnCommandBufferDrawArrays(c, quads, 4, 4); });
    app.end_and_submit(*cmd);
    app.finish();
    // The guest reuses its vertex buffer for a box completely outside the viewport.
    auto* coords = reinterpret_cast<float*>(vb.ptr);
    for (size_t i = 0; i < std::size(vertices); ++i) coords[3 * i] += 2.0f;
    api.nvnCommandBufferBeginRecording(c);
    query_box(4, true, 1.0f);
    app.end_and_submit(*cmd);
    app.finish();
    const auto* words = reinterpret_cast<const uint64_t*>(reports.ptr);
    CHECK(words[0] > 0 && words[0] != UINT64_MAX);
    CHECK(words[2] > 0 && words[2] != UINT64_MAX);
    if (app.dev->features().occlusion_query_precise) CHECK_EQ(words[2], 2u * 8u * 8u);
    CHECK_EQ(words[4], 0ull);
    CHECK_EQ(words[6], words[0]);
    CHECK_EQ(words[8], 0ull);
    for (unsigned report : {5u, 7u, 9u}) {
        CHECK(words[2 * report] > 0 && words[2 * report] != UINT64_MAX);
        if (app.dev->features().occlusion_query_precise) CHECK_EQ(words[2 * report], 8u * 8u);
    }
    for (unsigned report : {6u, 8u, 10u}) CHECK_EQ(words[2 * report], 0ull);
    CHECK_EQ(app.validation().errors, 0ull);
    unbind_guest(&guest);
    app.shutdown();
}
