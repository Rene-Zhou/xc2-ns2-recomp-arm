// SPDX-License-Identifier: GPL-3.0-or-later
// NVN scene oracle 1: clears through the NVN API (device, queue, pools, window texture, command buffer), presents and reads the
// frame back. The first end-to-end test of the back end: the pixels must be exactly what the game asked for.
#include "nvn_app.h"
#include "nvn_spirv_patch.h"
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

NXTEST(occlusion_reports_survive_query_ring_reuse) {
    App app;
    REQUIRE(app.init());
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    const App::Buf reports = app.make_buffer(32);
    std::memset(reports.ptr, 0xff, reports.size);
    auto* c = cb->obj.get();
    app.api.nvnCommandBufferBeginRecording(c);
    // Report slot 1, then wrap the 2048-slot ring. Resetting the block at slot
    // 0 must publish that pending report before it resets slot 1, too.
    for (unsigned i = 0; i < 2050; ++i) {
        app.api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
        if (i == 1 || i == 2049) {
            const size_t offset = i == 1 ? 0 : 16;
            app.api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, reports.address + offset);
        }
    }
    app.end_and_submit(*cb);
    app.finish();
    uint64_t words[4];
    std::memcpy(words, reports.ptr, sizeof(words));
    CHECK_EQ(words[0], 0ull);
    CHECK_EQ(words[2], 0ull);
    CHECK(words[1] != UINT64_MAX && words[1] != 0);
    CHECK(words[3] != UINT64_MAX && words[3] != 0);
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
}
