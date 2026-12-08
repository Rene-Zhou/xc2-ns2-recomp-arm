// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gfx/nvn_app.h"

namespace quad_draw {
inline void position_shader(nxrt::nvn::be::ShaderInfo& vs) {
    using nxrt::nvn::be::ShaderStage;
    vs.stage = ShaderStage::Vertex;
    vs.hash = "unit-box-position";
    // Synthetic vertex main copies location 0 to Position. RGB32F supplies w=1.
    vs.set_spirv({0x07230203, 0x10000, 0, 12, 0, 0x20011, 1, 0x3000e, 0, 1,
        0x7000f, 0, 1, 0x6e69616d, 0, 2, 3, 0x40047, 2, 30, 0, 0x40047, 3, 11, 0,
        0x20013, 4, 0x30021, 5, 4, 0x30016, 6, 32, 0x40017, 7, 6, 4, 0x40020, 8, 1, 7,
        0x40020, 9, 3, 7, 0x4003b, 8, 2, 1, 0x4003b, 9, 3, 3, 0x50036, 4, 1, 0, 5,
        0x200f8, 10, 0x4003d, 7, 11, 2, 0x3003e, 3, 11, 0x100fd, 0x10038});
}

inline void solid_shader(nxrt::nvn::be::ShaderInfo& fs) {
    fs.stage = nxrt::nvn::be::ShaderStage::Fragment;
    fs.hash = "unit-cube-solid";
    // layout(location=0) out vec4 color; void main() { color = vec4(1.0); }
    fs.set_spirv({0x07230203,0x10000,0,11,0,0x20011,1,0x3000e,0,1,0x6000f,4,9,0x6e69616d,0,8,
        0x30010,9,7,0x40047,8,30,0,0x20013,1,0x30016,2,32,0x40017,3,2,4,0x40020,4,3,3,
        0x30021,5,1,0x4002b,2,6,0x3f800000,0x7002c,3,7,6,6,6,6,0x4003b,4,8,3,0x50036,1,9,0,5,
        0x200f8,10,0x3003e,8,7,0x100fd,0x10038});
}

inline void bind_quad_state(auto& api, NVNcommandBuffer* c, NVNprogram* guest, NVNbufferAddress vb, size_t size) {
    api.nvnCommandBufferBindProgram(c, guest, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    NVNvertexAttribState at{};
    api.nvnVertexAttribStateSetDefaults(&at);
    api.nvnVertexAttribStateSetFormat(&at, NVN_FORMAT_RGB32F, 0);
    NVNvertexStreamState stream{};
    api.nvnVertexStreamStateSetDefaults(&stream);
    api.nvnVertexStreamStateSetStride(&stream, 3 * sizeof(float));
    api.nvnCommandBufferBindVertexAttribState(c, 1, &at);
    api.nvnCommandBufferBindVertexStreamState(c, 1, &stream);
    api.nvnCommandBufferBindVertexBuffer(c, 0, vb, size);
    NVNcolorState color{};
    api.nvnColorStateSetDefaults(&color);
    api.nvnCommandBufferBindColorState(c, &color);
    NVNchannelMaskState mask{};
    api.nvnChannelMaskStateSetDefaults(&mask);
    api.nvnCommandBufferBindChannelMaskState(c, &mask);
    NVNpolygonState poly{};
    api.nvnPolygonStateSetDefaults(&poly);
    api.nvnPolygonStateSetCullFace(&poly, NVN_FACE_NONE);
    api.nvnCommandBufferBindPolygonState(c, &poly);
}
} // namespace quad_draw
