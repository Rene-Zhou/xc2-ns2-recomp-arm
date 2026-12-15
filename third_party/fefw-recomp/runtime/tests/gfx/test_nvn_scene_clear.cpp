// SPDX-License-Identifier: GPL-3.0-or-later
// NVN scene oracle 1: clears through the NVN API (device, queue, pools, window texture, command buffer), presents and reads the
// frame back. The first end-to-end test of the back end: the pixels must be exactly what the game asked for.
#include <algorithm>
#include <chrono>
#include <filesystem>
#include "nxrt/config.h"
#include "nvn_app.h"
#include "nvn_gpu_internal.h"
#include "nvn_spirv_patch.h"
#include "nvn_pipeline.h"
#include "nxrt/memory.h"
NXTEST_GROUP(gfx_nvn_scene_clear)

using namespace nvnapp;

NXTEST(clear_color_reaches_the_screen) {
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    REQUIRE(app.init(o));
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    const int idx = app.acquire();
    REQUIRE(idx >= 0);
    NVNtexture* targets[] = {app.window_textures[idx]->obj.get()};
    app.api.nvnCommandBufferBeginRecording(cb->obj.get());
    app.api.nvnCommandBufferSetRenderTargets(cb->obj.get(), 1, targets, nullptr, nullptr, nullptr);
    app.api.nvnCommandBufferSetViewport(cb->obj.get(), 0, 0, 64, 48);
    app.api.nvnCommandBufferSetScissor(cb->obj.get(), 0, 0, 64, 48);
    const float red[4] = {1.0f, 0.0f, 0.25f, 1.0f};
    app.api.nvnCommandBufferClearColor(cb->obj.get(), 0, red, NVN_CLEAR_COLOR_MASK_RGBA);
    app.end_and_submit(*cb);
    std::vector<uint8_t> px;
    REQUIRE(app.present_and_capture(idx, &px));
    size_t wrong = 0;
    for (size_t i = 0; i < px.size(); i += 4)
        if (px[i] != 255 || px[i + 1] != 0 || std::abs(px[i + 2] - 64) > 1) ++wrong;
    std::printf("    frame %ux%u first pixel %d %d %d %d, %zu of %zu pixels wrong\n", app.width, app.height, px[0], px[1], px[2], px[3], wrong, px.size() / 4);
    CHECK_EQ(wrong, 0u);
    const auto v = app.validation();
    std::printf("    validation: %llu errors, %llu warnings %s\n", static_cast<unsigned long long>(v.errors), static_cast<unsigned long long>(v.warnings), v.first_error.c_str());
    CHECK_EQ(v.errors, 0ull);
    const auto st = nxrt::nvn::backend_stats();
    std::printf("    submits %llu passes %llu clears %llu presents %llu pools %llu\n", static_cast<unsigned long long>(st.submits), static_cast<unsigned long long>(st.passes),
                static_cast<unsigned long long>(st.clears), static_cast<unsigned long long>(st.presents), static_cast<unsigned long long>(st.pools_imported));
    CHECK(st.clears >= 1);
    app.shutdown();
}

NXTEST(frame_csv_flush_preserves_final_present) {
    const auto path = std::filesystem::temp_directory_path() /
        ("nxrt-frame-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".csv");
    nxrt::config_set("nvn", "frame_csv", path.string().c_str());
    App app;
    REQUIRE(app.init());
    for (int i = 0; i < 3; ++i) {
        const int idx = app.acquire();
        REQUIRE(idx >= 0);
        app.api.nvnQueuePresentTexture(app.queue.get(), app.window.get(), idx);
        app.finish();
    }
    nxrt::nvn::backend_flush_caches();
    std::ifstream csv(path, std::ios::binary);
    std::string row;
    REQUIRE(std::getline(csv, row) && row.starts_with("present,start_ms,end_ms,wait_ms,game_fps"));
    for (int n = 1; n <= 3; ++n) {
        REQUIRE(std::getline(csv, row));
        CHECK(row.starts_with(std::to_string(n) + ",") && std::count(row.begin(), row.end(), ',') == 4);
        CHECK(!csv.eof());  // getline consumed a complete, newline-terminated row
    }
    CHECK(!std::getline(csv, row));
    csv.close();
    nxrt::nvn::shutdown_backend();  // include destruction of the last present's resources in the validation check
    CHECK_EQ(app.validation().errors, 0ull);
    nxrt::config_set("nvn", "frame_csv", "");
    std::filesystem::remove(path);
}

NXTEST(consecutive_color_clears_share_a_pass_and_keep_each_value) {
    App app;
    REQUIRE(app.init());
    auto cb = app.make_cmdbuf();
    REQUIRE(cb);
    auto* c = cb->obj.get();
    std::unique_ptr<Tex> targets[4];
    App::Buf reads[4];
    const float values[4][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {1, 1, 1, 1}};
    for (unsigned i = 0; i < 4; ++i) {
        targets[i] = app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16);
        REQUIRE(targets[i]);
        reads[i] = app.make_buffer(16 * 16 * 4);
    }
    auto clear = [&](const NVNtexture* t, const float* value, int width) {
        app.api.nvnCommandBufferSetRenderTargets(c, 1, &t, nullptr, nullptr, nullptr);
        app.api.nvnCommandBufferSetScissor(c, 0, 0, width, 16);
        app.api.nvnCommandBufferClearColor(c, 0, value, NVN_CLEAR_COLOR_MASK_RGBA);
    };
    for (unsigned round = 0; round < 2; ++round) {
        const auto before = nxrt::nvn::backend_stats();
        app.api.nvnCommandBufferBeginRecording(c);
        for (unsigned i = 0; i < 4; ++i) {
            app.api.nvnCommandBufferSetRenderTargets(c, 0, nullptr, nullptr, nullptr, nullptr);
            clear(targets[i]->obj.get(), values[round ? i : 3], 16);
        }
        app.end_and_submit(*cb);
        app.finish();
        const auto after = nxrt::nvn::backend_stats();
        CHECK_EQ(after.clears - before.clears, 4ull);
        CHECK_EQ(after.passes - before.passes, round ? 1ull : 4ull);
    }
    // Two objects over the same storage must remain ordered after the alias
    // has acquired its shared image. A narrow scissor must preserve the rest.
    NVNtextureBuilder builder{};
    app.api.nvnTextureBuilderSetDevice(&builder, app.device.get());
    app.api.nvnTextureBuilderSetDefaults(&builder);
    app.api.nvnTextureBuilderSetTarget(&builder, NVN_TEXTURE_TARGET_2D);
    app.api.nvnTextureBuilderSetSize2D(&builder, 16, 16);
    app.api.nvnTextureBuilderSetFormat(&builder, NVN_FORMAT_RGBA8);
    app.api.nvnTextureBuilderSetStorage(&builder, app.pool_main->obj.get(), targets[0]->offset);
    NVNtexture alias{};
    REQUIRE(app.api.nvnTextureInitialize(&alias, &builder));
    app.api.nvnCommandBufferBeginRecording(c);
    clear(&alias, values[2], 16);
    clear(targets[0]->obj.get(), values[3], 16);
    clear(&alias, values[0], 16);
    clear(targets[3]->obj.get(), values[3], 16);
    clear(targets[3]->obj.get(), values[2], 8);
    for (unsigned i = 0; i < 4; ++i)
        app.api.nvnCommandBufferCopyTextureToBuffer(c, targets[i]->obj.get(), nullptr, nullptr, reads[i].address, 0);
    app.end_and_submit(*cb);
    app.finish();
    size_t wrong = 0;
    for (unsigned i = 0; i < 4; ++i) {
        for (unsigned pixel = 0; pixel < 16 * 16; ++pixel) {
            const auto* expected = values[i == 3 && pixel % 16 < 8 ? 2 : i];
            for (unsigned channel = 0; channel < 4; ++channel)
                if (reads[i].ptr[4 * pixel + channel] != expected[channel] * 255) ++wrong;
        }
        app.api.nvnTextureFinalize(targets[i]->obj.get());
    }
    app.api.nvnTextureFinalize(&alias);
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
}

