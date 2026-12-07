// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/game.h"
#include "nxrt/kernel.h"
#include "nxrt/nxmodule.h"
#include "nxrt/services.h"
#include "nxrt/services_api.h"
#include "nxrt/switch2_graphics.h"

#include <algorithm>
#include <array>
#include <cstdio>

namespace {
constexpr auto open_display = "_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE";
constexpr auto vsync_event = "_ZN2nn2vi20GetDisplayVsyncEventEPNS_2os15SystemEventTypeEPNS0_7DisplayE";
constexpr auto attach_handle = "_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE";
constexpr auto resolution = "_ZN2nn2vi31QueryDisplayBufferMaxResolutionEPNS0_19BufferMaxResolutionEPKNS0_7DisplayE";
constexpr uint64_t sdk_base = 0x7200000000;
void original_open(Ctx* c) { c->x[0] = 1; }
void attach(Ctx* c) {
    if (c->x[2] == 1 && c->x[3] == 1) *reinterpret_cast<uint32_t*>(c->x[0]) = c->x[1];
    c->x[30] = c->fn = 0;
}
bool metadata_received;
void luminance(bool extended, unsigned min_nits, unsigned max_nits) {
    metadata_received = extended && min_nits == 5 && max_nits == 900;
}
uint64_t call(Ctx& ctx, const char* symbol, uint64_t x0 = 0, uint64_t x1 = 0, uint64_t x2 = 0) {
    ctx.x[0] = x0;
    ctx.x[1] = x1;
    ctx.x[2] = x2;
    nxrt::dispatch_call(&ctx, nxrt::hle_address(symbol));
    return ctx.x[0];
}
}

int main() {
    using namespace nxrt;
    const DynSym imports[] = {{open_display, 0, 0}};
    const NxModule main_module{"main", 0, sdk_base - 0x1000, sdk_base, nullptr, 0, imports, 1};
    const FnEntry fns[] = {{sdk_base, original_open}, {sdk_base + 4, attach}};
    const DynSym exports[] = {{open_display, sdk_base, 1}, {attach_handle, sdk_base + 4, 1}};
    const NxModule sdk{"sdk", 1, sdk_base, sdk_base + 8, fns, 2, exports, 2};
    if (!NXRT_REGISTER_NXMODULE(nullptr, main_module).ok() || !NXRT_REGISTER_NXMODULE(nullptr, sdk).ok()) return 1;
    if (import_resolve(NX_IMPORT_ID(0, 0)) != sdk_base) return 1;
    game::Info info{};
    info.platform = game::Platform::Switch2;
    game::set_current(&info);
    install_switch2_graphics_hle(luminance);

    Ctx ctx{};
    uint64_t display = 0, layer = 0, window = 0;
    ctx.x[0] = reinterpret_cast<uint64_t>(&display);
    host_import(&ctx, NX_IMPORT_ID(0, 0));
    if (ctx.x[0] || !display) return 1;
    ctx.x[0] = reinterpret_cast<uint64_t>(&display);
    dispatch_call(&ctx, sdk_base);
    if (ctx.x[0] || !display) return 1;
    if (call(ctx, "_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE", reinterpret_cast<uint64_t>(&layer), display) || !layer) return 1;
    if (call(ctx, "_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE", reinterpret_cast<uint64_t>(&window), layer) || !window) return 1;
    if (call(ctx, "_ZN2nn10streamplay21GetNativeWindowHandleENS0_7GuestIdE") != window) return 1;
    call(ctx, "_ZN2nn2vi52SetLayerNextHdrExtendedContentLuminanceRangeMetadataEPNS0_5LayerEtt", layer, 5, 900);
    if (!metadata_received) return 1;

    config_set("vi", "buffer_max_resolution", "-1");
    uint32_t mode = 0;
    for (bool docked : {false, true}) {
        services::amctl::set_docked(docked);
        if (call(ctx, resolution, reinterpret_cast<uint64_t>(&mode), display) || mode != (docked ? 3u : 1u)) return 1;
    }
    std::array<uint8_t, 65> memory_info;
    memory_info.fill(0xff);
    call(ctx, "_ZN2nv21GetGraphicsMemoryInfoEPNS_10MemoryInfoE", reinterpret_cast<uint64_t>(memory_info.data()));
    if (!std::all_of(memory_info.begin(), memory_info.end() - 1, [](uint8_t byte) { return byte == 0; }) || memory_info.back() != 0xff) return 1;

    uint32_t handle = 0;
    ctx.x[30] = 0x40;
    ctx.fn = 0x80;
    if (call(ctx, vsync_event, 0, display) != 0x272) return 1;
    const auto result = call(ctx, vsync_event, reinterpret_cast<uint64_t>(&handle), display);
    int32_t index = -1;
    const bool vsync = !result && ctx.x[30] == 0x40 && ctx.fn == 0x80 && handle &&
        kernel::wait_synchronization(&handle, 1, 1'000'000'000, &index) == kernel::kOk && index == 0;
    kernel::handle_close(handle);
    services::reset_all();
    if (!vsync) return 1;
    std::puts("Switch 2 display imports and SDK addresses share a host layer, resolution, HDR metadata and a waitable vsync event.");
}
