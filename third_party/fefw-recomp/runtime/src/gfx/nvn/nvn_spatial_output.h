// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cmath>
#include <string_view>
#include <volk.h>

#include "nxrt/nvn_backend.h"

namespace nxrt::nvn::be::gpu {

inline bool spatial_output_shader(std::string_view hash) {
    return hash == "0794aaf86ae7fd58" || hash == "6139946183e76e3d" || hash == "9d2efe26d94e3ac0";
}

// Spatial dispatch uses the A8xx family policy. Pass optimizations default on
// only for the A830 device on which both paths were measured.
inline bool turnip_a830(VkDriverId driver, uint32_t id) {
    return driver == VK_DRIVER_ID_MESA_TURNIP && id == 0x44050000;
}

inline bool turnip_a8xx(VkDriverId driver, uint32_t id) {
    // Turnip exposes the low 32 bits of Freedreno's chip_id as deviceID. The
    // 0x44 family byte is shared by A8xx models (e.g. A830 0x44050000).
    return driver == VK_DRIVER_ID_MESA_TURNIP && (id >> 24) == 0x44;
}

inline bool bypass_turnip_spatial_output(VkDriverId driver, uint32_t device_id, bool known_shader, VkExtent2D guest_dst) {
    return known_shader && turnip_a8xx(driver, device_id) && guest_dst.width == 3840 && guest_dst.height == 2160;
}

// Mode 1 disables the DLSS evaluation. Its final spatial dispatch still binds
// the 720p scratch image even when the tone mapper just wrote the native scene.
inline bool native_spatial_scene(const GameViewportInfo& vp, std::string_view cs, std::string_view fs, VkExtent2D target) {
    if (!vp.dlss_bypassed || cs != "9d2efe26d94e3ac0" || target.width != vp.render_w || target.height != vp.render_h)
        return false;
    return fs == "bf9de56bc2edcf37" || fs == "9b73d3e9a467d01a" || fs == "8ebbfb88f749b1c8" || fs == "fc98f9a31ceeadc3";
}

// Window draws and TAAU both use guest texels. Convert the base/UI rectangle
// with the window texture's actual scale, including after a failed rescale.
// Swapchain dimensions (and thus HiDPI backing scale) enter only at present.
inline VkExtent2D window_base_extent(const GameViewportInfo& vp, VkExtent3D image, float scale) {
    if (!vp.apply_present_crop || !vp.base_w || !vp.base_h) return {image.width, image.height};
    auto edge = [scale](uint32_t guest, uint32_t limit) {
        return std::min(limit, static_cast<uint32_t>(std::max(1L, std::lround(double(guest) * scale))));
    };
    return {edge(vp.base_w, image.width), edge(vp.base_h, image.height)};
}

// A smaller or offset NVN crop selects a view into the composed image. In
// handheld mode XC2 can still request a docked-size crop covering the entire
// base. Restrict that crop to the pixels the renderer actually populated.
inline void apply_window_base_crop(int32_t (&crop)[4], const GameViewportInfo& vp, VkExtent3D image,
                                   float scale, bool turnip) {
    if (!vp.apply_present_crop || !vp.base_w || !vp.base_h) return;
    const VkExtent2D visible = turnip ? window_base_extent(vp, image, scale) : VkExtent2D{vp.base_w, vp.base_h};
    const VkExtent2D whole = turnip ? visible : VkExtent2D{image.width, image.height};
    const bool covers_base = crop[2] <= 0 || crop[3] <= 0 ||
                             (crop[0] == 0 && crop[1] == 0 && uint32_t(crop[2]) >= whole.width && uint32_t(crop[3]) >= whole.height);
    if (covers_base && (visible.width < image.width || visible.height < image.height)) {
        crop[0] = crop[1] = 0;
        crop[2] = static_cast<int32_t>(visible.width);
        crop[3] = static_cast<int32_t>(visible.height);
    }
}

inline void record_spatial_transfer(VkCommandBuffer cb, VkImage src, VkImage dst, VkExtent3D from, VkExtent2D to,
                                    VkImageAspectFlags src_aspect, VkImageAspectFlags dst_aspect, bool same_format, VkFilter filter) {
    const VkImageSubresourceLayers s{src_aspect, 0, 0, 1}, d{dst_aspect, 0, 0, 1};
    if (same_format && from.width == to.width && from.height == to.height) {
        VkImageCopy copy{};
        copy.srcSubresource = s;
        copy.dstSubresource = d;
        copy.extent = {to.width, to.height, 1};
        vkCmdCopyImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    } else {
        VkImageBlit blit{};
        blit.srcSubresource = s;
        blit.dstSubresource = d;
        blit.srcOffsets[1] = {static_cast<int32_t>(from.width), static_cast<int32_t>(from.height), 1};
        blit.dstOffsets[1] = {static_cast<int32_t>(to.width), static_cast<int32_t>(to.height), 1};
        vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, filter);
    }
}
}  // namespace nxrt::nvn::be::gpu