NXTEST(scissored_clear_at_pass_start_preserves_other_pixels) {
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    REQUIRE(app.init(o));
    const int idx = app.acquire();
    REQUIRE(idx >= 0);
    NVNtexture* targets[] = {app.window_textures[idx]->obj.get()};
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
    for (unsigned i = 0; i < 2; ++i) {
        app.api.nvnCommandBufferBeginRecording(cb->obj.get());
        app.api.nvnCommandBufferSetRenderTargets(cb->obj.get(), 1, targets, nullptr, nullptr, nullptr);
        app.api.nvnCommandBufferSetScissor(cb->obj.get(), 0, 0, i ? 32 : 64, 48);
        app.api.nvnCommandBufferClearColor(cb->obj.get(), 0, i ? green : red, NVN_CLEAR_COLOR_MASK_RGBA);
        if (i) {
            // Both fragment-order scopes must preserve the unaffected texels
            // across the next pass and through the final presentation read.
            app.api.nvnCommandBufferBarrier(cb->obj.get(), NVN_BARRIER_ORDER_FRAGMENTS_BIT);
            app.api.nvnCommandBufferSetScissor(cb->obj.get(), 0, 0, 16, 48);
            const float blue[4] = {0, 0, 1, 1};
            app.api.nvnCommandBufferClearColor(cb->obj.get(), 0, blue, NVN_CLEAR_COLOR_MASK_RGBA);
            app.api.nvnCommandBufferBarrier(cb->obj.get(), NVN_BARRIER_ORDER_FRAGMENTS_TILED_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
        }
        app.end_and_submit(*cb);
        app.finish();
    }
    std::vector<uint8_t> px;
    REQUIRE(app.present_and_capture(idx, &px));
    size_t wrong = 0;
    for (size_t i = 0; i < px.size(); i += 4) {
        const size_t x = (i / 4) % o.width;
        if (px[i] != (x >= 32 ? 255 : 0) || px[i + 1] != (x >= 16 && x < 32 ? 255 : 0) || px[i + 2] != (x < 16 ? 255 : 0)) ++wrong;
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
}

NXTEST(array_attachment_revisit_preserves_previous_layers_and_mips) {
    App app;
    REQUIRE(app.init());
    auto& api = app.api;
    NVNtextureBuilder b{};
    api.nvnTextureBuilderSetDevice(&b, app.device.get());
    api.nvnTextureBuilderSetDefaults(&b);
    api.nvnTextureBuilderSetTarget(&b, NVN_TEXTURE_TARGET_2D_ARRAY);
    api.nvnTextureBuilderSetSize3D(&b, 16, 16, 2);
    api.nvnTextureBuilderSetLevels(&b, 2);
    api.nvnTextureBuilderSetFormat(&b, NVN_FORMAT_RGBA8);
    const auto offset = app.pool_main->take(api.nvnTextureBuilderGetStorageSize(&b), api.nvnTextureBuilderGetStorageAlignment(&b));
    api.nvnTextureBuilderSetStorage(&b, app.pool_main->obj.get(), offset);
    NVNtexture tex{};
    REQUIRE(api.nvnTextureInitialize(&tex, &b));
    const NVNtexture* target = &tex;
    NVNtextureView views[3]{};
    for (unsigned i = 0; i < 3; ++i) {
        api.nvnTextureViewSetDefaults(&views[i]);
        api.nvnTextureViewSetLevels(&views[i], i == 2 ? 1 : 0, 1);
        api.nvnTextureViewSetLayers(&views[i], i == 0 ? 0 : 1, 1);
    }
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    NVNcommandBuffer* c = cb->obj.get();
    api.nvnCommandBufferBeginRecording(c);
    const float color[3][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};
    auto clear = [&](unsigned index, unsigned channel, int width) {
        const NVNtextureView* view = &views[index];
        api.nvnCommandBufferSetRenderTargets(c, 1, &target, &view, nullptr, nullptr);
        api.nvnCommandBufferSetScissor(c, 0, 0, width, 16);
        api.nvnCommandBufferClearColor(c, 0, color[channel], NVN_CLEAR_COLOR_MASK_RGBA);
    };
    for (unsigned i = 0; i < 3; ++i) clear(i, i, 16);
    clear(0, 2, 8);  // LOAD the original red layer and overwrite only the left half.
    App::Buf readbacks[3];
    for (unsigned i = 0; i < 3; ++i) {
        const int w = i == 2 ? 8 : 16;
        readbacks[i] = app.make_buffer(w * w * 4);
        api.nvnCommandBufferCopyTextureToBuffer(c, &tex, &views[i], nullptr, readbacks[i].address, 0);
    }
    app.end_and_submit(*cb);
    app.finish();
    size_t wrong = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned width = i == 2 ? 8 : 16;
        for (unsigned pixel = 0; pixel < width * width; ++pixel) {
            const unsigned channel = i == 0 && pixel % width < 8 ? 2 : i;
            const auto* p = readbacks[i].ptr + 4 * pixel;
            if (p[channel] != 255 || p[(channel + 1) % 3] || p[(channel + 2) % 3] || p[3] != 255) ++wrong;
        }
    }
    CHECK_EQ(wrong, 0u);
    api.nvnTextureFinalize(&tex);
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
}

NXTEST(mixed_color_attachments_keep_their_fragment_output_types) {
    using namespace nxrt::nvn::be;
    // Synthetic fragment shader storing vec4(1.0) to locations 0 and 1.
    std::vector<uint32_t> module{0x07230203, 0x00010000, 0, 12, 0};
    auto op = [&](uint32_t opcode, std::initializer_list<uint32_t> args) {
        module.push_back(static_cast<uint32_t>(args.size() + 1) << 16 | opcode);
        module.insert(module.end(), args.begin(), args.end());
    };
    op(17, {1});                               // OpCapability Shader
    op(14, {0, 1});                            // OpMemoryModel Logical GLSL450
    op(15, {4, 10, 0x6e69616d, 0, 8, 9});      // OpEntryPoint Fragment %10 "main" %8 %9
    op(16, {10, 7});                           // OriginUpperLeft
    op(71, {8, 30, 0});                        // Location 0
    op(71, {9, 30, 1});                        // Location 1
    op(19, {1});                               // void
    op(22, {2, 32});                           // float
    op(23, {3, 2, 4});                         // vec4
    op(32, {4, 3, 3});                         // pointer to Output vec4
    op(33, {5, 1});                            // void()
    op(43, {2, 6, 0x3f800000});                // 1.0
    op(44, {3, 7, 6, 6, 6, 6});                // vec4(1.0)
    op(59, {4, 8, 3}); op(59, {4, 9, 3});      // output variables
    op(54, {1, 10, 0, 5}); op(248, {11});      // main, entry block
    op(62, {8, 7}); op(62, {9, 7});            // stores
    op(253, {}); op(56, {});                   // return, end function

    for (uint32_t mask : {1u, 2u, 3u}) {
        std::vector<uint32_t> result;
        REQUIRE(gpu::spirv_outputs_to_uint(module, result, mask));
        ShaderReflection reflection;
        REQUIRE(reflect_spirv(result.data(), result.size(), reflection));
        REQUIRE(reflection.outputs.size() == 2);
        for (const ShaderIo& output : reflection.outputs) {
            REQUIRE(output.location < 2);
            CHECK(output.type == ((mask & (1u << output.location)) ? ScalarType::Uint : ScalarType::Float));
        }
    }
}

NXTEST(offset_pool_buffer_copy_is_visible_to_the_cpu) {
    // A valid NVN pool can start and end on 4 KiB boundaries inside a larger host page (Apple Silicon).
    struct Storage : HostMem {
        ~Storage() { release(); }
    } backing;
    App app;
    REQUIRE(app.init());
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    constexpr size_t backing_size = 64 * 1024, pool_start = 4096, pool_size = 32 * 1024;
    REQUIRE(backing.alloc(backing_size));
    std::memset(backing.view, 0x55, backing_size);
    NVNmemoryPoolBuilder builder{};
    NVNmemoryPool pool{};
    app.api.nvnMemoryPoolBuilderSetDevice(&builder, app.device.get());
    app.api.nvnMemoryPoolBuilderSetDefaults(&builder);
    app.api.nvnMemoryPoolBuilderSetStorage(&builder, backing.view + pool_start, pool_size);
    app.api.nvnMemoryPoolBuilderSetFlags(&builder, NVN_MEMORY_POOL_FLAGS_CPU_CACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    REQUIRE(app.api.nvnMemoryPoolInitialize(&pool, &builder));
    const auto address = app.api.nvnMemoryPoolGetBufferAddress(&pool);
    auto* mapped = static_cast<uint8_t*>(app.api.nvnMemoryPoolMap(&pool));
    REQUIRE(mapped == backing.view + pool_start);

    // The source crosses a 4 KiB boundary. The destination ends at the pool boundary.
    constexpr size_t count = 16, bytes = count * sizeof(uint32_t);
    constexpr size_t src = 4096 - bytes / 2, dst = pool_size - bytes;
    uint32_t pattern[count];
    for (uint32_t round = 1; round <= 2; ++round) {
        for (size_t i = 0; i < count; ++i) pattern[i] = round * 0x12340000u + static_cast<uint32_t>(i);
        std::memcpy(mapped + src, pattern, bytes);
        app.api.nvnMemoryPoolFlushMappedRange(&pool, src, bytes);
        app.api.nvnCommandBufferBeginRecording(cb->obj.get());
        app.api.nvnCommandBufferCopyBufferToBuffer(cb->obj.get(), address + src, address + dst, bytes, 0);
        app.end_and_submit(*cb);
        app.finish();
        app.api.nvnMemoryPoolInvalidateMappedRange(&pool, dst, bytes);
        CHECK_EQ(std::memcmp(mapped + dst, pattern, bytes), 0);
    }
    // Check all untouched bytes, including both sides of the logical pool inside the host allocation.
    size_t changed = 0;
    for (size_t i = 0; i < backing_size; ++i) {
        if (i >= pool_start + src && i < pool_start + src + bytes) continue;
        if (i >= pool_start + dst && i < pool_start + dst + bytes) continue;
        if (backing.view[i] != 0x55) ++changed;
    }
    CHECK_EQ(changed, 0u);
    app.api.nvnMemoryPoolFinalize(&pool);
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
}

namespace {
#include "present_shaders.inc"
}

NXTEST(single_and_multi_draw_occlusion_results) {
    using namespace nxrt::nvn::be;
    ShaderInfo vs, fs;
    vs.stage = ShaderStage::Vertex;
    vs.hash = "unit-fullscreen-vertex";
    vs.set_spirv({std::begin(kPresentVert), std::end(kPresentVert)});
    // Empty fragment main, with no discard or depth output.
    fs.stage = ShaderStage::Fragment;
    fs.hash = "unit-visibility-fragment";
    fs.set_spirv({0x07230203, 0x00010000, 0, 5, 0, 0x20011, 1, 0x3000e, 0, 1,
                  0x5000f, 4, 3, 0x6e69616d, 0, 0x30010, 3, 7, 0x20013, 1, 0x30021, 2, 1,
                  0x50036, 1, 3, 0, 2, 0x200f8, 4, 0x100fd, 0x10038});
    REQUIRE(reflect_spirv(vs.spirv.data(), vs.spirv.size(), vs.refl));
    REQUIRE(reflect_spirv(fs.spirv.data(), fs.spirv.size(), fs.refl));
    App app;
    REQUIRE(app.init());
    NVNprogram guest{};
    auto* prog = new Program;
    prog->stage[0] = &vs;
    prog->stage[1] = &fs;
    prog->linked = true;
    bind_guest(&guest, prog);
    auto cb = app.make_cmdbuf();
    REQUIRE(cb);
    auto reports = app.make_buffer(80);
    std::memset(reports.ptr, 0xff, reports.size);
    auto tex = app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16, 0, 1, false);
    REQUIRE(tex);
    const NVNtexture* target = tex->obj.get();
    auto* c = cb->obj.get();
    auto& api = app.api;
    auto child = app.make_cmdbuf();
    REQUIRE(child);
    api.nvnCommandBufferBeginRecording(child->obj.get());
    api.nvnCommandBufferReportCounter(child->obj.get(), NVN_COUNTER_TYPE_SAMPLES_PASSED, reports.address + 64);
    const NVNcommandHandle report_from_child = api.nvnCommandBufferEndRecording(child->obj.get());
    const auto discarded = gpu::counters().unreported_occlusion_resets.load();
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferSetRenderTargets(c, 1, &target, nullptr, nullptr, nullptr);
    api.nvnCommandBufferSetViewport(c, 0, 0, 16, 16);
    api.nvnCommandBufferSetScissor(c, 0, 0, 16, 16);
    api.nvnCommandBufferBindProgram(c, &guest, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    NVNpolygonState polygon{};
    api.nvnPolygonStateSetDefaults(&polygon);
    api.nvnPolygonStateSetCullFace(&polygon, NVN_FACE_NONE);
    api.nvnCommandBufferBindPolygonState(c, &polygon);
    auto depth = app.make_texture_2d(NVN_FORMAT_DEPTH32F, 16, 16);
    REQUIRE(depth);
    api.nvnCommandBufferSetRenderTargets(c, 1, &target, nullptr, depth->obj.get(), nullptr);
    NVNdepthStencilState ds{};
    api.nvnDepthStencilStateSetDefaults(&ds);
    api.nvnDepthStencilStateSetDepthTestEnable(&ds, true);
    api.nvnDepthStencilStateSetDepthWriteEnable(&ds, true);
    api.nvnDepthStencilStateSetDepthFunc(&ds, NVN_DEPTH_FUNC_ALWAYS);
    api.nvnCommandBufferBindDepthStencilState(c, &ds);
    api.nvnCommandBufferClearDepthStencil(c, 1.0f, 1, 0, 0);
    api.nvnCommandBufferSetDepthRange(c, 0.25f, 0.25f);
    api.nvnCommandBufferSetScissor(c, 0, 0, 8, 16);
    const uint16_t idx[] = {0, 0, 0, 0, 1, 2, 0, 0, 0};
    auto ib = app.make_buffer(sizeof idx, idx);
    NVNvertexStreamState stream{};
    api.nvnVertexStreamStateSetDefaults(&stream);
    api.nvnVertexStreamStateSetStride(&stream, 12);
    auto bind = [&] {
        api.nvnCommandBufferBindVertexBuffer(c, 0, ib.address, ib.size);
        api.nvnCommandBufferBindVertexStreamState(c, 1, &stream);
    };
    auto indexed = [&](unsigned first) {
        api.nvnCommandBufferDrawElements(c, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT,
                                         3, ib.address + first * sizeof(uint16_t));
    };
    const uint64_t merged = gpu::counters().merged_indexed_draws.load();
    bind();
    indexed(0);          // degenerate
    bind();
    indexed(3);          // consecutive: rasterizes the left half after the first three indices
    api.nvnCommandBufferSetScissor(c, 8, 0, 8, 16);
    indexed(6);          // state boundary, also degenerate
    api.nvnDepthStencilStateSetDepthWriteEnable(&ds, false);
    api.nvnDepthStencilStateSetDepthFunc(&ds, NVN_DEPTH_FUNC_EQUAL);
    api.nvnCommandBufferBindDepthStencilState(c, &ds);
    api.nvnCommandBufferSetScissor(c, 0, 0, 16, 16);
    api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, reports.address + 48);
    api.nvnCommandBufferSetRenderTargets(c, 1, &target, nullptr, nullptr, nullptr);
    // The first window is overwritten. The second is observed in a called list.
    api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    api.nvnCommandBufferCallCommands(c, 1, &report_from_child);
    for (unsigned i = 0; i < 3; ++i) {
        api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
        if (i == 2) api.nvnCommandBufferSetScissor(c, 0, 0, 0, 0);
        api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
        if (i == 1) api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
        api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, reports.address + 16 * i);
    }
    app.end_and_submit(*cb);
    app.finish();
    const auto* words = reinterpret_cast<const uint64_t*>(reports.ptr);
    CHECK_EQ(gpu::counters().merged_indexed_draws.load() - merged, 1ull);
    CHECK_EQ(gpu::counters().unreported_occlusion_resets.load() - discarded, 1ull);
    CHECK(words[8] > 0 && words[8] != UINT64_MAX);
    if (app.dev->features().occlusion_query_precise) CHECK_EQ(words[8], words[0]);
    if (app.dev->features().occlusion_query_precise) CHECK_EQ(words[6], 8u * 16u);
    CHECK(words[0] > 0 && words[0] != UINT64_MAX);
    CHECK(words[2] > 0 && words[2] != UINT64_MAX);
    if (app.dev->features().occlusion_query_precise) CHECK_EQ(words[2], 2 * words[0]);
    CHECK_EQ(words[4], 0ull);
    CHECK_EQ(app.validation().errors, 0ull);
    unbind_guest(&guest);
    app.shutdown();
}

