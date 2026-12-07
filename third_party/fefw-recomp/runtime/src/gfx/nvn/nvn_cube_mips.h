// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "nvn_gpu_internal.h"

#include <bit>

namespace nxrt::nvn::be::gpu {

// Different mips cannot share a Vulkan framebuffer. Keep a small cube's faces
// and mips in separate array layers during a run of draws. All guest viewport
// coordinates remain unchanged. The two region lists preserve every LOAD and
// publish only the subresources actually attached.
class CubeMipBatch {
public:
    static constexpr uint32_t max_side = 64, max_levels = 7;

    // Different Vulkan images can name overlapping guest storage. Sparse or
    // host-backed resources have no comparable contiguous guest range.
    static bool disjoint_storage(const Texture& target, const Texture& input) {
        if (!target.mem || !input.mem || !target.storage_size || !input.storage_size || target.vpool || input.vpool) return false;
        const auto src = reinterpret_cast<uintptr_t>(input.mem);
        const auto dst = reinterpret_cast<uintptr_t>(target.mem);
        return src <= dst ? dst - src >= input.storage_size : src - dst >= target.storage_size;
    }

    bool active() const { return bool(target_); }
    bool contains(Texture* t, uint32_t face) const { return t == target_.get() && face / 6 == first_face_ / 6; }
    uint32_t layer(uint32_t face, uint32_t mip) const { return (face - first_face_) * levels_ + mip; }
    uint32_t layers() const { return levels_ * 6; }
    unsigned touched_layers() const { return std::popcount(touched_); }
    VkImageView view() const { return slot_->image.view; }
    void attach(uint32_t face, uint32_t mip) { touched_ |= uint64_t{1} << layer(face, mip); }

    bool begin(Frame& f, Texture* t, uint32_t face, VkFormat fmt) {
        const auto e = tex_image_extent(t);
        const auto levels = tex_levels(t);
        if (e.width > max_side || e.height > max_side || !levels || levels > max_levels ||
            device().properties().limits.maxFramebufferLayers < 6 * max_levels) return false;
        // Repeated format/size changes must not accumulate allocations in flight.
        // These small images are shared by all submissions on the replay queue.
        Slot* available = nullptr;
        for (Slot& slot : slots_) {
            if (slot.image.image && slot.image.format == fmt) { available = &slot; break; }
            if (!available && !slot.image.image) available = &slot;
        }
        if (!available) return false;
        if (!available->image.image) {
            gfx::ImageDesc desc;
            desc.width = desc.height = max_side;
            desc.array_layers = 6 * max_levels;
            desc.format = fmt;
            desc.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            desc.name = "NVN cube mip attachments";
            if (device().create_image(desc, &available->image) != VK_SUCCESS) return false;
        }
        slot_ = available;
        first_face_ = face / 6 * 6;
        levels_ = levels;
        target_ = Ref<Texture>::share(t);
        touched_ = 0;
        copy(f, true);
        return true;
    }

    void publish(Frame& f) {
        if (touched_) copy(f, false);
        target_ = {};
    }

    void abort() {
        target_ = {};
        // The aborted buffer may have recorded a transition for either image.
        // Defer destruction since earlier submitted frames can still use them.
        for (Slot& slot : slots_) {
            if (slot.image.image) {
                auto old = slot.image;
                defer_destroy([old]() mutable { device().destroy_image(old); });
                slot = {};
            }
        }
        slot_ = nullptr;
    }
    void shutdown() {
        target_ = {};
        for (Slot& slot : slots_) { device().destroy_image(slot.image); slot = {}; }
        slot_ = nullptr;
    }

private:
    struct Slot {
        gfx::Image image;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    };
    Slot slots_[2];
    Slot* slot_ = nullptr;
    Ref<Texture> target_;
    uint32_t first_face_ = 0, levels_ = 0;
    uint64_t touched_ = 0;

    void to(Frame& f, VkImageLayout next) {
        image_barrier(f.cb, slot_->image.image, slot_->layout, next, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, slot_->image.array_layers);
        slot_->layout = next;
    }

    void copy(Frame& f, bool load) {
        Texture* t = target_.get();
        VkImageCopy regions[6 * max_levels];
        uint32_t count = 0;
        for (uint32_t face = 0; face < 6; ++face) {
            for (uint32_t mip = 0; mip < levels_; ++mip) {
                const auto slot = face * levels_ + mip;
                if (!load && !(touched_ & (uint64_t{1} << slot))) continue;
                const VkImageSubresourceLayers src{VK_IMAGE_ASPECT_COLOR_BIT, mip, first_face_ + face, 1};
                const VkImageSubresourceLayers tmp{VK_IMAGE_ASPECT_COLOR_BIT, 0, slot, 1};
                auto& r = regions[count++];
                r = {};
                r.srcSubresource = load ? src : tmp;
                r.dstSubresource = load ? tmp : src;
                r.extent = tex_image_extent(t, mip);
                r.extent.depth = 1;
            }
        }
        const auto src_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        const auto dst_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        tex_transition(t, f, load ? src_layout : dst_layout);
        to(f, load ? dst_layout : src_layout);
        vkCmdCopyImage(f.cb, load ? tex_image(t) : slot_->image.image, src_layout,
                       load ? slot_->image.image : tex_image(t), dst_layout, count, regions);
        if (load) to(f, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        else tex_transition(t, f, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
};

}  // namespace nxrt::nvn::be::gpu
