// SPDX-License-Identifier: GPL-3.0-or-later
// NVN scene oracle 1: clears through the NVN API (device, queue, pools, window texture, command buffer), presents and reads the
// frame back. The first end-to-end test of the back end: the pixels must be exactly what the game asked for.
#include "nvn_app.h"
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