NXTEST(occlusion_reports_survive_query_ring_reuse) {
    using namespace nxrt;
    using namespace nxrt::nvn::be;
    struct Heap {
        bool owned = false;
        ~Heap() { if (owned) mem::shutdown(); }
    } heap;
    App app;
    REQUIRE(app.init());
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    constexpr size_t bytes = 64 * 1024;
    App::Buf reports{};
    NVNmemoryPool report_pool{};
    const bool captured = gpu::mirror_capture_on() && app.dev->features().external_memory_host;
    if (captured) {
        // A second mapped view of a real guest heap makes the report destination
        // eligible for the same mirror path used by the retail renderer.
        REQUIRE(!mem::heap_exists());
        REQUIRE(mem::heap_create(bytes));
        heap.owned = true;
        REQUIRE(mem::heap_commit(0, bytes));
        NVNmemoryPoolBuilder builder{};
        app.api.nvnMemoryPoolBuilderSetDevice(&builder, app.device.get());
        app.api.nvnMemoryPoolBuilderSetDefaults(&builder);
        app.api.nvnMemoryPoolBuilderSetStorage(&builder, reinterpret_cast<void*>(mem::kHeapBase), bytes);
        app.api.nvnMemoryPoolBuilderSetFlags(&builder, NVN_MEMORY_POOL_FLAGS_CPU_CACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
        REQUIRE(app.api.nvnMemoryPoolInitialize(&report_pool, &builder));
        reports = {app.api.nvnMemoryPoolGetBufferAddress(&report_pool),
                   static_cast<uint8_t*>(app.api.nvnMemoryPoolMap(&report_pool)), bytes};
        bool using_mirror = false;
        gpu::run_frame_sync([&](gpu::Frame& f) {
            gpu::mirror_begin_submit(f, true);
            using_mirror = gpu::mirror_capture_bind(reports.address, 16, false).snapped;
            gpu::mirror_capture_end(f.cb);
            gpu::mirror_end_submit();
        });
        CHECK(using_mirror);
    } else {
        reports = app.make_buffer(bytes);
    }
    // Contiguous slots, a strided run, reverse order, a report straddling a
    // guest-page boundary, and a report at the same address after wrap.
    constexpr size_t offsets[] = {32, 48, 64, 80, 112, 144, 176, 128, 4088, 4160};
    constexpr size_t snapshot = 8192;
    std::memset(reports.ptr, 0xff, reports.size);
    auto* c = cb->obj.get();
    app.api.nvnCommandBufferBeginRecording(c);
    app.api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, reports.address);
    // Cross a list boundary for unreported slots so this test still exercises a
    // complete hardware ring rotation when local overwritten windows are skipped.
    auto child = app.make_cmdbuf();
    REQUIRE(child);
    app.api.nvnCommandBufferBeginRecording(child->obj.get());
    app.api.nvnCommandBufferSetScissor(child->obj.get(), 0, 0, 16, 16);
    const NVNcommandHandle set_scissor = app.api.nvnCommandBufferEndRecording(child->obj.get());
    for (unsigned i = 0; i < 2050; ++i) {
        app.api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
        if (i < std::size(offsets)) {
            app.api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, reports.address + offsets[i]);
            if (i == 3)
                app.api.nvnCommandBufferCopyBufferToBuffer(c, reports.address + offsets[1], reports.address + snapshot, 16, 0);
        }
        if (i >= std::size(offsets) && i < 2049)
            app.api.nvnCommandBufferCallCommands(c, 1, &set_scissor);
        if (i == 2049)
            app.api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, reports.address + offsets[1]);
    }
    constexpr size_t xfb = 512;
    const bool xfb_queries = app.dev->features().transform_feedback && app.dev->features().transform_feedback_queries;
    if (xfb_queries) {
        for (unsigned i = 0; i < 3; ++i) {
            app.api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
            // No completed feedback section for this control address: no vertices.
            // Its primitive count is still obtained from the two-result Vulkan query.
            app.api.nvnCommandBufferDrawTransformFeedback(c, NVN_DRAW_PRIMITIVE_TRIANGLES, reports.address + snapshot + 64);
            app.api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, reports.address + xfb + i * 16);
        }
    }
    app.end_and_submit(*cb);
    app.finish();
    uint64_t last = 0;
    auto check = [&](size_t offset) {
        uint64_t words[2];
        std::memcpy(words, reports.ptr + offset, sizeof words);
        CHECK_EQ(words[0], 0ull);
        CHECK(words[1] != 0 && words[1] != UINT64_MAX && words[1] >= last);
        last = words[1];
    };
    check(0);
    for (size_t offset : offsets) check(offset == offsets[1] ? snapshot : offset);
    check(offsets[1]);
    if (xfb_queries) for (unsigned i = 0; i < 3; ++i) check(xfb + i * 16);
    // The strided and cross-page copies must leave inter-record padding intact.
    size_t changed = 0;
    for (size_t i = 0; i < reports.size; ++i) {
        if (i < 16 || (i >= snapshot && i < snapshot + 16) || (xfb_queries && i >= xfb && i < xfb + 48)) continue;
        if (reports.ptr[i] != 0xff &&
            std::none_of(std::begin(offsets), std::end(offsets), [i](size_t at) { return i >= at && i < at + 16; })) ++changed;
    }
    CHECK_EQ(changed, 0u);
    if (captured) app.api.nvnMemoryPoolFinalize(&report_pool);
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
}

