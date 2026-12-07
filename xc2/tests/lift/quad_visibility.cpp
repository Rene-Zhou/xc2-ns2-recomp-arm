// SPDX-License-Identifier: GPL-3.0-or-later
#include "gfx/nvn_app.h"
#include "nvn_cube_mips.h"
#include "nxrt/config.h"

NXTEST_GROUP(gfx_nvn_quad_visibility)

namespace {
void position_shader(nxrt::nvn::be::ShaderInfo& vs) {
    using nxrt::nvn::be::ShaderStage;
    vs.stage = ShaderStage::Vertex;
    vs.hash = "unit-box-position";
    // Synthetic vertex main copies location 0 to Position. RGB32F supplies w=1.
    vs.set_spirv({0x07230203, 0x10000, 0, 12, 0, 0x20011, 1, 0x3000e, 0, 1,
        0x7000f, 0, 1, 0x6e69616d, 0, 2, 3, 0x40047, 2, 30, 0, 0x40047, 3, 11, 0,
        0x20013, 4, 0x30021, 5, 4, 0x30016, 6, 32, 0x40017, 7, 6, 4, 0x40020, 8, 1, 7,
        0x40020, 9, 3, 7, 0x4003b, 8, 2, 1, 0x4003b, 9, 3, 3, 0x50036, 4, 1, 0, 5,
        0x200f8, 10, 0x4003d, 7, 11, 2, 0x3003e, 3, 11, 0x100fd, 0x10038});
}
}  // namespace

