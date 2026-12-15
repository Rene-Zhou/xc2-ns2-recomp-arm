// SPDX-License-Identifier: GPL-3.0-or-later
#include "staged_gate.h"
#include "nvn_gpu_internal.h"
#include "nvn_movie.h"
#include "nxrt/memory.h"
#include "nxrt/gauge.h"
#include <future>

NXTEST_GROUP(gfx_nvn_retirement)

namespace {
using namespace nxrt;
using namespace nxrt::nvn::be;
using namespace std::chrono_literals;
using staged_test::until;

enum class Observe { Fence, Query, Event, Acquire, Shutdown };

void exercise(Observe observe) {
    nvnapp::App app;
    nvnapp::AppOpts opts;
    opts.allow_external_memory_host = false;
    opts.window_textures = 1;
    REQUIRE(app.init(opts));
    REQUIRE(app.dev->validation_enabled());
    auto& api = app.api;
    auto cmd = app.make_cmdbuf();
    REQUIRE(cmd);
    auto* c = cmd->obj.get();

    constexpr uint64_t stride = 4ull << 20, size = 2 * stride;
    REQUIRE(mem::heap_create(size));
    REQUIRE(mem::heap_commit(0, size));
    const uint64_t alias = mem::heap_alias(0, size);
    REQUIRE(alias);
    const auto base = mem::kHeapBase;
    auto* words = reinterpret_cast<uint32_t*>(alias + stride - 32);
    auto& stamp = *reinterpret_cast<uint64_t*>(alias + 8);
    NVNmemoryPool pool{};
    NVNmemoryPoolBuilder builder{};
    api.nvnMemoryPoolBuilderSetDefaults(&builder);
    api.nvnMemoryPoolBuilderSetDevice(&builder, app.device.get());
    api.nvnMemoryPoolBuilderSetStorage(&builder, reinterpret_cast<void*>(base), size);
    api.nvnMemoryPoolBuilderSetFlags(&builder, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    REQUIRE(api.nvnMemoryPoolInitialize(&pool, &builder));
    NVNevent event{};
    NVNeventBuilder eb{};
    api.nvnEventBuilderSetDefaults(&eb);
    api.nvnEventBuilderSetStorage(&eb, &pool, 32);
    REQUIRE(api.nvnEventInitialize(&event, &eb));

    // Record the report below the payload in virtual memory. Publishing a
    // sorted memcpy of all readbacks would expose the report too early.
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferClearBuffer(c, base + stride - 32, 16, 0x11223344u);
    api.nvnCommandBufferClearBuffer(c, base + stride - 24, 4, 0x55667788u);
    api.nvnCommandBufferReportValue(c, 17, base);
    api.nvnCommandBufferSignalEvent(c, &event, NVN_EVENT_SIGNAL_MODE_WRITE, NVN_EVENT_SIGNAL_LOCATION_BOTTOM, 0, 23);
    api.nvnCommandBufferFenceSync(c, app.sync.get(), NVN_SYNC_CONDITION_ALL_GPU_COMMANDS_COMPLETE, 0);
    const auto writer = api.nvnCommandBufferEndRecording(c);

    // A nested inline scissor is safe to capture before the writer retires.
    // Drop its guest handle after capture, then check the actual GPU clear.
    auto target = app.make_texture_2d(NVN_FORMAT_RGBA8, 8, 4, 0, 1, false);
    auto pixels = app.make_buffer(8 * 4 * 4);
    REQUIRE(target && pixels.ptr);
    const auto* color = target->obj.get();
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferSetRenderTargets(c, 1, &color, nullptr, nullptr, nullptr);
    api.nvnCommandBufferSetViewport(c, 0, 0, 8, 4);
    api.nvnCommandBufferSetScissor(c, 0, 0, 8, 4);
    const float red[4] = {1,0,0,1}, green[4] = {0,1,0,1};
    api.nvnCommandBufferClearColor(c, 0, red, 15);
    app.end_and_submit(*cmd);
    app.finish();
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferSetScissor(c, 0, 0, 4, 4);
    const auto child = api.nvnCommandBufferEndRecording(c);
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferCallCommands(c, 1, &child);
    const auto state = api.nvnCommandBufferEndRecording(c);

    {
        staged_test::QueueGate gate{*app.dev};
        REQUIRE(gate.close());
        auto submit = [&](auto handle) { api.nvnQueueSubmitCommands(app.queue.get(), 1, &handle); };
        auto write = std::async(std::launch::async, [&] { submit(writer); });
        const bool captured = write.wait_for(500ms) == std::future_status::ready;
        CHECK(captured);
        if (!captured) gate.open();
        write.get();
        const auto writer_serial = gpu::last_serial();
        auto prepare = std::async(std::launch::async, [&] { submit(state); });
        const bool ahead = prepare.wait_for(500ms) == std::future_status::ready;
        CHECK(ahead);
        if (!ahead) gate.open();
        prepare.get();
        api.nvnDeviceFinalizeCommandHandle(app.device.get(), child);
        CHECK(!gpu::serial_done(writer_serial));
        CHECK_EQ(std::atomic_ref<uint64_t>(stamp).load(), 0ull);
        CHECK_EQ(api.nvnEventGetValue(&event), 0u);

        std::future<void> observer;
        if (observe == Observe::Acquire) {
            api.nvnQueuePresentTexture(app.queue.get(), app.window.get(), 0);
            observer = std::async(std::launch::async, [&] {
                int slot = -1;
                CHECK_EQ(api.nvnWindowAcquireTexture(app.window.get(), nullptr, &slot), NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS);
                CHECK_EQ(slot, 0);
            });
        }
        if (observe == Observe::Shutdown) {
            observer = std::async(std::launch::async, [] { nvn::shutdown_backend(); });
            CHECK(until([] {
                for (const auto& item : gauge_read_all()) if (item.first == "nvn.cnt.submits") return false;
                return true;
            }));
        }
        if (observer.valid()) CHECK(observer.wait_for(20ms) == std::future_status::timeout);
        gate.open();
        if (observer.valid()) observer.get();
        else if (observe == Observe::Fence) {
            CHECK(until([&] { return api.nvnSyncWait(app.sync.get(), 0) != NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED; }));
        } else if (observe == Observe::Query) {
            CHECK(until([&] { return std::atomic_ref<uint64_t>(stamp).load(std::memory_order_acquire) != 0; }));
            CHECK_EQ(*reinterpret_cast<uint64_t*>(alias), 17ull);
        } else {
            CHECK(until([&] { return api.nvnEventGetValue(&event) == 23; }));
        }
        CHECK_EQ(words[0], 0x11223344u);
        CHECK_EQ(words[1], 0x11223344u);
        CHECK_EQ(words[2], 0x55667788u);
        CHECK_EQ(words[3], 0x11223344u);
    }
    if (observe != Observe::Shutdown) {
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferClearColor(c, 0, green, 15);
        NVNcopyRegion area{0,0,0,8,4,1};
        api.nvnCommandBufferCopyTextureToBuffer(c, color, nullptr, &area, pixels.address, NVN_COPY_FLAGS_NONE);
        app.end_and_submit(*cmd);
        app.finish();
        for (int i = 0; i < 32; ++i)
            CHECK_EQ(reinterpret_cast<const uint32_t*>(pixels.ptr)[i], i % 8 < 4 ? 0xff00ff00u : 0xff0000ffu);
    }
    api.nvnDeviceFinalizeCommandHandle(app.device.get(), writer);
    api.nvnDeviceFinalizeCommandHandle(app.device.get(), state);
    api.nvnCommandBufferFinalize(c);
    api.nvnEventFinalize(&event);
    api.nvnMemoryPoolFinalize(&pool);
    api.nvnTextureFinalize(target->obj.get());
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
    mem::shutdown();
}

enum class CopyCase { Independent, Overlap, QueuedPresent, ChangedByPresent, DuringCapture, Uniform, DefaultPreparation, NoReserve };
uint32_t* present_input = nullptr;
void rewrite_present_input() { std::fill_n(present_input, 4, 0x33333333u); }

void copy_during_retirement(CopyCase mode) {
    const bool drop = mode == CopyCase::DuringCapture;
    const bool overlap = mode == CopyCase::Overlap;
    const bool prepare = mode != CopyCase::DefaultPreparation;
    const bool reserve = mode != CopyCase::NoReserve;
    const bool queued_present = mode == CopyCase::QueuedPresent || mode == CopyCase::ChangedByPresent;
    nvnapp::App app;
    nvnapp::AppOpts opts;
    opts.allow_external_memory_host = false;
    REQUIRE(app.init(opts));
    REQUIRE(app.dev->validation_enabled());
    auto& api = app.api;
    auto cmd = app.make_cmdbuf();
    // App initialization registered the large primary pool. No draw or buffer
    // resolution is needed to start allocating its first shadow chunk.
    if (reserve) REQUIRE(until([] { return gpu::ready_shadow_chunks_for_test() > 0; }));
    const auto taken = gpu::counters().prefetched_chunks.load();
    auto result = app.make_buffer(16);
    REQUIRE(cmd && result.ptr);
    auto* c = cmd->obj.get();
    constexpr uint64_t address = mem::kRemoteBase, bytes = 65536;
    REQUIRE(mem::reserve_fixed(address, bytes, "staged copy input"));
    REQUIRE(mem::commit(address, bytes));
    auto* src = reinterpret_cast<uint32_t*>(address);
    std::fill_n(src, 4, 0x11111111u);
    NVNmemoryPool pool{};
    NVNmemoryPoolBuilder builder{};
    api.nvnMemoryPoolBuilderSetDefaults(&builder);
    api.nvnMemoryPoolBuilderSetDevice(&builder, app.device.get());
    api.nvnMemoryPoolBuilderSetStorage(&builder, src, bytes);
    api.nvnMemoryPoolBuilderSetFlags(&builder, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    REQUIRE(api.nvnMemoryPoolInitialize(&pool, &builder));
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferClearBuffer(c, overlap ? address + 8 : result.address, 4, 0xabcdef01u);
    const auto writer = api.nvnCommandBufferEndRecording(c);
    api.nvnCommandBufferBeginRecording(c);
    // The copy lies inside the uniform. Preparation should merge both into
    // one 112-byte range including the descriptor's 64-byte tail.
    if (mode == CopyCase::Uniform)
        api.nvnCommandBufferBindUniformBuffer(c, NVN_SHADER_STAGE_FRAGMENT, 0, address, 48);
    api.nvnCommandBufferCopyBufferToBuffer(c, address, result.address, 16, NVN_COPY_FLAGS_NONE);
    const auto copy = api.nvnCommandBufferEndRecording(c);

    {
        staged_test::QueueGate gate{*app.dev};
        REQUIRE(gate.close());
        auto write = std::async(std::launch::async, [&]{ api.nvnQueueSubmitCommands(app.queue.get(), 1, &writer); });
        bool captured = write.wait_for(1s) == std::future_status::ready;
        CHECK(captured);
        if (!captured) gate.open();
        write.get();
        const auto old_tick = present_movie_tick.load();
        if (drop) {
            present_input = src;
            present_movie_tick.store(rewrite_present_input);
            gpu::after_capture_for_test = [&] { api.nvnQueuePresentTexture(app.queue.get(), app.window.get(), 0); };
        }
        if (queued_present) {
            present_input = src;
            if (mode == CopyCase::ChangedByPresent) present_movie_tick.store(rewrite_present_input);
            api.nvnQueuePresentTexture(app.queue.get(), app.window.get(), 0);
        }
        auto& ctr = gpu::counters();
        const auto discarded = ctr.discarded_input_bytes.load();
        const auto before = ctr.prepared_input_bytes.load();
        const auto used = ctr.reused_input_bytes.load();
        const auto serial = gpu::last_serial();
        auto copy_submit = std::async(std::launch::async, [&]{ api.nvnQueueSubmitCommands(app.queue.get(), 1, &copy); });
        // Serial assignment follows capture, including its disjointness check.
        CHECK(until([&]{ return gpu::last_serial() > serial; }));
        const auto expected = mode == CopyCase::Uniform ? 112u : 16u;
        CHECK_EQ(ctr.prepared_input_bytes.load() - before, !prepare || drop || overlap ? 0u : expected);
        CHECK_EQ(ctr.discarded_input_bytes.load() - discarded, drop ? 16u : 0u);
        if (mode == CopyCase::Independent) std::fill_n(src, 4, 0x22222222u);
        gate.open();
        copy_submit.get();
        gpu::after_capture_for_test = {};
        app.finish();
        CHECK_EQ(ctr.prefetched_chunks.load() > taken, reserve);
        if (!reserve) CHECK_EQ(gpu::ready_shadow_chunks_for_test(), 0u);
        CHECK_EQ(ctr.reused_input_bytes.load() - used, !prepare || drop || overlap || mode == CopyCase::ChangedByPresent ? 0u : 16u);
        present_movie_tick.store(old_tick);
        present_input = nullptr;
        for (int i = 0; i < 4; ++i) {
            const uint32_t value = drop || mode == CopyCase::ChangedByPresent ? 0x33333333u : 0x11111111u;
            CHECK_EQ(reinterpret_cast<uint32_t*>(result.ptr)[i], overlap && i == 2 ? 0xabcdef01u : value);
        }
    }
    api.nvnDeviceFinalizeCommandHandle(app.device.get(), writer);
    api.nvnDeviceFinalizeCommandHandle(app.device.get(), copy);
    api.nvnCommandBufferFinalize(c);
    api.nvnMemoryPoolFinalize(&pool);
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
    REQUIRE(mem::release_fixed(address));
}
} // namespace

NXTEST(fence) { exercise(Observe::Fence); }
NXTEST(query) { exercise(Observe::Query); }
NXTEST(event) { exercise(Observe::Event); }
NXTEST(acquire) { exercise(Observe::Acquire); }
NXTEST(shutdown) { exercise(Observe::Shutdown); }

NXTEST(default_preparation) { copy_during_retirement(CopyCase::DefaultPreparation); }
NXTEST(no_reserve) { copy_during_retirement(CopyCase::NoReserve); }
NXTEST(input) { copy_during_retirement(CopyCase::Independent); }
NXTEST(overlap) { copy_during_retirement(CopyCase::Overlap); }
NXTEST(queued_present) { copy_during_retirement(CopyCase::QueuedPresent); }
NXTEST(changed_by_present) { copy_during_retirement(CopyCase::ChangedByPresent); }
NXTEST(during_capture) { copy_during_retirement(CopyCase::DuringCapture); }
NXTEST(uniform) { copy_during_retirement(CopyCase::Uniform); }
