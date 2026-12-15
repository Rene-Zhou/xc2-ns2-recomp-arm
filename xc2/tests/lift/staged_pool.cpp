// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <cstdio>
#include <cstring>
#include <stdexcept>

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

// A target rendered before its first storage binding must keep the exact
// pixels through that binding, including for other NVN objects over the bytes.
bool storage_binding_roundtrip(MemoryPool& pool) {
    auto& dev = gpu::device();
    Texture target, alias, storage_first;
    for (auto* t : {&target, &alias, &storage_first}) {
        t->b.target = NVN_TEXTURE_TARGET_2D;
        t->b.format = NVN_FORMAT_RGBA16F;
        t->b.width = 4;
        t->b.height = 2;
        t->b.depth = t->b.levels = 1;
        const auto layout = compute_texture_layout(t->b);
        if (!layout.valid) return false;
        t->fmt = layout.fmt;
        t->levels = t->layers = 1;
        t->mem = pool.base + 65536;
        t->storage_size = layout.storage_size;
    }
    storage_first.mem += target.storage_size;
    constexpr std::array<uint16_t, 4> expected{0x3c00, 0x3800, 0xb400, 0};
    gfx::Buffer readback;
    if (dev.create_buffer(8 * sizeof(expected), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          gfx::MemoryUse::Readback, &readback) != VK_SUCCESS) return false;
    texture_registry_add(&target);
    bool ok = true;
    gpu::run_frame_sync([&](gpu::Frame& f) {
        const VkImage before = gpu::tex_image(&target);
        if (!before || gpu::tex_image(&alias) != before) { ok = false; return; }
        if (gpu::tex_storage_usage(&storage_first) != gpu::StorageImageUsage::Ready) { ok = false; return; }
        const VkImage first = gpu::tex_image(&storage_first);
        if (!gpu::tex_require_storage(&storage_first, f) || gpu::tex_image(&storage_first) != first) { ok = false; return; }
        const bool deferred = gpu::tex_storage_usage(&target) == gpu::StorageImageUsage::NeedsUpgrade;
        if (deferred != config_get_bool("nvn", "defer_storage_usage", dev.properties().vendorID == 0x106b)) { ok = false; return; }
        gpu::tex_transition(&target, f, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const VkClearColorValue value{{1.0f, 0.5f, -0.25f, 0.0f}};
        vkCmdClearColorImage(f.cb, before, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
        gpu::tex_mark_gpu_written(&target);
        if (!gpu::tex_require_storage(&alias, f)) { ok = false; return; }
        const VkImage after = gpu::tex_image(&target);
        if (!gpu::tex_has_storage(&target) || gpu::tex_image(&alias) != after || (after != before) != deferred) {
            ok = false;
            return;
        }
        gpu::tex_transition(&target, f, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {4, 2, 1};
        vkCmdCopyImageToBuffer(f.cb, after, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &region);
    });
    dev.invalidate_buffer(readback);
    for (unsigned i = 0; ok && i < 8; ++i)
        ok = std::memcmp(static_cast<uint8_t*>(readback.mapped) + i * sizeof(expected), expected.data(), sizeof(expected)) == 0;
    dev.destroy_buffer(readback);
    texture_registry_remove(&target);
    return ok;
}

// Render via an sRGB view, resize the aliased image, and read the same encoded
// bytes via the original handle. Both views must remain legal after the resize.
bool mutable_color_views(MemoryPool& pool, NVNformat format) {
    auto& dev = gpu::device();
    Texture target, alias;
    for (Texture* t : {&target, &alias}) {
        t->b.target = NVN_TEXTURE_TARGET_2D;
        t->b.format = format;
        t->b.width = t->b.height = 4;
        t->b.depth = t->b.levels = 1;
        const auto layout = compute_texture_layout(t->b);
        if (!layout.valid) return false;
        t->fmt = layout.fmt;
        t->mem = pool.base + 131072;
        t->storage_size = layout.storage_size;
    }
    const bool rgba = format == NVN_FORMAT_RGBA8 || format == NVN_FORMAT_RGBA8_SRGB;
    const VkFormat unorm = rgba ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
    const VkFormat srgb = rgba ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_B8G8R8A8_SRGB;
    gfx::Buffer readback;
    if (dev.create_buffer(8 * 8 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Readback, &readback) != VK_SUCCESS) return false;
    texture_registry_add(&target);
    bool ok = true;
    gpu::run_frame_sync([&](gpu::Frame& f) {
        if (!gpu::tex_image(&target) || gpu::tex_image(&alias) != gpu::tex_image(&target)) { ok = false; return; }
        const bool storage = gpu::tex_has_storage(&target);
        if (rgba && dev.properties().vendorID == 0x106b && !storage) { ok = false; return; }
        gpu::tex_transition(&target, f, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = gpu::tex_attachment_view(&alias, 0, 0, 1, srgb);
        if (!color.imageView) { ok = false; return; }
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.clearValue.color = {{0.5f, 0.0f, 1.0f, 1.0f}};
        VkRenderingInfo render{VK_STRUCTURE_TYPE_RENDERING_INFO};
        render.renderArea.extent = {4, 4};
        render.layerCount = render.colorAttachmentCount = 1;
        render.pColorAttachments = &color;
        vkCmdBeginRendering(f.cb, &render);
        vkCmdEndRendering(f.cb);
        gpu::tex_mark_gpu_written(&target);
        if (!gpu::tex_rescale(&alias, f, 2.0f, "test") || !gpu::tex_attachment_view(&target, 0, 0, 1, srgb) ||
            !gpu::tex_attachment_view(&target, 0, 0, 1, unorm) || gpu::tex_image(&target) != gpu::tex_image(&alias)) { ok = false; return; }
        if (storage && (!gpu::tex_require_storage(&alias, f) || gpu::tex_storage_format(&alias, srgb) != unorm)) { ok = false; return; }
        gpu::tex_transition(&target, f, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {8, 8, 1};
        vkCmdCopyImageToBuffer(f.cb, gpu::tex_image(&alias), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &copy);
        if (format == NVN_FORMAT_RGBA8)
            ok &= gpu::tex_promote_float(&target, f, "test") && gpu::tex_attachment_format(&alias, srgb) == VK_FORMAT_R16G16B16A16_SFLOAT;
    });
    dev.invalidate_buffer(readback);
    const uint8_t expected[4] = {uint8_t(rgba ? 188 : 255), 0, uint8_t(rgba ? 255 : 188), 255};
    for (unsigned i = 0; ok && i < 8 * 8; ++i)
        ok = std::memcmp(static_cast<uint8_t*>(readback.mapped) + 4 * i, expected, 4) == 0;
    dev.destroy_buffer(readback);
    texture_registry_remove(&target);
    return ok;
}

bool sampled_rg_lifetime(MemoryPool& pool) {
    Texture source, alias, updated;
    for (Texture* t : {&source, &alias, &updated}) {
        t->b.target = NVN_TEXTURE_TARGET_2D;
        t->b.flags = NVN_TEXTURE_FLAGS_LINEAR;
        t->b.format = NVN_FORMAT_RGBA8;
        t->b.width = t->b.height = 8;
        t->b.depth = t->b.levels = 1;
        const auto layout = compute_texture_layout(t->b);
        if (!layout.valid) return false;
        t->fmt = layout.fmt;
        t->mem = pool.base + 131072;
        t->storage_size = layout.storage_size;
        t->block_linear = layout.block_linear;
    }
    updated.mem += source.storage_size;
    std::memset(source.mem, 0x75, source.storage_size);
    std::memset(updated.mem, 0x81, updated.storage_size);
    texture_registry_add(&source);
    bool ok = true;
    gpu::run_frame_sync([&](gpu::Frame& f) {
        gpu::ViewRequest view;
        view.component = 1;
        gpu::tex_ensure_current(&source, f);
        gpu::tex_transition(&source, f, gpu::tex_sampled_layout(&source));
        if (!gpu::tex_needs_rg_copy(&source, view)) { ok = false; return; }
        gpu::tex_prepare_rg_copy(&source, f);
        const auto narrow = gpu::tex_rg_copy_view(&source, view);
        if (!narrow) {
            VkFormatProperties src{}, dst{};
            const auto physical = gpu::device().physical();
            vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R8G8B8A8_UNORM, &src);
            vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R8G8_UNORM, &dst);
            constexpr auto required = VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
            ok = !(src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || (dst.optimalTilingFeatures & required) != required;
            return;
        }
        if (narrow == gpu::tex_sampled_view(&source, view)) { ok = false; return; }
        auto swizzle = view;
        swizzle.swizzle.g = VK_COMPONENT_SWIZZLE_B;
        ok &= !gpu::tex_rg_copy_view(&source, swizzle);
        auto srgb = view;
        srgb.format = VK_FORMAT_R8G8B8A8_SRGB;
        ok &= !gpu::tex_rg_copy_view(&source, srgb);
        // An NVN alias joins the original image; all its old snapshots retire with it.
        ok &= gpu::tex_image(&source) == gpu::tex_image(&alias);
        ok &= !gpu::tex_rg_copy_view(&source, view) && !gpu::tex_needs_rg_copy(&alias, view);

        gpu::tex_ensure_current(&updated, f);
        gpu::tex_transition(&updated, f, gpu::tex_sampled_layout(&updated));
        if (!gpu::tex_needs_rg_copy(&updated, view)) { ok = false; return; }
        gpu::tex_prepare_rg_copy(&updated, f);
        ok &= gpu::tex_rg_copy_view(&updated, view) != VK_NULL_HANDLE;
        updated.mem[0] ^= 0xff;
        updated.cpu_dirty.store(true);
        ok &= !gpu::tex_rg_copy_view(&updated, view);
        gpu::tex_ensure_current(&updated, f);
        ok &= !gpu::tex_rg_copy_view(&updated, view) && !gpu::tex_needs_rg_copy(&updated, view);
    });
    texture_registry_remove(&source);
    return ok;
}

bool capture_roundtrip(gfx::Device& dev) {
    // Two ordinary submissions can stay batched until an off-thread fence
    // wait, even if there is no present to flush them.
    const auto before = gpu::counters().submits.load();
    const auto first = gpu::submit({});
    const auto second = gpu::submit({});
    gpu::run_on_render_thread([] {});
    if (gpu::counters().submits.load() != before || second <= first ||
        !gpu::wait_serial(second, 5000000000ull) || !gpu::serial_done(first)) return false;
    gpu::run_on_render_thread([] {});
    if (gpu::counters().submits.load() != before + 1) return false;

    // A backend with no drawable still executes the frame's guest work. Check
    // the submission before waiting: a wait would itself force the batch out.
    Ref<Window> window(new Window);
    window->textures.emplace_back(new Texture);
    const auto skipped = gpu::submit({});
    gpu::present(window.get(), 0);
    gpu::run_on_render_thread([] {});
    if (gpu::counters().submits.load() != before + 2 || !gpu::wait_serial(skipped, 5000000000ull)) return false;

    constexpr uint64_t stride = 4ull << 20, size = 2 * stride;
    if (!mem::heap_create(size) || !mem::heap_commit(0, size)) return false;
    MemoryPool pool;
    pool.base = reinterpret_cast<uint8_t*>(mem::kHeapBase);
    pool.gpu_base = mem::kHeapBase;
    pool.size = size;
    constexpr unsigned pages = 67, page_size = 4096;
    constexpr std::array<unsigned, 4> probes{0, 63, 64, pages - 1};
    std::array<uint32_t, 4 * probes.size()> expected{};
    gfx::Buffer rb;
    if (dev.create_buffer(sizeof(expected), VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Readback, &rb) != VK_SUCCESS)
        return false;
    pool_register(&pool);
    auto write_pages = [&](uint32_t value) {
        for (unsigned p = 0; p < pages; ++p) {
            const uint32_t word = value + p;
            std::memcpy(pool.base + p * page_size, &word, sizeof(word));
        }
    };
    write_pages(111);
    bool ok = true;
    for (unsigned pass = 0; pass < 2; ++pass) {
        gpu::run_frame_sync([&](gpu::Frame& f) {
            gpu::mirror_begin_submit(f, true);
            auto copy = [&](unsigned sample, uint32_t value) {
                const auto src = gpu::resolve_read(pool.gpu_base, pages * page_size, gpu::kReadVertex);
                if (!src.ok || !src.snapped) { ok = false; return; }
                for (size_t k = 0; k < probes.size(); ++k) {
                    const size_t index = sample * probes.size() + k;
                    expected[index] = value + probes[k];
                    VkBufferCopy region{src.offset + probes[k] * page_size, sizeof(uint32_t) * index, sizeof(uint32_t)};
                    vkCmdCopyBuffer(f.cb, src.buffer, rb.buffer, 1, &region);
                }
            };
            if (pass == 0) {
                copy(0, 111);
                write_pages(222);
                copy(1, 111);
                // Reuse the same guest address before submitting the commands.
                // Both preceding GPU copies must still read the old version.
                mem::notify_write_watch_forget(pool.gpu_base, pages * page_size);
                copy(2, 222);
                write_pages(333);
            } else {
                copy(3, 333);
            }
            gpu::mirror_capture_end(f.cb);
            gpu::mirror_end_submit();
        });
    }
    dev.invalidate_buffer(rb);
    ok &= !std::memcmp(rb.mapped, expected.data(), sizeof(expected));
    // Two bindings reach the same words through different mirror chunks.
    // A GPU update straddling the chunk boundary must update the tail of the
    // first copy and the intersecting prefix of the second one.
    constexpr std::array<uint32_t, 4> patch{11, 22, 33, 44};
    gpu::run_frame_sync([&](gpu::Frame& f) {
        gpu::mirror_begin_submit(f, true);
        const uint64_t address = pool.gpu_base + stride - 8;
        const auto left = gpu::resolve_read(address, 16, gpu::kReadVertex);
        const auto right = gpu::resolve_read(address + 8, 8, gpu::kReadVertex);
        if (!left.snapped || !right.snapped || left.buffer == right.buffer) { ok = false; }
        else {
            gpu::memory_barrier(f.cb);
            gpu::mirror_capture_update(f.cb, address, patch.data(), sizeof(patch));
            gpu::memory_barrier(f.cb);
            const VkBufferCopy whole{left.offset, 0, 16}, tail{right.offset, 16, 8};
            vkCmdCopyBuffer(f.cb, left.buffer, rb.buffer, 1, &whole);
            vkCmdCopyBuffer(f.cb, right.buffer, rb.buffer, 1, &tail);
        }
        gpu::mirror_capture_end(f.cb);
        gpu::mirror_end_submit();
    });
    dev.invalidate_buffer(rb);
    ok &= !std::memcmp(rb.mapped, patch.data(), 16) &&
          !std::memcmp(static_cast<uint8_t*>(rb.mapped) + 16, patch.data() + 2, 8);
    dev.destroy_buffer(rb);
    pool_unregister(&pool);
    return ok;
}

bool capture_sweep() {
    constexpr size_t page = 4096, bytes = 16 * page;
    if (!mem::heap_create(bytes) || !mem::heap_commit(0, bytes)) return false;
    MemoryPool pool;
    pool.base = reinterpret_cast<uint8_t*>(mem::kHeapBase);
    pool.gpu_base = mem::kHeapBase;
    pool.size = bytes;
    pool_register(&pool);
    bool ok = true;
    auto bind = [&](size_t index) {
        return gpu::resolve_read(pool.gpu_base + index * page, page, gpu::kReadVertex).snapped;
    };
    auto valid = [&](size_t index) { return gpu::mirror_span(pool.gpu_base + index * page, page).valid; };
    for (uint32_t present : {0, 20, 40, 50, 70, 71}) {
        gpu::run_frame_sync([&](gpu::Frame& f) {
            gpu::counters().presents.store(present);
            if (present) ++pool.base[2 * page];  // CPU rewrites before every poll, with no draw rebinding this page
            gpu::mirror_begin_submit(f, true);
            if (present == 0) {
                ok &= bind(0) && bind(1) && bind(2);
                ok &= gpu::mirror_capture_bind(pool.gpu_base + 3 * page, page, false, true).snapped;
            } else if (present < 70) {
                ok &= valid(2);                  // CPU refills still work while the initial bind is recent
                if (present == 50) ok &= bind(1);
            } else {
                ok &= !valid(0) && valid(1) && !valid(2) && valid(3);
                if (present == 71) ok &= bind(0) && valid(0) && bind(2) && valid(2);
            }
            gpu::mirror_capture_end(f.cb);
            gpu::mirror_end_submit();
        });
    }
    pool_unregister(&pool);
    return ok;
}

// The tail must preserve the prefix's writes both through a neighbouring
// chunk and through a large alias first allocated after the prefix was queued.
bool split_alias() {
    constexpr size_t stride = 4ull << 20, bytes = 3 * stride;
    if (!mem::heap_create(bytes) || !mem::heap_commit(0, bytes)) return false;
    MemoryPool pool;
    pool.base = reinterpret_cast<uint8_t*>(mem::kHeapBase);
    pool.gpu_base = mem::kHeapBase;
    pool.size = bytes;
    pool_register(&pool);
    const uint64_t addr = pool.gpu_base + stride - 8;
    std::memset(pool.base + stride - 12, 0x5a, 24);
    bool ok = true;
    gpu::run_frame_sync([&](gpu::Frame& f) {
        auto src = gpu::resolve_buffer(addr, 16);
        if (!src.ok) { ok = false; return; }
        vkCmdFillBuffer(f.cb, src.buffer, src.offset, 16, 0x11223344);
        gpu::note_gpu_write(addr, 16, gpu::kWriteFill);
        gpu::staged_publish_aliases(f);
        if (!gpu::split_flush(f)) { ok = false; return; }
        auto peer = gpu::resolve_buffer(addr + 8, 4);
        if (!peer.ok) { ok = false; return; }
        vkCmdFillBuffer(f.cb, peer.buffer, peer.offset, 4, 0x55667788);
        gpu::note_gpu_write(addr + 8, 4, gpu::kWriteFill);
        gpu::staged_publish_aliases(f);
        auto span = gpu::resolve_buffer(addr, stride / 4 + 16);
        auto dst = gpu::resolve_buffer(pool.gpu_base, 16);
        if (!span.ok || !dst.ok) { ok = false; return; }
        gpu::memory_barrier(f.cb);
        VkBufferCopy copy{span.offset, dst.offset, 16};
        vkCmdCopyBuffer(f.cb, span.buffer, dst.buffer, 1, &copy);
        gpu::note_gpu_write(pool.gpu_base, 16, gpu::kWriteCopy);
    });
    const std::array<uint32_t, 4> expected{0x11223344, 0x11223344, 0x55667788, 0x11223344};
    ok &= !std::memcmp(pool.base, expected.data(), 16) && !std::memcmp(pool.base + stride - 8, expected.data(), 16);
    ok &= pool.base[stride - 9] == 0x5a && pool.base[stride + 8] == 0x5a;
    // Drop the tail after the prefix has reached the queue. Its write must
    // still reach guest memory and the abandoned tail must leave no trace.
    std::memset(pool.base + 64, 0x5a, 8);
    gpu::run_frame_sync([&](gpu::Frame& f) {
        auto dst = gpu::resolve_buffer(pool.gpu_base + 64, 8);
        if (!dst.ok) { ok = false; return; }
        vkCmdFillBuffer(f.cb, dst.buffer, dst.offset, 4, 0x12345678);
        gpu::note_gpu_write(pool.gpu_base + 64, 4, gpu::kWriteFill);
        gpu::staged_publish_aliases(f);
        if (!gpu::split_flush(f)) { ok = false; return; }
        vkCmdFillBuffer(f.cb, dst.buffer, dst.offset + 4, 4, 0xaabbccdd);
        gpu::note_gpu_write(pool.gpu_base + 68, 4, gpu::kWriteFill);
        throw std::runtime_error("test abandoned staged tail");
    });
    const std::array<uint32_t, 2> partial{0x12345678, 0x5a5a5a5a};
    ok &= !std::memcmp(pool.base + 64, partial.data(), sizeof(partial));
    pool_unregister(&pool);
    return ok;
}

bool uniform_tail() {
    constexpr uint64_t size = 4ull << 20;
    if (!mem::heap_create(size) || !mem::heap_commit(0, size)) return false;
    MemoryPool pool;
    pool.base = reinterpret_cast<uint8_t*>(mem::kHeapBase);
    pool.gpu_base = mem::kHeapBase;
    pool.size = size;
    pool_register(&pool);
    bool ok = true;
    // Merge an adjacent or overlapping vertex range with a 48-byte matrix.
    // Read the entire descriptor tail, including the fourth row, through Vulkan.
    for (unsigned overlap : {0u, 16u}) {
        constexpr unsigned offset = 256, declared = 48, tail = 64;
        std::memset(pool.base + offset + declared, 0xa5 + overlap, tail);
        std::memset(pool.base + 512, 0, tail);
        gpu::run_frame_sync([&](gpu::Frame& f) {
            auto prefix = gpu::resolve_read(pool.gpu_base, offset + overlap, gpu::kReadVertex);
            auto src = gpu::resolve_read(pool.gpu_base + offset, declared, gpu::kReadUniform);
            auto dst = gpu::resolve_buffer(pool.gpu_base + 512, tail);
            if (!prefix.ok || !src.ok || !dst.ok || prefix.buffer != src.buffer) {
                ok = false;
                return;
            }
            VkBufferCopy region{src.offset + declared, dst.offset, tail};
            vkCmdCopyBuffer(f.cb, src.buffer, dst.buffer, 1, &region);
            gpu::note_gpu_write(pool.gpu_base + 512, tail, gpu::kWriteCopy);
        });
        if (std::memcmp(pool.base + offset + declared, pool.base + 512, tail)) {
            std::fprintf(stderr, "Stale uniform tail with %u bytes of overlap\n", overlap);
            ok = false;
        }
    }
    gpu::finish();
    pool_unregister(&pool);
    return ok;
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
    if (!refuse_import) {
        ok &= storage_binding_roundtrip(pool);
        for (auto format : {NVN_FORMAT_RGBA8, NVN_FORMAT_RGBA8_SRGB, NVN_FORMAT_BGRA8, NVN_FORMAT_BGRA8_SRGB})
            ok &= mutable_color_views(pool, format);
        ok &= sampled_rg_lifetime(pool);
    }
    gpu::finish();
    pool_unregister(&pool);
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    const bool split = argc > 1 && !std::strcmp(argv[1], "split_alias");
    const bool uniform = argc > 1 && !std::strcmp(argv[1], "uniform");
    const bool refuse_import = argc > 1 && !split && !uniform;
    const bool sweep = refuse_import && !std::strcmp(argv[1], "sweep");
    const bool capture = sweep || (refuse_import && !std::strcmp(argv[1], "capture"));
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
    config_set("nvn", "pool_view", capture ? "1" : "0");
    if (sweep) config_set("nvn", "mirror_valid_s", "1");
    if (capture) {
        config_set("nvn", "submit_batch", "frame");
        config_set("nvn", "mirror_capture", "1");
        config_set("nvn", "pool_mirror_mb", "128");
    }
    if (disjoint) config_set("nvn", "mirror_capture", "1");
    config_set("nvn", "pool_chunk_unviewed", "1");
    if (refuse_import && !dev->features().external_memory_host) {
        std::puts("Device has no host-pointer import to refuse");
        return 77;
    }
    auto gauges = [] { return std::array{vk_gauge_buffers().get(), vk_gauge_memory_allocs().get(), vk_gauge_memory_bytes().get(),
                                         vk_gauge_fences().get(), vk_gauge_command_buffers().get(), vk_gauge_semaphores().get()}; };
    const auto before = gauges();
    if (dev->features().external_memory_host != refuse_import || !gpu::init_for_test(*dev)) return 1;
    const bool ok = uniform ? uniform_tail() : split ? split_alias() : sweep ? capture_sweep() : capture ? capture_roundtrip(*dev) : exercise_pool(refuse_import, disjoint);
    gpu::shutdown_for_test();
    mem::shutdown();
    const auto validation = dev->validation_stats();
    std::printf("%s: pool readback %s, validation %s, %llu errors %s\n",
                dev->properties().deviceName, ok ? "passed" : "failed", dev->validation_enabled() ? "on" : "unavailable",
                static_cast<unsigned long long>(validation.errors), validation.first_error.c_str());
    if (gauges() != before) {
        std::puts("Vulkan pool gauges did not return to baseline");
        return 1;
    }
    return ok && !validation.errors ? 0 : 1;
}