NXTEST(readonly_depth_specialization_follows_the_fragment_shader_words) {
    using namespace nxrt::nvn::be;
    // A complete fragment module with a single OpKill.
    const std::vector<uint32_t> pure = {
        0x07230203, 0x00010000, 0, 5, 0,
        0x20011, 1,                          // OpCapability Shader
        0x3000e, 0, 1,                       // OpMemoryModel Logical GLSL450
        0x5000f, 4, 3, 0x6e69616d, 0,        // OpEntryPoint Fragment %3 "main"
        0x30010, 3, 7,                       // OpExecutionMode %3 OriginUpperLeft
        0x20013, 1, 0x30021, 2, 1,           // void and function type
        0x50036, 1, 3, 0, 2, 0x200f8, 4,    // OpFunction, OpLabel
        0x100fc, 0x10038,                    // OpKill, OpFunctionEnd
    };
    ShaderInfo shader;
    shader.stage = ShaderStage::Fragment;
    shader.set_spirv(pure);
    REQUIRE(shader.readonly_depth_mode == 15u);
    CHECK(shader.merge_indexed_draws);
    // Exercise the classifier's exclusions by injecting individual SPIR-V
    // instructions. A reload must also clear the previous positive result.
    auto rejects = [&](std::initializer_list<uint32_t> insn) {
        auto words = pure;
        words.insert(words.begin() + 18, insn);
        shader.set_spirv(std::move(words));
        CHECK_EQ(shader.readonly_depth_mode, 0u);
        CHECK(!shader.merge_indexed_draws);
    };
    rejects({0x30010, 3, 12});          // DepthReplacing
    rejects({0x30010, 3, 9});           // already EarlyFragmentTests
    rejects({0x40047, 4, 11, 7});       // PrimitiveId resets at a draw boundary
    rejects({0x40047, 4, 11, 4426});    // DrawIndex
    rejects({0x40047, 4, 11, 23});      // HelperInvocation builtin
    rejects({0x50048, 4, 0, 11, 20});   // SampleMask in an interface block
    rejects({0x30047, 4, 3});           // BufferBlock (legacy SSBO)
    rejects({0x40020, 4, 5349, 1});     // physical pointer, even with no global variable
    rejects({0x40063, 1, 2, 3});        // OpImageWrite
    rejects({0x6014d, 1, 2, 3, 4, 5});  // subgroup operation
    rejects({0x700ea, 1, 2, 3, 4, 5, 6}); // OpAtomicIAdd
    auto words = pure;
    words[8] = 5348;                     // PhysicalStorageBuffer64
    shader.set_spirv(std::move(words));
    CHECK_EQ(shader.readonly_depth_mode, 0u);
    words = pure;
    words[words.size() - 2] = 0x100fd;   // OpReturn instead of discard
    shader.set_spirv(std::move(words));
    CHECK_EQ(shader.readonly_depth_mode, 0u);
    CHECK(shader.merge_indexed_draws); // no discard needed to join ordinary triangles
    shader.set_spirv(pure);
    CHECK_EQ(shader.readonly_depth_mode, 15u);
    shader.set_spirv({});
    CHECK(!shader.merge_indexed_draws);
    CHECK_EQ(shader.readonly_depth_mode, 0u);
}

