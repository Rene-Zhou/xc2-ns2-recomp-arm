// SPDX-License-Identifier: GPL-3.0-or-later
// NVN scene oracle 1: clears through the NVN API (device, queue, pools, window texture, command buffer), presents and reads the
// frame back. The first end-to-end test of the back end: the pixels must be exactly what the game asked for.
#include "nvn_app.h"
#include "nvn_gpu_internal.h"
#include "nvn_spirv_patch.h"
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
    auto reports = app.make_buffer(48);
    std::memset(reports.ptr, 0xff, 48);
    auto tex = app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16, 0, 1, false);
    REQUIRE(tex);
    const NVNtexture* target = tex->obj.get();
    auto* c = cb->obj.get();
    auto& api = app.api;
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferSetRenderTargets(c, 1, &target, nullptr, nullptr, nullptr);
    api.nvnCommandBufferSetViewport(c, 0, 0, 16, 16);
    api.nvnCommandBufferSetScissor(c, 0, 0, 16, 16);
    api.nvnCommandBufferBindProgram(c, &guest, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    NVNpolygonState polygon{};
    api.nvnPolygonStateSetDefaults(&polygon);
    api.nvnPolygonStateSetCullFace(&polygon, NVN_FACE_NONE);
    api.nvnCommandBufferBindPolygonState(c, &polygon);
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
    for (unsigned i = 0; i < 2050; ++i) {
        app.api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
        if (i < std::size(offsets)) {
            app.api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, reports.address + offsets[i]);
            if (i == 3)
                app.api.nvnCommandBufferCopyBufferToBuffer(c, reports.address + offsets[1], reports.address + snapshot, 16, 0);
        }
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
    // Exercise the classifier's exclusions by injecting individual SPIR-V
    // instructions. A reload must also clear the previous positive result.
    auto rejects = [&](std::initializer_list<uint32_t> insn) {
        auto words = pure;
        words.insert(words.begin() + 18, insn);
        shader.set_spirv(std::move(words));
        CHECK_EQ(shader.readonly_depth_mode, 0u);
    };
    rejects({0x30010, 3, 12});          // DepthReplacing
    rejects({0x30010, 3, 9});           // already EarlyFragmentTests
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
    shader.set_spirv(pure);
    CHECK_EQ(shader.readonly_depth_mode, 15u);
    shader.set_spirv({});
    CHECK_EQ(shader.readonly_depth_mode, 0u);
}

static std::vector<uint32_t> fragment_sample_loop() {
    // Synthetic fragment module: sample a combined sampler in a loop, then discard.
    return {
        0x07230203, 0x00010000, 0, 22, 0,
        0x20011, 1, 0x3000e, 0, 1, 0x5000f, 4, 1, 0x6e69616d, 0, 0x30010, 1, 7,
        0x50005, 13, 0x745f7066, 0x6263745f, 16735,   // OpName %13 "fp_t_tcb_A"
        0x40047, 13, 34, 2, 0x40047, 13, 33, 128,    // set 2, binding 128
        0x20013, 2, 0x20014, 3, 0x30016, 4, 32, 0x40017, 5, 4, 2, 0x40017, 6, 4, 4,
        0x90019, 7, 4, 1, 0, 0, 0, 1, 0, 0x3001b, 8, 7, 0x40020, 9, 0, 8,
        0x30021, 10, 2, 0x4002b, 4, 11, 0, 0x5002c, 5, 12, 11, 11,
        0x4003b, 9, 13, 0, 0x3002a, 3, 14, 0x50036, 2, 1, 0, 10,
        0x200f8, 15, 0x200f9, 16, 0x200f8, 16, 0x400f6, 17, 18, 0, 0x200f9, 19,
        0x200f8, 19, 0x4003d, 8, 20, 13, 0x50057, 6, 21, 20, 12,   // implicit LOD
        0x400fa, 14, 18, 17, 0x200f8, 18, 0x200f9, 16, 0x200f8, 17, 0x100fc, 0x10038,
    };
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
