// SPDX-License-Identifier: GPL-3.0-or-later
// Registration of the NVN implementations (S4d). Each family of entry points lives in its own api_*.cpp and exposes
// one register function, which calls NVN_REG (nvn_abi.h) for every function it implements.
#pragma once
#include "nvn_abi.h"
#include "nvn_decoded.h"

namespace nxrt::nvn {

// Plain-data families (builders, state objects, samplers, texture views): api_*.cpp, no GPU involved.
void register_api_builders();       // DeviceBuilder, QueueBuilder, MemoryPoolBuilder, BufferBuilder, WindowBuilder, EventBuilder
void register_api_sampler();        // SamplerBuilder, Sampler
void register_api_texture_builder();// TextureBuilder, TextureView
void register_api_blend_color();    // BlendState, ColorState, ChannelMaskState
void register_api_vertex();         // VertexAttribState, VertexStreamState (the reference family)
void register_api_depth_poly_ms();  // DepthStencilState, PolygonState, MultisampleState

// Command buffer: lifecycle and memory bookkeeping (api_cmdbuf.cpp), recorders of the state and bind commands (api_cmd_state.cpp)
// and of draws, clears, copies, compute, counters, sync (api_cmd_work.cpp). All of them only record; no GPU involved.
using RecordProfile = void (*)(int64_t elapsed_ns, uint32_t cmds);
void register_api_cmdbuf(RecordProfile profile = nullptr);
namespace be { struct ShaderInfo; struct TexturePool; }
using PrewarmProgram = void (*)(const be::ShaderInfo* const stages[6]);
using TexturesBound = void (*)(be::TexturePool*, const uint64_t*, int);
void register_api_cmd_state(PrewarmProgram program_bound = nullptr, TexturesBound textures_bound = nullptr);
void register_api_cmd_work(bool (*debug_labels)() = nullptr);

// Host-side families that talk to the GPU layer only through nvn_gpu.h.
void register_api_device();         // Device, Queue, Sync, Event, Window (api_device.cpp)
void register_api_memory();         // MemoryPool, Buffer, TexturePool, SamplerPool (api_memory.cpp)
void register_api_texture_layout(); // Storage size, alignment and sparse tile layout
void register_api_texture();        // Texture and the builder functions that need the layout (api_texture.cpp)
void register_api_program(PrewarmProgram prewarm = nullptr);        // Program (api_program.cpp)
void register_api_dlss();           // NVN2 DLSS network, builder, parameters and nvnCommandBufferEvaluateDlss (api_dlss.cpp)

// Registers every implementation above; called by install_backend(). Idempotent.
void register_all_impls();

}  // namespace nxrt::nvn