static std::vector<uint32_t> fragment_sample_loop(bool volume = false) {
    // Synthetic fragment module: sample a combined sampler in a loop, then discard.
    std::vector<uint32_t> words = {
        0x07230203, 0x00010000, 0, 22, 0,
        0x20011, 1, 0x3000e, 0, 1, 0x5000f, 4, 1, 0x6e69616d, 0, 0x30010, 1, 7,
        0x50005, 13, 0x745f7066, 0x6263745f, 16735,   // OpName %13 "fp_t_tcb_A"
        0x40047, 13, 34, 2, 0x40047, 13, 33, 128,    // set 2, binding 128
        0x20013, 2, 0x20014, 3, 0x30016, 4, 32, 0x40017, 5, 4, volume ? 3u : 2u, 0x40017, 6, 4, 4,
        0x90019, 7, 4, volume ? 2u : 1u, 0, 0, 0, 1, 0, 0x3001b, 8, 7, 0x40020, 9, 0, 8,
        0x30021, 10, 2, 0x4002b, 4, 11, 0, volume ? 0x6002cu : 0x5002cu, 5, 12, 11, 11,
    };
    if (volume) words.push_back(11);  // the third sampling coordinate
    words.insert(words.end(), {
        0x4003b, 9, 13, 0, 0x3002a, 3, 14, 0x50036, 2, 1, 0, 10,
        0x200f8, 15, 0x200f9, 16, 0x200f8, 16, 0x400f6, 17, 18, 0, 0x200f9, 19,
        0x200f8, 19, 0x4003d, 8, 20, 13, 0x50057, 6, 21, 20, 12,   // implicit LOD
        0x400fa, 14, 18, 17, 0x200f8, 18, 0x200f9, 16, 0x200f8, 17, 0x100fc, 0x10038,
    });
    return words;
}

NXTEST(compact_rg_requires_all_sample_uses_to_observe_red_or_green) {
    using namespace nxrt::nvn::be;
    auto words = fragment_sample_loop();
    words[3] = 25;
    words.insert(words.begin() + 109, {
        0x50051, 4, 22, 21, 0,             // extract R from the first sample
        0x50057, 6, 23, 20, 12,            // sample again
        0x7004f, 5, 24, 23, 23, 4, 1,      // shuffle R/G from the second sample
    });
    ShaderInfo fs;
    REQUIRE(reflect_spirv(words.data(), words.size(), fs.refl));
    fs.stage = fs.refl.stage;
    fs.set_spirv(words);
    CHECK_EQ(fs.rg_sample_bindings, 1ull);
    auto blue = words;
    blue[113] = 2;
    fs.set_spirv(std::move(blue));
    CHECK_EQ(fs.rg_sample_bindings, 0ull);
    auto alpha = words;
    alpha[125] = 7;
    fs.set_spirv(std::move(alpha));
    CHECK_EQ(fs.rg_sample_bindings, 0ull);
    auto vector_escape = words;
    vector_escape[3] = 26;
    vector_escape.insert(vector_escape.begin() + 126, {0x40053, 6, 25, 21});   // copy the entire first sample
    fs.set_spirv(std::move(vector_escape));
    CHECK_EQ(fs.rg_sample_bindings, 0ull);
    fs.set_spirv({});
    CHECK_EQ(fs.rg_sample_bindings, 0ull);
}