NXTEST(subdivided_boxes_respect_vertex_stride_and_depth) {
    using namespace nvnapp;
    using namespace nxrt::nvn::be;
    nxrt::config_set("nvn", "quad_split", "4");
    REQUIRE(nxrt::config_get_int("nvn", "quad_split", 0) == 4);
    ShaderInfo vs, fs;
    position_shader(vs);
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

static void bind_quad_state(auto& api, NVNcommandBuffer* c, NVNprogram* guest, NVNbufferAddress vb, size_t size) {
    api.nvnCommandBufferBindProgram(c, guest, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    NVNvertexAttribState at{};
    api.nvnVertexAttribStateSetDefaults(&at);
    api.nvnVertexAttribStateSetFormat(&at, NVN_FORMAT_RGB32F, 0);
    NVNvertexStreamState stream{};
    api.nvnVertexStreamStateSetDefaults(&stream);
    api.nvnVertexStreamStateSetStride(&stream, 3 * sizeof(float));
    api.nvnCommandBufferBindVertexAttribState(c, 1, &at);
    api.nvnCommandBufferBindVertexStreamState(c, 1, &stream);
    api.nvnCommandBufferBindVertexBuffer(c, 0, vb, size);
    NVNcolorState color{};
    api.nvnColorStateSetDefaults(&color);
    api.nvnCommandBufferBindColorState(c, &color);
    NVNchannelMaskState mask{};
    api.nvnChannelMaskStateSetDefaults(&mask);
    api.nvnCommandBufferBindChannelMaskState(c, &mask);
    NVNpolygonState poly{};
    api.nvnPolygonStateSetDefaults(&poly);
    api.nvnPolygonStateSetCullFace(&poly, NVN_FACE_NONE);
    api.nvnCommandBufferBindPolygonState(c, &poly);
}

static void check_volume_draws(bool multiple_entries) {
    using namespace nvnapp;
    using namespace nxrt::nvn::be;
    ShaderInfo vs, fs;
    position_shader(vs);
    if (multiple_entries) {
        // A valid second vertex entry makes the conservative Layer rewrite decline
        // this module. The original "main" still renders every requested slice.
        auto words = vs.spirv;
        const uint32_t fn = words[3]++, label = words[3]++, position = words[3]++;
        size_t entry = 5;
        while ((words[entry] & 0xffff) != 15) entry += words[entry] >> 16;
        words.insert(words.begin() + entry + (words[entry] >> 16), {0x6000f,0,fn,0x746c61,2,3});
        words.insert(words.end(), {0x50036,4,fn,0,5,0x200f8,label,0x4003d,7,position,2,0x3003e,3,position,0x100fd,0x10038});
        vs.hash = "unit-position-two-entries";
        vs.set_spirv(std::move(words));
    }
    fs.stage = ShaderStage::Fragment;
    fs.hash = "unit-red-green-outputs";
    // Output vec4(1,0,0,1) at location 0 and vec4(0,1,0,1) at location 1.
    fs.set_spirv({0x07230203,0x10000,0,14,0,0x20011,1,0x3000e,0,1,
        0x7000f,4,1,0x6e69616d,0,2,3,0x30010,1,7,0x40047,2,30,0,0x40047,3,30,1,
        0x20013,4,0x30021,5,4,0x30016,6,32,0x40017,7,6,4,0x40020,8,3,7,
        0x4002b,6,9,0,0x4002b,6,10,0x3f800000,0x7002c,7,11,10,9,9,10,0x7002c,7,12,9,10,9,10,
        0x4003b,8,2,3,0x4003b,8,3,3,0x50036,4,1,0,5,0x200f8,13,0x3003e,2,11,0x3003e,3,12,0x100fd,0x10038});
    REQUIRE(reflect_spirv(vs.spirv.data(), vs.spirv.size(), vs.refl));
    REQUIRE(reflect_spirv(fs.spirv.data(), fs.spirv.size(), fs.refl));
    App app;
    REQUIRE(app.init());
    auto& api = app.api;
    constexpr int w = 8, h = 4, layers = 4, bytes = w * h * layers * 4;
    NVNtexture textures[2]{};
    for (auto& t : textures) {
        NVNtextureBuilder b{};
        api.nvnTextureBuilderSetDevice(&b, app.device.get());
        api.nvnTextureBuilderSetDefaults(&b);
        api.nvnTextureBuilderSetTarget(&b, NVN_TEXTURE_TARGET_3D);
        api.nvnTextureBuilderSetSize3D(&b, w, h, layers);
        api.nvnTextureBuilderSetFormat(&b, NVN_FORMAT_RGBA8);
        const auto offset = app.pool_main->take(api.nvnTextureBuilderGetStorageSize(&b), api.nvnTextureBuilderGetStorageAlignment(&b));
        api.nvnTextureBuilderSetStorage(&b, app.pool_main->obj.get(), offset);
        REQUIRE(api.nvnTextureInitialize(&t, &b));
    }
    const NVNtexture* targets[] = {&textures[0], &textures[1]};
    constexpr float corners[][3] = {{-1,-1,0.5}, {1,-1,0.5}, {1,1,0.5}, {-1,1,0.5}};
    constexpr uint8_t indices[] = {0,1,2,3};
    auto vb = app.make_buffer(sizeof corners, corners);
    auto ib = app.make_buffer(sizeof indices, indices);
    auto rb = app.make_buffer(2 * bytes);
    auto cmd = app.make_cmdbuf();
    REQUIRE(vb.ptr && ib.ptr && rb.ptr && cmd);
    NVNprogram guest{};
    auto* program = new Program;
    program->stage[0] = &vs;
    program->stage[1] = &fs;
    program->linked = true;
    bind_guest(&guest, program);
    auto* c = cmd->obj.get();
    const auto bind_slice = [&](int z) {
        NVNtextureView view{};
        api.nvnTextureViewSetDefaults(&view);
        api.nvnTextureViewSetLayers(&view, z, 1);
        const NVNtextureView* views[] = {&view, &view};
        api.nvnCommandBufferSetRenderTargets(c, 2, targets, views, nullptr, nullptr);
    };
    constexpr float black[4] = {};
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferSetViewport(c, 0, 0, w, h);
    api.nvnCommandBufferSetScissor(c, 0, 0, w, h);
    for (int z = 0; z < layers; ++z) {
        bind_slice(z);
        api.nvnCommandBufferClearColor(c, 0, black, 15);
        api.nvnCommandBufferClearColor(c, 1, black, 15);
    }
    app.end_and_submit(*cmd);
    app.finish();
    const auto before = gpu::counters().passes.load();
    api.nvnCommandBufferBeginRecording(c);
    bind_quad_state(api, c, &guest, vb.address, vb.size);
    for (int z = 0; z < layers; ++z) {
        bind_slice(z);
        api.nvnCommandBufferSetScissor(c, z, 0, 1, h);
        api.nvnCommandBufferDrawElements(c, NVN_DRAW_PRIMITIVE_QUADS, NVN_INDEX_TYPE_UNSIGNED_BYTE, 4, ib.address);
    }
    // A clear after the layered draws must only change the last guest slice.
    constexpr float blue[4] = {0,0,1,1};
    api.nvnCommandBufferSetScissor(c, w-1, 0, 1, h);
    api.nvnCommandBufferClearColor(c, 0, blue, 15);
    NVNcopyRegion area{0, 0, 0, w, h, layers};
    for (int i = 0; i < 2; ++i)
        api.nvnCommandBufferCopyTextureToBuffer(c, targets[i], nullptr, &area, rb.address + i * bytes, NVN_COPY_FLAGS_NONE);
    app.end_and_submit(*cmd);
    app.finish();
    if (!multiple_entries && app.dev->features().vertex_layer_ext) CHECK_EQ(gpu::counters().passes.load() - before, 3ull);
    int wrong = 0;
    for (int i = 0; i < 2; ++i) for (int z = 0; z < layers; ++z) for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        const uint8_t* pix = rb.ptr + i * bytes + 4 * ((z*h+y)*w+x);
        const bool cleared = i == 0 && z == layers-1 && x == w-1;
        if (pix[0] != (x == z && i == 0 ? 255 : 0) || pix[1] != (x == z && i == 1 ? 255 : 0) ||
            pix[2] != (cleared ? 255 : 0) || pix[3] != (x == z || cleared ? 255 : 0)) ++wrong;
    }
    CHECK_EQ(wrong, 0);
    CHECK_EQ(app.validation().errors, 0ull);
    for (auto& t : textures) api.nvnTextureFinalize(&t);
    unbind_guest(&guest);
    app.shutdown();
}

NXTEST(layered_volume_draws_preserve_other_slices) { check_volume_draws(false); }
NXTEST(unavailable_layered_shader_draws_original_slices) { check_volume_draws(true); }

NXTEST(cube_mip_sampling_requires_disjoint_guest_storage) {
    using namespace nxrt::nvn::be;
    uint8_t heap[64]{};
    Texture target, input;
    target.mem = heap + 16;
    target.storage_size = 16;
    input.storage_size = 16;
    CHECK(!gpu::CubeMipBatch::disjoint_storage(target, input));
    for (int offset : {0, 32}) {
        input.mem = heap + offset;
        CHECK(gpu::CubeMipBatch::disjoint_storage(target, input));
    }
    for (int offset : {1, 16, 31}) {
        input.mem = heap + offset;
        CHECK(!gpu::CubeMipBatch::disjoint_storage(target, input));
    }
    input.mem = heap + 32;
    input.vpool = Ref<MemoryPool>(new MemoryPool);
    CHECK(!gpu::CubeMipBatch::disjoint_storage(target, input));
    input.vpool = {};
    input.storage_size = 0;
    CHECK(!gpu::CubeMipBatch::disjoint_storage(target, input));
}

NXTEST(cube_mip_draws_preserve_loads_faces_and_levels) {
    using namespace nvnapp;
    using namespace nxrt::nvn::be;
    ShaderInfo vs, fs;
    position_shader(vs);
    fs.stage = ShaderStage::Fragment;
    fs.hash = "unit-cube-solid";
    // layout(location=0) out vec4 color; void main() { color = vec4(1.0); }
    fs.set_spirv({0x07230203,0x10000,0,11,0,0x20011,1,0x3000e,0,1,0x6000f,4,9,0x6e69616d,0,8,
        0x30010,9,7,0x40047,8,30,0,0x20013,1,0x30016,2,32,0x40017,3,2,4,0x40020,4,3,3,
        0x30021,5,1,0x4002b,2,6,0x3f800000,0x7002c,3,7,6,6,6,6,0x4003b,4,8,3,0x50036,1,9,0,5,
        0x200f8,10,0x3003e,8,7,0x100fd,0x10038});
    REQUIRE(reflect_spirv(vs.spirv.data(), vs.spirv.size(), vs.refl));
    REQUIRE(reflect_spirv(fs.spirv.data(), fs.spirv.size(), fs.refl));
    App app;
    REQUIRE(app.init());
    auto& api = app.api;
    constexpr int side = 8, faces = 12, levels = 3;
    NVNtextureBuilder b{};
    api.nvnTextureBuilderSetDevice(&b, app.device.get());
    api.nvnTextureBuilderSetDefaults(&b);
    api.nvnTextureBuilderSetTarget(&b, NVN_TEXTURE_TARGET_CUBEMAP_ARRAY);
    api.nvnTextureBuilderSetSize3D(&b, side, side, faces);
    api.nvnTextureBuilderSetLevels(&b, levels);
    api.nvnTextureBuilderSetFormat(&b, NVN_FORMAT_RGBA8);
    const auto off = app.pool_main->take(api.nvnTextureBuilderGetStorageSize(&b), api.nvnTextureBuilderGetStorageAlignment(&b));
    api.nvnTextureBuilderSetStorage(&b, app.pool_main->obj.get(), off);
    NVNtexture cube{};
    REQUIRE(api.nvnTextureInitialize(&cube, &b));
    auto cmd = app.make_cmdbuf();
    REQUIRE(cmd);
    auto* c = cmd->obj.get();
    constexpr float corners[][3] = {{-1,-1,.5}, {1,-1,.5}, {1,1,.5}, {-1,1,.5}};
    constexpr uint8_t indices[] = {0,1,2,3};
    auto vb = app.make_buffer(sizeof corners, corners), ib = app.make_buffer(sizeof indices, indices);
    auto rb = app.make_buffer((8*8 + 4*4 + 2*2) * faces * 4);
    REQUIRE(vb.ptr && ib.ptr && rb.ptr);
    NVNprogram guest{};
    auto* program = new Program;
    program->stage[0] = &vs; program->stage[1] = &fs; program->linked = true;
    bind_guest(&guest, program);
    auto view = [&](int face, int mip) {
        NVNtextureView v{};
        api.nvnTextureViewSetDefaults(&v);
        api.nvnTextureViewSetLevels(&v, mip, 1);
        api.nvnTextureViewSetLayers(&v, face, 1);
        return v;
    };
    auto bind = [&](int face, int mip) {
        const auto v = view(face, mip);
        const NVNtextureView* views[] = {&v};
        const NVNtexture* targets[] = {&cube};
        api.nvnCommandBufferSetRenderTargets(c, 1, targets, views, nullptr, nullptr);
        api.nvnCommandBufferSetViewport(c, 0, 0, side >> mip, side >> mip);
        api.nvnCommandBufferSetScissor(c, 0, 0, side >> mip, side >> mip);
    };
    constexpr float red[4] = {1,0,0,1};
    api.nvnCommandBufferBeginRecording(c);
    for (int face = 0; face < faces; ++face) for (int mip = 0; mip < levels; ++mip) {
        bind(face, mip);
        api.nvnCommandBufferClearColor(c, 0, red, 15);
    }
    app.end_and_submit(*cmd);
    app.finish();
    const auto before = gpu::counters().passes.load();
    api.nvnCommandBufferBeginRecording(c);
    bind_quad_state(api, c, &guest, vb.address, vb.size);
    // Skip one level per face and draw into one column of each other mip.
    for (int face = 6; face < faces; ++face) for (int mip = 0; mip < levels; ++mip) {
        if ((face & 1) && mip == 1) continue;
        bind(face, mip);
        api.nvnCommandBufferSetScissor(c, face % (side >> mip), 0, 1, side >> mip);
        api.nvnCommandBufferDrawElements(c, NVN_DRAW_PRIMITIVE_QUADS, NVN_INDEX_TYPE_UNSIGNED_BYTE, 4, ib.address);
    }
    size_t pos = 0;
    for (int face = 0; face < faces; ++face) for (int mip = 0; mip < levels; ++mip) {
        const int dim = side >> mip;
        auto v = view(face, mip);
        NVNcopyRegion area{0,0,0,dim,dim,1};
        api.nvnCommandBufferCopyTextureToBuffer(c, &cube, &v, &area, rb.address + pos, NVN_COPY_FLAGS_NONE);
        pos += dim*dim*4;
    }
    app.end_and_submit(*cmd);
    app.finish();
    if (app.dev->properties().vendorID == 0x106b && app.dev->features().vertex_layer_ext)
        CHECK_EQ(gpu::counters().passes.load() - before, 2ull);
    pos = 0;
    unsigned wrong = 0;
    for (int face = 0; face < faces; ++face) for (int mip = 0; mip < levels; ++mip) {
        const int dim = side >> mip;
        for (int y = 0; y < dim; ++y) for (int x = 0; x < dim; ++x) {
            const bool white = face >= 6 && !((face & 1) && mip == 1) && x == face % dim;
            auto* pix = rb.ptr + pos;
            wrong += pix[0] != 255 || pix[1] != (white ? 255 : 0) || pix[2] != (white ? 255 : 0) || pix[3] != 255;
            pos += 4;
        }
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(app.validation().errors, 0ull);
    api.nvnTextureFinalize(&cube);
    unbind_guest(&guest);
    app.shutdown();
}
