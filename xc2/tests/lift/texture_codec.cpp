// SPDX-License-Identifier: GPL-3.0-or-later
#include "astc2bc7.h"
#include "test_framework.h"
#include <array>
#include <cstdint>
#include <cstring>
NXTEST_GROUP(texture_codec)

NXTEST(astc_constant_blocks_decode_and_transcode_on_the_host) {
    // Four RGBA16 components in an LDR ASTC void-extent block.
    const std::array<uint8_t, 16> block{0xfc, 0xfd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                         0xff, 0xff, 0x00, 0x00, 0x44, 0x44, 0xff, 0xff};
    const std::array<uint8_t, 4> expected{255, 0, 68, 255};
    REQUIRE(a2b_init(nullptr) == A2B_OK);
    for (auto format : {A2B_ASTC_UNORM, A2B_ASTC_SRGB}) {
        a2b_input input{format, 5, 4, 5, 4};
        std::array<uint8_t, 5 * 4 * 4> rgba{};
        REQUIRE(a2b_decode_astc_rgba8(&input, block.data(), block.size(), 1, rgba.data(), nullptr) == A2B_OK);
        for (size_t i = 0; i < rgba.size(); i += 4) CHECK(std::memcmp(rgba.data() + i, expected.data(), 4) == 0);
        a2b_options options{};
        options.threads = 1;
        a2b_format result{};
        std::array<uint8_t, 32> bc7{};
        CHECK_EQ(a2b_output_size(&input), bc7.size());
        REQUIRE(a2b_transcode(&input, block.data(), block.size(), &options, &result, bc7.data(), bc7.size(), nullptr) == A2B_OK);
        CHECK_EQ(result, format == A2B_ASTC_SRGB ? A2B_BC7_SRGB : A2B_BC7_UNORM);
        CHECK(bc7[0] != 0);
    }
}
