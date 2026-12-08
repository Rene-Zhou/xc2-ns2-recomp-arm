// SPDX-License-Identifier: GPL-3.0-or-later
// Real headless pipelines. Gate Vulkan creation to keep a worker in flight
// without depending on driver compile times or the platform shader cache.
#include "nvn_gpu_internal.h"
#include "nvn_pipeline.h"
#include "nxrt/config.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <semaphore>
#include <string>
#include <thread>
#include <unistd.h>

namespace gpu = nxrt::nvn::be::gpu;
using namespace nxrt::nvn::be;
using namespace std::chrono_literals;

namespace {
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::abort(); } } while (false)

struct ShaderBlob { const uint32_t* words; size_t bytes; };
#include "mask_clear_shaders.inc"

PFN_vkCreateGraphicsPipelines create_pipelines;
PFN_vkCreateShaderModule create_module;
PFN_vkDestroyPipeline destroy_pipeline;
std::thread::id render_thread;
std::atomic<unsigned> on_render{0}, on_worker{0}, made{0}, destroyed{0};
std::atomic<bool> block_next{false}, fail_pipeline{false}, fail_module{false};
std::binary_semaphore entered{0}, resume{0};

VKAPI_ATTR VkResult VKAPI_CALL create(VkDevice d, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo* info,
                                      const VkAllocationCallbacks* alloc, VkPipeline* out) {
    if (std::this_thread::get_id() == render_thread) ++on_render;
    else ++on_worker;
    if (block_next.exchange(false)) {
        entered.release();
        CHECK(resume.try_acquire_for(15s));
    }
    if (fail_pipeline.exchange(false)) {
        *out = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const VkResult result = create_pipelines(d, cache, n, info, alloc, out);
    if (result == VK_SUCCESS) made += n;
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL module(VkDevice d, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* alloc, VkShaderModule* out) {
    if (fail_module.exchange(false)) {
        *out = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return create_module(d, info, alloc, out);
}

VKAPI_ATTR void VKAPI_CALL destroy(VkDevice d, VkPipeline pipe, const VkAllocationCallbacks* alloc) {
    if (pipe) ++destroyed;
    destroy_pipeline(d, pipe, alloc);
}

template<class Predicate>
void await(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!ready()) {
        CHECK(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(1ms);
    }
}

struct Scene {
    ShaderInfo vs, fs, other_fs;
    uint64_t presents = 0;

    Scene() {
        vs.hash = "1111111111111111";
        vs.stage = ShaderStage::Vertex;
        vs.set_spirv({std::begin(kMaskClearVert), std::end(kMaskClearVert)});
        CHECK(reflect_spirv(vs.spirv.data(), vs.spirv.size(), vs.refl));
        for (auto* s : {&fs, &other_fs}) {
            s->hash = s == &fs ? "2222222222222222" : "3333333333333333";
            s->stage = ShaderStage::Fragment;
            s->set_spirv({std::begin(kMaskClearFrag_k0_l0), std::end(kMaskClearFrag_k0_l0)});
            CHECK(reflect_spirv(s->spirv.data(), s->spirv.size(), s->refl));
            s->push_bytes = 16;
        }
    }

    VkPipeline lookup(uint8_t mask, bool may_defer = true, bool presenting = true, bool other = false) {
        VkPipeline result = VK_NULL_HANDLE;
        gpu::run_on_render_thread([&] {
            if (presenting) gpu::gpl_note_presents(++presents);
            const ShaderInfo* stages[6] = {&vs, other ? &other_fs : &fs};
            auto* layout = gpu::prog_layout(stages);
            CHECK(layout);
            gpu::GraphicsKey key{};
            key.stage[0] = stages[0];
            key.stage[1] = stages[1];
            key.color_count = 1;
            key.color_format[0] = VK_FORMAT_R8G8B8A8_UNORM;
            key.write_mask[0] = mask;
            key.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            result = gpu::graphics_pipeline(key, *layout, may_defer ? 9 : 3, [](const gpu::GraphicsKey&, uint32_t count) { return count > 6; });
        });
        return result;
    }
};

void async_builds(Scene& scene) {
    block_next = true;
    CHECK(!scene.lookup(2));
    CHECK(entered.try_acquire_for(10s));
    for (int i = 0; i < 32; ++i) CHECK(!scene.lookup(2));
    CHECK(gpu::prewarm_stats().requested_at_draw == 1);
    CHECK(gpu::counters().whole_pipeline_draws_deferred == 33);
    CHECK(on_worker == 1 && on_render == 1);
    resume.release();
    await([] { return gpu::prewarm_stats().built == 1; });
    const auto pipe = scene.lookup(2);
    CHECK(pipe && scene.lookup(2) == pipe);

    // A required use of the identical key must obtain the already running build.
    block_next = true;
    CHECK(!scene.lookup(3));
    CHECK(entered.try_acquire_for(10s));
    auto required = std::async(std::launch::async, [&] { return scene.lookup(3, false); });
    CHECK(required.wait_for(25ms) == std::future_status::timeout);
    resume.release();
    CHECK(required.get() && on_worker == 2 && on_render == 1);

    // Exercise failures in both module resolution and pipeline creation.
    fail_module = true;
    CHECK(!scene.lookup(4, true, true, true));
    CHECK(!scene.lookup(4, false, true, true));
    fail_pipeline = true;
    CHECK(!scene.lookup(5));
    CHECK(!scene.lookup(5, false));
    const auto deferred = gpu::counters().whole_pipeline_draws_deferred.load();
    for (int i = 0; i < 16; ++i) {
        CHECK(!scene.lookup(4, true, true, true));
        CHECK(!scene.lookup(5));
    }
    CHECK(gpu::prewarm_stats().failed == 2 && gpu::prewarm_stats().requested_at_draw == 4);
    CHECK(gpu::counters().whole_pipeline_draws_deferred == deferred);
    CHECK(on_worker == 3 && on_render == 1);

    // Leave a completed, untaken pipeline, one in the driver, and one still queued.
    CHECK(!scene.lookup(6));
    await([] { return gpu::prewarm_stats().built == 3; });
    block_next = true;
    CHECK(!scene.lookup(7));
    CHECK(entered.try_acquire_for(10s));
    CHECK(!scene.lookup(8));
    auto stop = std::async(std::launch::async, [] { gpu::prewarm_shutdown(); });
    await([] {
        for (const auto& [name, value] : nxrt::gauge_read_all())
            if (name == "nvn.prewarm.queue") return value == 0;
        return false;
    });
    CHECK(stop.wait_for(0ms) == std::future_status::timeout);
    resume.release();
    stop.get();
    CHECK(on_worker == 5);
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 2);
    const std::string mode = argv[1];
    const bool async = mode == "auto" || mode == "on";
    std::string directory = (std::filesystem::temp_directory_path() / "xc2-async-XXXXXX").string();
    CHECK(mkdtemp(directory.data()));
    const auto keys = directory + "/keys.bin";
    nxrt::config_set("nvn", "pipeline_keys", keys.c_str());
    nxrt::config_set("nvn", "pipeline_cache", "");
    nxrt::config_set("nvn", "prewarm", mode == "no_prewarm" ? "0" : "1");
    nxrt::config_set("nvn", "prewarm_threads", mode == "no_workers" ? "0" : "1");
    nxrt::config_set("nvn", "prewarm_boot", "0");
    nxrt::config_set("nvn", "gpl", "0");

    Scene scene;
    nxrt::gfx::DeviceDesc desc{};
    desc.headless = desc.validation = true;
    std::string why;
    auto dev = nxrt::gfx::Device::create(desc, &why);
    if (!dev) { std::fprintf(stderr, "%s\n", why.c_str()); return 1; }
    CHECK(gpu::init_for_test(*dev));
    gpu::run_on_render_thread([] { render_thread = std::this_thread::get_id(); });
    create_pipelines = vkCreateGraphicsPipelines;
    create_module = vkCreateShaderModule;
    destroy_pipeline = vkDestroyPipeline;
    vkCreateGraphicsPipelines = create;
    vkCreateShaderModule = module;
    vkDestroyPipeline = destroy;

    CHECK(scene.lookup(1, true, false)); // no presents yet
    CHECK(on_render == 1 && on_worker == 0);
    if (async) {
        async_builds(scene);
    } else {
        const auto pipe = scene.lookup(2);
        CHECK(pipe && scene.lookup(2) == pipe);
        CHECK(on_render == 2 && on_worker == 0 && gpu::prewarm_stats().requested_at_draw == 0);
    }
    gpu::shutdown_for_test();
    CHECK(made == destroyed);
    if (async) {
        // Adopt a recorded, as-yet unscheduled key with the real draw stages.
        CHECK(gpu::init_for_test(*dev));
        gpu::run_on_render_thread([] { render_thread = std::this_thread::get_id(); });
        CHECK(!scene.lookup(2));
        CHECK(scene.lookup(2, false));
        CHECK(gpu::prewarm_stats().loaded == 8 && gpu::prewarm_stats().requested_at_draw == 1);
        CHECK(gpu::prewarm_stats().built == 1 && gpu::prewarm_stats().claimed == 0);
        gpu::shutdown_for_test();
        CHECK(made == destroyed);
    }
    vkCreateGraphicsPipelines = create_pipelines;
    vkCreateShaderModule = create_module;
    vkDestroyPipeline = destroy_pipeline;
    const auto validation = dev->validation_stats();
    std::printf("%s: %u render-thread creates, %u worker creates, %u handles destroyed; validation %s, %llu errors, %llu warnings\n",
                mode.c_str(), on_render.load(), on_worker.load(), destroyed.load(), dev->validation_enabled() ? "on" : "off",
                (unsigned long long)validation.errors, (unsigned long long)validation.warnings);
    CHECK(!validation.errors);
    std::filesystem::remove_all(directory);
}
