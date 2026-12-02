// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <cstdio>
#include <cstring>

#include "nvn_gpu_internal.h"
#include "nvn_texture_layout.h"
#include "nxrt/config.h"
#include "../vk_gauges.h"
#include "nxrt/memory.h"

using namespace nxrt;
using namespace nxrt::nvn::be;

namespace {

bool texture_roundtrip(MemoryPool& pool, size_t src_offset, size_t dst_offset) {
    Texture texture;
    texture.b.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    texture.b.format = NVN_FORMAT_RGBA8;
    texture.b.width = texture.b.height = texture.b.depth = 2;
    texture.b.levels = 1;
    const auto layout = compute_texture_layout(texture.b);
    if (!layout.valid || !layout.block_linear || layout.layers != 2) return false;
    texture.fmt = layout.fmt;
    texture.mem = pool.base + 65536;
    texture.storage_size = layout.storage_size;
    texture.block_linear = true;
    texture.block_height_gobs = layout.layout.levels[0].gob_blocks_y;
    texture.levels = layout.levels;
    texture.layers = layout.layers;

    constexpr unsigned row = 16, layer = 64, bytes = 2 * layer;
    auto* src = pool.base + src_offset;
    auto* dst = pool.base + dst_offset;
    std::array<uint8_t, bytes> expected;
    expected.fill(0x5a);
    std::memset(dst, 0x5a, bytes);
    for (unsigned z = 0; z < 2; ++z)
        for (unsigned y = 0; y < 2; ++y)
            for (unsigned x = 0; x < 8; ++x) {
                const unsigned i = z * layer + y * row + x;
                src[i] = expected[i] = static_cast<uint8_t>(17 + i);
            }
    P_CopyBufTex copy{};
    copy.tex = &texture;
    copy.region = {0, 0, 0, 2, 2, 2};
    copy.has_region = 1;
    copy.row_stride = row;
    copy.image_stride = layer;
    Ref<CmdList> list(new CmdList);
    copy.address = reinterpret_cast<uint64_t>(src);
    list->emit(Op::CopyBufferToTexture, copy);
    copy.address = reinterpret_cast<uint64_t>(dst);
    list->emit(Op::CopyTextureToBuffer, copy);
    gpu::submit({list});
    gpu::finish();
    return std::memcmp(dst, expected.data(), bytes) == 0;
}

bool exercise_pool(bool refuse_import, bool disjoint) {
    constexpr uint64_t stride = 4ull << 20;
    constexpr uint64_t size = 3 * stride;
    if (!mem::heap_create(size) || !mem::heap_commit(0, size)) return false;
    // Leave a hole only in chunk 0. Its host-pointer import must be refused before
    // calling the driver. Later chunks can still use zero-copy on supporting drivers.
    if (refuse_import && !mem::heap_decommit(stride / 2, mem::protection_page_size())) return false;
    MemoryPool pool;
    pool.base = reinterpret_cast<uint8_t*>(mem::kHeapBase);
    pool.gpu_base = mem::kHeapBase;
    pool.size = size;
    pool_register(&pool);

    // The first copy crosses the stride. Its tail is then read and written through
    // the second chunk. Repeating the list also exercises already allocated aliases.
    constexpr uint64_t a = mem::kHeapBase;
    constexpr uint64_t boundary = a + stride;
    const std::array<uint32_t, 4> input{0x87654321, 0x12345678, 0xcafef00d, 0xaabbccdd};
    const uint32_t update = 0xea012345;
    const uint32_t fill = 0x55443322;
    Ref<CmdList> list(new CmdList);
    list->emit(Op::CopyBufferToBuffer, P_CopyBufferToBuffer{a, boundary - 8, sizeof(input)});
    list->emit(Op::ClearBuffer, P_ClearBuffer{boundary, 4, fill});
    list->emit(Op::UpdateUniformBuffer, P_UpdateUniformBuffer{boundary - 8, 16, 4, 4}, &update, 4);
    list->emit(Op::CopyBufferToBuffer, P_CopyBufferToBuffer{boundary - 8, a + 64, sizeof(input)});

    // This binding is longer than the chunk overlap and requires a separate span.
    list->emit(Op::CopyBufferToBuffer, P_CopyBufferToBuffer{boundary - 8, a + 2 * stride, stride / 4 + 16});

    bool ok = true;
    if (disjoint) {
        // Touch the middle chunk first so later spans cannot re-import its host VA.
        // Copy through a refused first chunk and an imported tail with padded rows.
        gpu::run_on_render_thread([&] {
            const auto before = gpu::pool_imports();
            ok = gpu::resolve_buffer(boundary, 4).ok;
            if (gpu::device().properties().vendorID != 0x10de && gpu::pool_imports() > before) {
                const auto split = gpu::resolve_buffer(boundary - 12, 24);
                ok &= !split.ok && split.buffer != gpu::dummy_buffer() && split.avail == 12;
            }
        });
        ok &= texture_roundtrip(pool, stride - 12, 2 * stride - 12);
    }
    for (unsigned pass = 0; pass < 2; ++pass) {
        auto src = input;
        src.front() += pass;
        std::memcpy(pool.base, src.data(), sizeof(src));
        std::memset(pool.base + 60, 0x5a, 24);
        const uint64_t serial = gpu::submit({list});
        if (!gpu::wait_serial(serial, 5000000000ull)) { ok = false; break; }
        const std::array<uint32_t, 4> expected{src[0], update, fill, src[3]};
        ok &= std::memcmp(pool.base + 64, expected.data(), sizeof(expected)) == 0;
        ok &= std::memcmp(pool.base + stride - 8, expected.data(), sizeof(expected)) == 0;
        ok &= std::memcmp(pool.base + 2 * stride, expected.data(), sizeof(expected)) == 0;
        ok &= pool.base[63] == 0x5a && pool.base[80] == 0x5a;
    }

    // Check the buffers actually returned to the draw paths by copying what the GPU
    // sees in each binding. Four different words also distinguish them from the dummy.
    gpu::run_frame_sync([&](gpu::Frame& f) {
        const int uses[] = {gpu::kReadVertex, gpu::kReadUniform, gpu::kReadIndex};
        for (unsigned i = 0; i < 3; ++i) {
            auto src = gpu::resolve_read(a + 4 * i, 4, uses[i]);
            auto dst = gpu::resolve_buffer(a + 128 + 4 * i, 4);
            if (!src.ok || !dst.ok || src.buffer == gpu::dummy_buffer() || dst.buffer == gpu::dummy_buffer()) {
                ok = false;
                continue;
            }
            VkBufferCopy region{src.offset, dst.offset, 4};
            vkCmdCopyBuffer(f.cb, src.buffer, dst.buffer, 1, &region);
            gpu::note_gpu_write(a + 128 + 4 * i, 4, gpu::kWriteCopy);
        }
    });
    ok &= std::memcmp(pool.base, pool.base + 128, 12) == 0;
    ok &= texture_roundtrip(pool, 4096, 8192);
    gpu::finish();
    pool_unregister(&pool);
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    const bool refuse_import = argc > 1;
    const bool disjoint = refuse_import && !std::strcmp(argv[1], "disjoint");
    gfx::DeviceDesc desc;
    desc.headless = 1;
    desc.validation = 1;
    desc.allow_external_memory_host = refuse_import;
    std::string error;
    auto dev = gfx::Device::create(desc, &error);
    if (!dev) {
        std::fprintf(stderr, "%s\n", error.c_str());
        if (error.find("no Vulkan loader") != std::string::npos ||
            error.find("no Vulkan physical device") != std::string::npos ||
            error.find("VK_ERROR_INCOMPATIBLE_DRIVER") != std::string::npos) return 77;
        return 1;
    }
    config_set("nvn", "pool_import_granule_mb", "4");
    config_set("nvn", "pool_import_chunk_mb", "4");
    config_set("nvn", "pool_view", "0");
    if (disjoint) config_set("nvn", "mirror_capture", "1");
    config_set("nvn", "pool_chunk_unviewed", "1");
    if (refuse_import && !dev->features().external_memory_host) {
        std::puts("Device has no host-pointer import to refuse");
        return 77;
    }
    auto gauges = [] { return std::array{vk_gauge_buffers().get(), vk_gauge_memory_allocs().get(), vk_gauge_memory_bytes().get()}; };
    const auto before = gauges();
    if (dev->features().external_memory_host != refuse_import || !gpu::init_for_test(*dev)) return 1;
    const bool ok = exercise_pool(refuse_import, disjoint);
    gpu::shutdown_for_test();
    mem::shutdown();
    const auto validation = dev->validation_stats();
    std::printf("%s: shadow readback %s, validation %s, %llu errors %s\n",
                dev->properties().deviceName, ok ? "passed" : "failed", dev->validation_enabled() ? "on" : "unavailable",
                static_cast<unsigned long long>(validation.errors), validation.first_error.c_str());
    if (gauges() != before) {
        std::puts("Vulkan pool gauges did not return to baseline");
        return 1;
    }
    return ok && !validation.errors ? 0 : 1;
}
