// SPDX-License-Identifier: GPL-3.0-or-later
#include "nvn_impl.h"
#include "nvn_gpu.h"
#include "nvn_shaders.h"

#include <atomic>
#include <mutex>

namespace nxrt::nvn::be { extern std::atomic<bool> g_tex_prep_on; }

namespace nxrt::nvn {

void gprof_note_recording(int64_t elapsed_ns, uint32_t cmds);

void register_all_impls() {
    static std::once_flag once;
    std::call_once(once, [] {
        register_api_builders();
        register_api_sampler();
        register_api_texture_builder();
        register_api_blend_color();
        register_api_vertex();
        register_api_depth_poly_ms();
        register_api_cmdbuf(gprof_note_recording);
        register_api_cmd_state(be::gpu::program_bound, [](be::TexturePool* pool, const uint64_t* handles, int count) {
            if (be::g_tex_prep_on.load(std::memory_order_relaxed)) be::textures_note_bound(pool, handles, count);
        });
        register_api_cmd_work(be::gpu::debug_labels);
        register_api_device();
        register_api_memory();
        register_api_texture();
        register_api_program([](const be::ShaderInfo* const stages[6]) {
            if (be::gpu::active()) be::gpu::prewarm_program_shaders(stages);
        });
        register_api_dlss();
        // Open the shader cache now, at backend install: its recorded-order preload starts reading on background threads
        // before the game builds its first program.
        be::shader_cache();
    });
}

}  // namespace nxrt::nvn
