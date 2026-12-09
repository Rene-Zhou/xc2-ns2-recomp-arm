// SPDX-License-Identifier: GPL-3.0-or-later
#include "quad_draw.h"
#include "nvn_gpu_internal.h"
#include "../vk_gauges.h"

#include <algorithm>
#include <chrono>
#include <future>
#include <thread>

NXTEST_GROUP(gfx_nvn_staged_overlap)

namespace {
using namespace nxrt;
using namespace nxrt::nvn::be;
using namespace std::chrono_literals;

// A queue dependency the test releases explicitly. This keeps both snapshots
// live even on a driver fast enough to complete every draw between host calls.
struct QueueGate {
    gfx::Device& dev;
    VkSemaphore sem{};
    bool pending = false;

    bool close() {
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
        if (vkCreateSemaphore(dev.device(), &ci, nullptr, &sem) != VK_SUCCESS) return false;
        VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        wait.semaphore = sem;
        wait.value = 1;
        wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        submit.waitSemaphoreInfoCount = 1;
        submit.pWaitSemaphoreInfos = &wait;
        std::lock_guard lock(dev.queue_mutex());
        pending = vkQueueSubmit2(dev.queue(), 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS;
        return pending;
    }
    void open() {
        if (!pending) return;
        VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        signal.semaphore = sem;
        signal.value = 1;
        CHECK(vkSignalSemaphore(dev.device(), &signal) == VK_SUCCESS);
        pending = false;
    }
    ~QueueGate() {
        open();
        dev.wait_idle();
        if (sem) vkDestroySemaphore(dev.device(), sem, nullptr);
    }
};

bool until(auto predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!predicate() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    return predicate();
}
} // namespace

NXTEST(staged_draw_versions_fences_and_bounded_reuse) {
    auto live = [] {
        return std::array{vk_gauge_buffers().get(), vk_gauge_fences().get(), vk_gauge_semaphores().get(),
                          vk_gauge_command_pools().get(), vk_gauge_command_buffers().get(), vk_gauge_memory_allocs().get()};
    };
    const auto baseline = live();
    ShaderInfo vs, fs;
    quad_draw::position_shader(vs);
    quad_draw::solid_shader(fs);
    REQUIRE(reflect_spirv(vs.spirv.data(), vs.spirv.size(), vs.refl));
    REQUIRE(reflect_spirv(fs.spirv.data(), fs.spirv.size(), fs.refl));
    nvnapp::App app;
    nvnapp::AppOpts opts;
    constexpr int side = 8, bytes = side * side * 4;
    opts.width = opts.height = side;
    opts.allow_external_memory_host = false;
    REQUIRE(app.init(opts));
    REQUIRE(!app.dev->features().external_memory_host);
    auto cmd = app.make_cmdbuf();
    auto scratch = app.make_texture_2d(NVN_FORMAT_RGBA8, side, side, 0, 1, false);
    auto a = app.make_texture_2d(NVN_FORMAT_RGBA8, side, side, 0, 1, false);
    auto b = app.make_texture_2d(NVN_FORMAT_RGBA8, side, side, 0, 1, false);
    constexpr float visible[][3] = {{-1,-1,.5}, {3,-1,.5}, {-1,3,.5}};
    constexpr float outside[][3] = {{4,-1,.5}, {8,-1,.5}, {4,3,.5}};
    const auto vb = app.make_buffer(sizeof visible, visible);
    const auto rb = app.make_buffer(2 * bytes + 8);
    NVNeventBuilder eb{};
    NVNevent event{};

    REQUIRE(cmd && scratch && a && b && vb.ptr && rb.ptr);
    auto& api = app.api;
    auto* c = cmd->obj.get();
    api.nvnEventBuilderSetDefaults(&eb);
    api.nvnEventBuilderSetStorage(&eb, app.pool_main->obj.get(), rb.ptr - app.pool_main->base());
    REQUIRE(api.nvnEventInitialize(&event, &eb));
    NVNprogram guest{};
    auto* program = new Program;
    program->stage[0] = &vs;
    program->stage[1] = &fs;
    program->linked = true;
    bind_guest(&guest, program);
    auto draw_to = [&](const NVNtexture* target) {
        api.nvnCommandBufferBeginRecording(c);
        const NVNtexture* prefix = scratch->obj.get();
        api.nvnCommandBufferSetRenderTargets(c, 1, &prefix, nullptr, nullptr, nullptr);
        api.nvnCommandBufferSetViewport(c, 0, 0, side, side);
        api.nvnCommandBufferSetScissor(c, 0, 0, side, side);
        constexpr float black[4] = {0,0,0,1};
        api.nvnCommandBufferClearColor(c, 0, black, 15);
        quad_draw::bind_quad_state(api, c, &guest, vb.address, vb.size);
        api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
        api.nvnCommandBufferSetRenderTargets(c, 1, &target, nullptr, nullptr, nullptr);
        api.nvnCommandBufferClearColor(c, 0, black, 15);
        api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
        return api.nvnCommandBufferEndRecording(c);
    };
    const auto first = draw_to(a->obj.get()), second = draw_to(b->obj.get());
    auto submit = [&](NVNcommandHandle h) { api.nvnQueueSubmitCommands(app.queue.get(), 1, &h); };
    submit(first);
    app.finish();
    REQUIRE(gpu::counters().staged_prefixes.load() >= 1);
    {
        QueueGate gate{*app.dev};
        REQUIRE(gate.close());
        auto pair = std::async(std::launch::async, [&] {
            submit(first);
            std::memcpy(vb.ptr, outside, sizeof outside);
            submit(second);
        });
        const bool captured = pair.wait_for(5s) == std::future_status::ready;
        CHECK(captured);
        CHECK(!gpu::serial_done(gpu::last_serial()));
        gate.open();
        pair.get();
    }
    // The GPU writes both images back to RAM. Observe the guest sync from a
    // different thread while the writer is held on the Vulkan queue.
    std::memset(rb.ptr, 0x5a, rb.size);
    api.nvnCommandBufferBeginRecording(c);
    NVNcopyRegion area{0,0,0,side,side,1};
    api.nvnCommandBufferCopyTextureToBuffer(c, a->obj.get(), nullptr, &area, rb.address + 4, NVN_COPY_FLAGS_NONE);
    api.nvnCommandBufferCopyTextureToBuffer(c, b->obj.get(), nullptr, &area, rb.address + 4 + bytes, NVN_COPY_FLAGS_NONE);
    api.nvnCommandBufferSignalEvent(c, &event, NVN_EVENT_SIGNAL_MODE_WRITE, NVN_EVENT_SIGNAL_LOCATION_BOTTOM, 0, 17);
    api.nvnCommandBufferFenceSync(c, app.sync.get(), NVN_SYNC_CONDITION_ALL_GPU_COMMANDS_COMPLETE, 0);
    const auto readback = api.nvnCommandBufferEndRecording(c);
    {
        QueueGate gate{*app.dev};
        REQUIRE(gate.close());
        auto writer = std::async(std::launch::async, [&] { submit(readback); });
        CHECK(until([&] { return host_of<Sync>(app.sync.get())->armed.load(); }));
        CHECK(api.nvnSyncWait(app.sync.get(), 0) == NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED);
        CHECK(rb.ptr[4] == 0x5a && api.nvnEventGetValue(&event) == 0x5a5a5a5au);
        gate.open();
        CHECK(until([&] { return api.nvnEventGetValue(&event) == 17; }));
        const auto* pixels = reinterpret_cast<const uint32_t*>(rb.ptr + 4);
        CHECK(std::all_of(pixels, pixels + side * side, [](auto p) { return p == 0xffffffffu; }));
        CHECK(std::all_of(pixels + side * side, pixels + 2 * side * side, [](auto p) { return p == 0xff000000u; }));
        CHECK(rb.ptr[4 + 2 * bytes] == 0x5a);
        CHECK(api.nvnSyncWait(app.sync.get(), 5000000000ull) != NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED);
        writer.get();
    }
    {
        QueueGate gate{*app.dev};
        REQUIRE(gate.close());
        const auto waits = gpu::counters().staged_budget_waits.load();
        auto burst = std::async(std::launch::async, [&] {
            for (int i = 0; i < 5; ++i) submit(second);
        });
        CHECK(until([&] { return gpu::counters().staged_budget_waits.load() > waits; }));
        CHECK(burst.wait_for(0s) != std::future_status::ready);
        gate.open();
        burst.get();
    }
    app.finish();
    const auto buffers = vk_gauge_buffers().get();
    for (int i = 0; i < 160; ++i) submit(second); // wraps the submission slots twice
    app.finish();
    CHECK_EQ(vk_gauge_buffers().get(), buffers);
    {
        QueueGate gate{*app.dev};
        REQUIRE(gate.close());
        auto pending = std::async(std::launch::async, [&] { submit(second); submit(first); });
        const bool recorded = pending.wait_for(5s) == std::future_status::ready;
        CHECK(recorded);
        if (!recorded) gate.open();
        pending.get();
        CHECK(!gpu::serial_done(gpu::last_serial()));
        auto registered = [] {
            const auto gauges = gauge_read_all();
            return std::any_of(gauges.begin(), gauges.end(), [](const auto& v) { return v.first == "nvn.cnt.submits"; });
        };
        CHECK(registered());
        auto teardown = std::async(std::launch::async, [] { nxrt::nvn::shutdown_backend(); });
        // Shutdown unregisters its counters before draining its render jobs.
        // Keep the gate closed until teardown has started with both draws pending.
        CHECK(until([&] { return !registered(); }));
        CHECK(teardown.wait_for(0s) != std::future_status::ready);
        gate.open();
        teardown.get();
    }
    const auto val = app.validation();
    std::printf("    %s, validation %s, %llu errors\n", app.dev->properties().deviceName,
                app.dev->validation_enabled() ? "on" : "off", static_cast<unsigned long long>(val.errors));
    CHECK_EQ(val.errors, 0ull);
    for (auto h : {first, second, readback}) api.nvnDeviceFinalizeCommandHandle(app.device.get(), h);
    api.nvnCommandBufferFinalize(c);
    api.nvnEventFinalize(&event);
    for (auto* t : {scratch.get(), a.get(), b.get()}) api.nvnTextureFinalize(t->obj.get());
    unbind_guest(&guest);
    app.shutdown();
    CHECK(live() == baseline);
}