NXTEST(single_mip_lod_requires_plain_sampling_and_matching_filters) {
    using namespace nxrt::nvn::be;
    const auto words = fragment_sample_loop();
    ShaderInfo fs;
    REQUIRE(reflect_spirv(words.data(), words.size(), fs.refl));
    fs.stage = fs.refl.stage;
    fs.set_spirv(words);
    REQUIRE(fs.single_mip_bindings == 1);
    std::vector<uint32_t> compiled;
    fs.use_explicit_lod_zero(compiled);
    auto expected = words;
    expected[104] = 0x70058;                     // OpImageSampleExplicitLod
    expected.insert(expected.begin() + 109, {2, 11});   // Lod %float_0
    CHECK(compiled == expected);

    auto bias = words;
    bias[104] = 0x70057;
    bias.insert(bias.begin() + 109, {1, 11});     // explicit Bias operand on the implicit sample
    fs.set_spirv(std::move(bias));
    CHECK_EQ(fs.single_mip_bindings, 0ull);
    fs.refl.bindings[0].count = 0;               // bindless descriptor array
    fs.set_spirv(words);
    CHECK_EQ(fs.single_mip_bindings, 0ull);

    auto volume = fragment_sample_loop(true);
    ShaderInfo volume_fs;
    REQUIRE(reflect_spirv(volume.data(), volume.size(), volume_fs.refl));
    volume_fs.stage = volume_fs.refl.stage;
    volume_fs.set_spirv(std::move(volume));
    CHECK_EQ(volume_fs.single_mip_bindings, 1ull);

    nxrt::nvn::SamplerInfo sampler;
    sampler.min_filter = NVN_MIN_FILTER_LINEAR;
    sampler.mag_filter = NVN_MAG_FILTER_LINEAR;
    CHECK(gpu::single_mip_sampler(sampler));
    sampler.max_anisotropy = 4;
    CHECK(!gpu::single_mip_sampler(sampler));
    sampler.max_anisotropy = 1;
    sampler.mag_filter = NVN_MAG_FILTER_NEAREST;
    CHECK(!gpu::single_mip_sampler(sampler));
    sampler.mag_filter = NVN_MAG_FILTER_LINEAR;
    sampler.min_filter = NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR;
    CHECK(!gpu::single_mip_sampler(sampler));
}

