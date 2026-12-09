// SPDX-License-Identifier: GPL-3.0-or-later
#include "gfx/nvn_app.h"
#include "nvn_gpu_internal.h"
#include "nvn_present_pass.h"

NXTEST_GROUP(gfx_nvn_slice_sampling)

using namespace nxrt;
using namespace nxrt::nvn::be;

NXTEST(sample_second_slice) {
    nvnapp::App app;
    REQUIRE(app.init());
    REQUIRE(app.dev->validation_enabled());
    auto& dev = *app.dev;
    uint32_t count = 0;
    REQUIRE(vkEnumerateDeviceExtensionProperties(dev.physical(), nullptr, &count, nullptr) == VK_SUCCESS);
    std::vector<VkExtensionProperties> extensions(count);
    REQUIRE(vkEnumerateDeviceExtensionProperties(dev.physical(), nullptr, &count, extensions.data()) == VK_SUCCESS);
    VkPhysicalDeviceImage2DViewOf3DFeaturesEXT supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_2D_VIEW_OF_3D_FEATURES_EXT};
    for (const auto& ext : extensions) {
        if (std::strcmp(ext.extensionName, VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME) == 0) {
            VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &supported};
            vkGetPhysicalDeviceFeatures2(dev.physical(), &query);
            break;
        }
    }
    CHECK_EQ(dev.features().sampler_2d_view_of_3d, bool(supported.sampler2DViewOf3D));

    NVNtextureBuilder builder{};
    auto& api = app.api;
    api.nvnTextureBuilderSetDevice(&builder, app.device.get());
    api.nvnTextureBuilderSetDefaults(&builder);
    api.nvnTextureBuilderSetTarget(&builder, NVN_TEXTURE_TARGET_3D);
    api.nvnTextureBuilderSetSize3D(&builder, 1, 1, 2);
    api.nvnTextureBuilderSetFormat(&builder, NVN_FORMAT_RGBA8);
    const size_t bytes = api.nvnTextureBuilderGetStorageSize(&builder);
    const auto offset = app.pool_main->take(bytes, api.nvnTextureBuilderGetStorageAlignment(&builder));
    api.nvnTextureBuilderSetStorage(&builder, app.pool_main->obj.get(), offset);
    NVNtexture guest{};
    REQUIRE(api.nvnTextureInitialize(&guest, &builder));
    Texture* volume = host_of<Texture>(&guest);

    // Two distinct slices catch an accidental view of layer zero. An unsupported
    // sampler follows the same black dummy path as a missing replay descriptor.
    constexpr uint8_t pixels[2][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}};
    gfx::Buffer upload, readback;
    REQUIRE(dev.create_buffer(sizeof pixels, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, gfx::MemoryUse::Upload, &upload) == VK_SUCCESS);
    REQUIRE(dev.create_buffer(4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Readback, &readback) == VK_SUCCESS);
    std::memcpy(upload.mapped, pixels, sizeof pixels);
    dev.flush_buffer(upload);
    gfx::ImageDesc id;
    id.width = id.height = 1;
    id.format = VK_FORMAT_R8G8B8A8_UNORM;
    id.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    gfx::Image dst;
    REQUIRE(dev.create_image(id, &dst) == VK_SUCCESS);
    PresentPass pass;
    REQUIRE(pass.init(dev, id.format));
    bool recorded = false;
    gpu::run_frame_sync([&](gpu::Frame& frame) {
        if (!gpu::tex_gpu(volume)) return;
        gpu::ViewRequest request;
        request.base_layer = 1;
        VkImageView slice = gpu::tex_sampled_view(volume, request);
        if (bool(slice) != bool(supported.sampler2DViewOf3D)) return;
        gpu::tex_transition(volume, frame, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {1, 1, 2};
        vkCmdCopyBufferToImage(frame.cb, upload.buffer, gpu::tex_image(volume), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        gpu::tex_transition(volume, frame, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (!slice) slice = gpu::dummy_view(VK_IMAGE_VIEW_TYPE_2D, false);
        gpu::image_barrier(frame.cb, dst.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                           VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1);
        pass.record(frame.cb, dst.view, {1, 1}, slice, {1, 1}, nullptr, false);
        gpu::image_barrier(frame.cb, dst.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1);
        copy.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(frame.cb, dst.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &copy);
        recorded = true;
    });
    CHECK(recorded);
    if (recorded) {
        dev.invalidate_buffer(readback);
        const uint8_t expected[4] = {0, uint8_t(supported.sampler2DViewOf3D ? 255 : 0), 0, 255};
        CHECK(std::memcmp(readback.mapped, expected, sizeof expected) == 0);
    }
    pass.shutdown();
    dev.destroy_image(dst);
    dev.destroy_buffer(readback);
    dev.destroy_buffer(upload);
    api.nvnTextureFinalize(&guest);
    app.finish();
    const auto validation = app.validation();
    std::printf("    %s: %s, validation %llu errors, %llu warnings\n", dev.properties().deviceName,
                supported.sampler2DViewOf3D ? "sampled slice 1" : "sampled fallback",
                static_cast<unsigned long long>(validation.errors), static_cast<unsigned long long>(validation.warnings));
    CHECK_EQ(validation.errors, 0ull);
    CHECK_EQ(validation.warnings, 0ull);
}