NXTEST(sampled_depth_preserves_stencil_and_follows_dynamic_write_state) {
    using namespace nxrt::nvn::be;
    ShaderInfo vs, fs;
    vs.stage = ShaderStage::Vertex;
    vs.hash = "unit-fullscreen-vertex";
    vs.set_spirv({std::begin(kPresentVert), std::end(kPresentVert)});
    fs.stage = ShaderStage::Fragment;
    fs.hash = "unit-mirrored-depth";
    // Synthetic fragment shader: col = vec4(textureLod(s, vec2(1 - uv.x, uv.y), 0).r);
    // set 2 binding 0, location 0 input and output. The mirror keeps sampling and depth
    // writes on opposite sides of the image when both are enabled in the same draw.
    fs.set_spirv({
        0x7230203, 0x10600, 0x8000b, 33, 0, 0x20011, 1, 0x6000b, 1, 0x4c534c47,
        0x6474732e, 0x3035342e, 0, 0x3000e, 0, 1, 0x8000f, 4, 4, 0x6e69616d,
        0, 9, 13, 18, 0x30010, 4, 7, 0x40047, 9, 30,
        0, 0x40047, 13, 33, 0, 0x40047, 13, 34, 2, 0x40047,
        18, 30, 0, 0x20013, 2, 0x30021, 3, 2, 0x30016, 6,
        32, 0x40017, 7, 6, 4, 0x40020, 8, 3, 7, 0x4003b,
        8, 9, 3, 0x90019, 10, 6, 1, 0, 0, 0,
        1, 0, 0x3001b, 11, 10, 0x40020, 12, 0, 11, 0x4003b,
        12, 13, 0, 0x4002b, 6, 15, 0x3f800000, 0x40017, 16, 6,
        2, 0x40020, 17, 1, 16, 0x4003b, 17, 18, 1, 0x40015,
        19, 32, 0, 0x4002b, 19, 20, 0, 0x40020, 21, 1,
        6, 0x4002b, 19, 25, 1, 0x4002b, 6, 29, 0, 0x50036,
        2, 4, 0, 3, 0x200f8, 5, 0x4003d, 11, 14, 13,
        0x50041, 21, 22, 18, 20, 0x4003d, 6, 23, 22, 0x50083,
        6, 24, 15, 23, 0x50041, 21, 26, 18, 25, 0x4003d,
        6, 27, 26, 0x50050, 16, 28, 24, 27, 0x70058, 7,
        30, 14, 28, 2, 29, 0x50051, 6, 31, 30, 0,
        0x70050, 7, 32, 31, 31, 31, 31, 0x3003e, 9, 32,
        0x100fd, 0x10038,
    });
    REQUIRE(reflect_spirv(vs.spirv.data(), vs.spirv.size(), vs.refl));
    REQUIRE(reflect_spirv(fs.spirv.data(), fs.spirv.size(), fs.refl));
    REQUIRE(fs.refl.bindings.size() == 1);
    fs.refl.bindings.front().nvn.source = NvnSource::SamplerBinding;
    fs.refl.bindings.front().nvn.index = 0;

    App app;
    REQUIRE(app.init());
    NVNprogram guest{};
    auto* prog = new Program;
    prog->stage[0] = &vs;
    prog->stage[1] = &fs;
    prog->linked = true;
    bind_guest(&guest, prog);
    constexpr int w = 16, h = 8;
    auto color = app.make_texture_2d(NVN_FORMAT_RGBA8, w, h, 0, 1, false);
    auto ds = app.make_texture_2d(NVN_FORMAT_DEPTH32F_STENCIL8, w, h);
    auto cb = app.make_cmdbuf();
    REQUIRE(color && ds && cb);
    auto pixels = app.make_buffer(w * h * 4);
    auto& api = app.api;
    auto* c = cb->obj.get();
    const NVNtexture* target = color->obj.get();
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferSetRenderTargets(c, 1, &target, nullptr, ds->obj.get(), nullptr);
    api.nvnCommandBufferSetViewport(c, 0, 0, w, h);
    api.nvnCommandBufferSetScissor(c, 0, 0, w, h);
    api.nvnCommandBufferSetDepthRange(c, 0.25f, 0.25f);
    const float black[4] = {};
    api.nvnCommandBufferClearColor(c, 0, black, NVN_CLEAR_COLOR_MASK_RGBA);
    api.nvnCommandBufferClearDepthStencil(c, 0.75f, 1, 3, 0xff);
    api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
    api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
    api.nvnCommandBufferBindTexture(c, NVN_SHADER_STAGE_FRAGMENT, 0, app.texture_handle(ds->id, app.make_nearest_sampler()));
    api.nvnCommandBufferBindProgram(c, &guest, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    NVNpolygonState polygon{};
    api.nvnPolygonStateSetDefaults(&polygon);
    api.nvnPolygonStateSetCullFace(&polygon, NVN_FACE_NONE);
    api.nvnCommandBufferBindPolygonState(c, &polygon);

    const auto faces = NVN_FACE_FRONT_AND_BACK;
    NVNdepthStencilState state{};
    api.nvnDepthStencilStateSetDefaults(&state);
    api.nvnDepthStencilStateSetDepthTestEnable(&state, 1);
    api.nvnDepthStencilStateSetDepthFunc(&state, NVN_DEPTH_FUNC_ALWAYS);
    api.nvnDepthStencilStateSetDepthWriteEnable(&state, 0);
    api.nvnDepthStencilStateSetStencilTestEnable(&state, 1);
    api.nvnDepthStencilStateSetStencilFunc(&state, faces, NVN_STENCIL_FUNC_ALWAYS);
    api.nvnDepthStencilStateSetStencilOp(&state, faces, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_REPLACE);
    api.nvnCommandBufferBindDepthStencilState(c, &state);
    api.nvnCommandBufferSetStencilValueMask(c, faces, 0xff);
    api.nvnCommandBufferSetStencilMask(c, faces, 0xff);
    api.nvnCommandBufferSetStencilRef(c, faces, 7);
    const auto write_channel = [&](int channel) {
        NVNchannelMaskState mask{};
        api.nvnChannelMaskStateSetDefaults(&mask);
        api.nvnChannelMaskStateSetChannelMask(&mask, 0, channel == 0, channel == 1, channel == 2, channel == 3);
        api.nvnCommandBufferBindChannelMaskState(c, &mask);
    };
    const auto draw = [&](int x, int width) {
        api.nvnCommandBufferSetScissor(c, x, 0, width, h);
        api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    };
    write_channel(0);
    draw(0, 8);      // sampled depth, stencil replace: red and stencil 7 in the left half
    app.end_and_submit(*cb);
    app.finish();
    auto* host_depth = host_of<Texture>(ds->obj.get());
    VkImageLayout first_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    gpu::run_on_render_thread([&] { first_layout = gpu::tex_layout(host_depth); });
    CHECK_EQ(first_layout, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);

    // Start in the same mixed layout, then exercise the state-only transitions
    // consecutively within one submission without binding a shader or texture.
    api.nvnCommandBufferBeginRecording(c);
    draw(0, 8);
    api.nvnCommandBufferSetStencilMask(c, faces, 0);
    api.nvnCommandBufferSetStencilRef(c, faces, 11);
    draw(4, 4);      // mask alone makes REPLACE a read-only draw; stencil must still be 7
    api.nvnDepthStencilStateSetStencilFunc(&state, faces, NVN_STENCIL_FUNC_EQUAL);
    api.nvnCommandBufferBindDepthStencilState(c, &state);
    api.nvnCommandBufferSetStencilRef(c, faces, 7);
    write_channel(1);
    draw(0, w);      // only pixels actually marked 7 acquire green

    api.nvnDepthStencilStateSetStencilFunc(&state, faces, NVN_STENCIL_FUNC_ALWAYS);
    api.nvnDepthStencilStateSetDepthWriteEnable(&state, 1);
    api.nvnCommandBufferBindDepthStencilState(c, &state);
    api.nvnCommandBufferSetStencilMask(c, faces, 0xff);
    api.nvnCommandBufferSetStencilRef(c, faces, 11);
    draw(0, 4);      // stencil 11 and depth 0.25, keeping the shader and sampler bound

    api.nvnDepthStencilStateSetDepthWriteEnable(&state, 0);
    api.nvnDepthStencilStateSetStencilOp(&state, faces, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP);
    api.nvnCommandBufferBindDepthStencilState(c, &state);
    write_channel(2);
    draw(0, w);      // blue reads the mirrored depth, showing where depth changed
    api.nvnDepthStencilStateSetStencilFunc(&state, faces, NVN_STENCIL_FUNC_EQUAL);
    api.nvnCommandBufferBindDepthStencilState(c, &state);
    write_channel(3);
    draw(0, w);      // alpha identifies stencil 11

    NVNcopyRegion area{0, 0, 0, w, h, 1};
    api.nvnCommandBufferCopyTextureToBuffer(c, target, nullptr, &area, pixels.address, NVN_COPY_FLAGS_NONE);
    app.end_and_submit(*cb);
    app.finish();
    size_t bad = 0;
    for (int i = 0; i < w * h; ++i) {
        const int x = i % w;
        const uint8_t expected[] = {uint8_t(x < 8 ? 191 : 0), uint8_t(x < 8 ? 191 : 0),
                                    uint8_t(x < 12 ? 191 : 64), uint8_t(x < 4 ? 191 : 0)};
        if (std::memcmp(pixels.ptr + 4 * i, expected, 4)) ++bad;
    }
    CHECK_EQ(bad, 0u);
    CHECK_EQ(app.validation().errors, 0ull);
    unbind_guest(&guest);
    app.shutdown();
}

NXTEST(loop_samples_preserve_rg_discard_and_readonly_depth) {
    using namespace nxrt::nvn::be;
    // Synthetic GLSL fragment shader, compiled with glslang -V. Two iterations
    // sum texture(s, vec2(0)).r and texture(s, vec2(1)).g. Pixels with x < 2
    // discard, the others output vec4(0.5 * sum, 0, 1).
    const std::vector<uint32_t> words = {
        0x7230203, 0x10000, 0x8000b, 0x47, 0x0, 0x20011, 0x1, 0x6000b, 0x1, 0x4c534c47, 0x6474732e, 0x3035342e,
        0x0, 0x3000e, 0x0, 0x1, 0x7000f, 0x4, 0x4, 0x6e69616d, 0x0, 0x36, 0x40, 0x30010,
        0x4, 0x7, 0x30003, 0x2, 0x1c2, 0x40005, 0x4, 0x6e69616d, 0x0, 0x30005, 0x9, 0x6772,
        0x30005, 0xe, 0x69, 0x50005, 0x1c, 0x745f7066, 0x6263745f, 0x415f, 0x60005, 0x36, 0x465f6c67, 0x43676172,
        0x64726f6f, 0x0, 0x30005, 0x40, 0x63, 0x40047, 0x1c, 0x21, 0x80, 0x40047, 0x1c, 0x22,
        0x2, 0x40047, 0x36, 0xb, 0xf, 0x40047, 0x40, 0x1e, 0x0, 0x20013, 0x2, 0x30021,
        0x3, 0x2, 0x30016, 0x6, 0x20, 0x40017, 0x7, 0x6, 0x2, 0x40020, 0x8, 0x7,
        0x7, 0x4002b, 0x6, 0xa, 0x0, 0x5002c, 0x7, 0xb, 0xa, 0xa, 0x40015, 0xc,
        0x20, 0x1, 0x40020, 0xd, 0x7, 0xc, 0x4002b, 0xc, 0xf, 0x0, 0x4002b, 0xc,
        0x16, 0x2, 0x20014, 0x17, 0x90019, 0x19, 0x6, 0x1, 0x0, 0x0, 0x0, 0x1,
        0x0, 0x3001b, 0x1a, 0x19, 0x40020, 0x1b, 0x0, 0x1a, 0x4003b, 0x1b, 0x1c, 0x0,
        0x40017, 0x1e, 0x6, 0x4, 0x40015, 0x20, 0x20, 0x0, 0x4002b, 0x20, 0x21, 0x0,
        0x40020, 0x23, 0x7, 0x6, 0x4002b, 0x6, 0x29, 0x3f800000, 0x5002c, 0x7, 0x2a, 0x29,
        0x29, 0x4002b, 0x20, 0x2c, 0x1, 0x4002b, 0xc, 0x33, 0x1, 0x40020, 0x35, 0x1,
        0x1e, 0x4003b, 0x35, 0x36, 0x1, 0x40020, 0x37, 0x1, 0x6, 0x4002b, 0x6, 0x3a,
        0x40000000, 0x40020, 0x3f, 0x3, 0x1e, 0x4003b, 0x3f, 0x40, 0x3, 0x4002b, 0x6, 0x41,
        0x3f000000, 0x50036, 0x2, 0x4, 0x0, 0x3, 0x200f8, 0x5, 0x4003b, 0x8, 0x9, 0x7,
        0x4003b, 0xd, 0xe, 0x7, 0x3003e, 0x9, 0xb, 0x3003e, 0xe, 0xf, 0x200f9, 0x10,
        0x200f8, 0x10, 0x400f6, 0x12, 0x13, 0x0, 0x200f9, 0x14, 0x200f8, 0x14, 0x4003d, 0xc,
        0x15, 0xe, 0x500b1, 0x17, 0x18, 0x15, 0x16, 0x400fa, 0x18, 0x11, 0x12, 0x200f8,
        0x11, 0x4003d, 0x1a, 0x1d, 0x1c, 0x50057, 0x1e, 0x1f, 0x1d, 0xb, 0x50051, 0x6,
        0x22, 0x1f, 0x0, 0x50041, 0x23, 0x24, 0x9, 0x21, 0x4003d, 0x6, 0x25, 0x24,
        0x50081, 0x6, 0x26, 0x25, 0x22, 0x50041, 0x23, 0x27, 0x9, 0x21, 0x3003e, 0x27,
        0x26, 0x4003d, 0x1a, 0x28, 0x1c, 0x50057, 0x1e, 0x2b, 0x28, 0x2a, 0x50051, 0x6,
        0x2d, 0x2b, 0x1, 0x50041, 0x23, 0x2e, 0x9, 0x2c, 0x4003d, 0x6, 0x2f, 0x2e,
        0x50081, 0x6, 0x30, 0x2f, 0x2d, 0x50041, 0x23, 0x31, 0x9, 0x2c, 0x3003e, 0x31,
        0x30, 0x200f9, 0x13, 0x200f8, 0x13, 0x4003d, 0xc, 0x32, 0xe, 0x50080, 0xc, 0x34,
        0x32, 0x33, 0x3003e, 0xe, 0x34, 0x200f9, 0x10, 0x200f8, 0x12, 0x50041, 0x37, 0x38,
        0x36, 0x21, 0x4003d, 0x6, 0x39, 0x38, 0x500b8, 0x17, 0x3b, 0x39, 0x3a, 0x300f7,
        0x3d, 0x0, 0x400fa, 0x3b, 0x3c, 0x3d, 0x200f8, 0x3c, 0x100fc, 0x200f8, 0x3d, 0x4003d,
        0x7, 0x42, 0x9, 0x5008e, 0x7, 0x43, 0x42, 0x41, 0x50051, 0x6, 0x44, 0x43,
        0x0, 0x50051, 0x6, 0x45, 0x43, 0x1, 0x70050, 0x1e, 0x46, 0x44, 0x45, 0xa,
        0x29, 0x3003e, 0x40, 0x46, 0x100fd, 0x10038,
    };
    ShaderInfo vs, fs;
    vs.stage = ShaderStage::Vertex;
    vs.hash = "unit-loop-vertex";
    vs.set_spirv({std::begin(kPresentVert), std::end(kPresentVert)});
    fs.stage = ShaderStage::Fragment;
    fs.hash = "unit-loop-rg";
    REQUIRE(reflect_spirv(vs.spirv.data(), vs.spirv.size(), vs.refl));
    REQUIRE(reflect_spirv(words.data(), words.size(), fs.refl));
    fs.set_spirv(words);
    REQUIRE(fs.readonly_depth_mode && fs.single_mip_bindings == 1 && fs.rg_sample_bindings == 1);
    App app;
    REQUIRE(app.init());
    constexpr int w = 8, h = 4;
    auto source = app.make_texture_2d(NVN_FORMAT_RGBA8, w, h, NVN_TEXTURE_FLAGS_LINEAR);
    auto color = app.make_texture_2d(NVN_FORMAT_RGBA8, w, h);
    auto depth = app.make_texture_2d(NVN_FORMAT_DEPTH32F, w, h);
    auto cb = app.make_cmdbuf();
    auto pixels = app.make_buffer(w * h * 4);
    REQUIRE(source && color && depth && cb && pixels.ptr);
    const uint8_t rgba[] = {53, 181, 17, 22};
    for (size_t i = 0; i + 4 <= source->size; i += 4) std::memcpy(source->memory() + i, rgba, 4);
    // Make the uploaded source current before the draw tests RG snapshot eligibility.
    auto* texture = host_of<Texture>(source->obj.get());
    gpu::run_frame_sync([&](gpu::Frame& frame) {
        gpu::tex_ensure_current(texture, frame);
        gpu::tex_transition(texture, frame, gpu::tex_sampled_layout(texture));
    });
    NVNprogram guest{};
    auto* prog = new Program;
    prog->stage[0] = &vs;
    prog->stage[1] = &fs;
    prog->linked = true;
    bind_guest(&guest, prog);
    auto& api = app.api;
    auto* c = cb->obj.get();
    const NVNtexture* target = color->obj.get();
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferSetRenderTargets(c, 1, &target, nullptr, depth->obj.get(), nullptr);
    api.nvnCommandBufferSetViewport(c, 0, 0, w, h);
    api.nvnCommandBufferSetScissor(c, 0, 0, w, h);
    const float clear[4] = {1, 0, 1, 1};
    api.nvnCommandBufferClearColor(c, 0, clear, 15);
    api.nvnCommandBufferClearDepthStencil(c, 0.5f, 1, 0, 0);
    api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
    api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
    api.nvnCommandBufferBindTexture(c, NVN_SHADER_STAGE_FRAGMENT, fs.refl.bindings[0].nvn.index,
                                    app.texture_handle(source->id, app.make_nearest_sampler()));
    api.nvnCommandBufferBindProgram(c, &guest, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    NVNpolygonState poly{};
    api.nvnPolygonStateSetDefaults(&poly);
    api.nvnPolygonStateSetCullFace(&poly, NVN_FACE_NONE);
    api.nvnCommandBufferBindPolygonState(c, &poly);
    NVNcolorState color_state{};
    api.nvnColorStateSetDefaults(&color_state);
    api.nvnCommandBufferBindColorState(c, &color_state);
    NVNchannelMaskState mask{};
    api.nvnChannelMaskStateSetDefaults(&mask);
    api.nvnCommandBufferBindChannelMaskState(c, &mask);
    NVNdepthStencilState ds{};
    api.nvnDepthStencilStateSetDefaults(&ds);
    api.nvnDepthStencilStateSetDepthTestEnable(&ds, 1);
    api.nvnDepthStencilStateSetDepthWriteEnable(&ds, 0);
    api.nvnDepthStencilStateSetDepthFunc(&ds, NVN_DEPTH_FUNC_LESS);
    api.nvnCommandBufferBindDepthStencilState(c, &ds);
    for (int half = 0; half < 2; ++half) {
        const float z = half ? 0.75f : 0.25f;
        api.nvnCommandBufferSetDepthRange(c, z, z);
        api.nvnCommandBufferSetScissor(c, half * w / 2, 0, w / 2, h);
        api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    }
    NVNcopyRegion area{0, 0, 0, w, h, 1};
    api.nvnCommandBufferCopyTextureToBuffer(c, target, nullptr, &area, pixels.address, NVN_COPY_FLAGS_NONE);
    app.end_and_submit(*cb);
    app.finish();
    const uint8_t sampled[] = {53, 181, 0, 255}, untouched[] = {255, 0, 255, 255};
    unsigned bad = 0;
    for (unsigned i = 0; i < w * h; ++i) {
        const unsigned x = i % w;
        bad += std::memcmp(pixels.ptr + 4 * i, x >= 2 && x < w / 2 ? sampled : untouched, 4) != 0;
    }
    CHECK_EQ(bad, 0u);
    gpu::run_on_render_thread([&] {
        const auto& key = gpu::last_draw_key_for_test();
        const auto& opts = gpu::pass_optimizations();
        if (std::getenv("NXRT_TEST_EXPECT_FRAGMENT_VARIANTS")) {
            CHECK(opts.readonly_depth_early);
            CHECK(opts.single_mip_lod);
            CHECK(opts.compact_rg_textures);
        }
        CHECK(key.stage[1] == &fs);
        CHECK_EQ(bool(key.readonly_depth_test), opts.readonly_depth_early);
        CHECK_EQ(bool(key.single_mip_lod), opts.single_mip_lod);
        gpu::ViewRequest sampled_view;
        sampled_view.component = 1;
        CHECK_EQ(bool(gpu::tex_rg_copy_view(texture, sampled_view)), opts.compact_rg_textures);
    });
    CHECK_EQ(app.validation().errors, 0ull);
    unbind_guest(&guest);
    app.shutdown();
}
