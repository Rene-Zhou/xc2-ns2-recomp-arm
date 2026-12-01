// SPDX-License-Identifier: GPL-3.0-or-later
// Switch 2 platform pieces that replace guest SDK code (game::Platform::Switch2 only).
//
// Graphics boot: on Switch 2, nv::InitializeGraphics(void*, size_t) runs nn::gs::sdk::BootGraphicsSystem, which always takes the
// remote-memory path (CanBootWithRemoteMemory returns 1): nn::gsv (the GraphicsSupervisor TIPC session), nn::nvsrv and
// nn::gpu::sdk boot the console GPU driver. nxrt implements NVN on the host (nvnBootstrapLoader), so no driver is needed: the
// boot calls answer on the host and return, and the guest's graphics allocator registration still runs as game code.
#include <atomic>
#include <cstdint>
#include <cstring>

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/game.h"
#include "nxrt/log.h"
#include "nxrt/module.h"
#include "nxrt/services_api.h"
#include "nxrt/nxmodule.h"
#include "nxrt/switch2_graphics.h"

namespace nxrt {

namespace {

LayerLuminanceCallback g_layer_luminance;

// nn::gs::sdk::CheckGraphicsSystemInitialized starts "adrp x8, flag@page; add x8, x8, flag@pageoff; ldapr w8, [x8]; cmp w8, #1" and
// aborts unless BootGraphicsSystem stored 1 there. The flag address is decoded from those two instructions (no per-build constant).
uint64_t graphics_initialized_flag() {
    const uint64_t f = module_find_symbol("_ZN2nn2gs3sdk30CheckGraphicsSystemInitializedEPKcm");
    if (!f) return 0;
    const uint32_t adrp = *reinterpret_cast<const uint32_t*>(f), add = *reinterpret_cast<const uint32_t*>(f + 4);
    if ((adrp & 0x9f000000u) != 0x90000000u || (add & 0xffc00000u) != 0x91000000u) return 0;
    int64_t imm = static_cast<int64_t>(((adrp >> 29) & 3u) | (((adrp >> 5) & 0x7ffffu) << 2));
    if (imm & (1ll << 20)) imm -= 1ll << 21;
    return (f & ~0xfffull) + static_cast<uint64_t>(imm << 12) + ((add >> 10) & 0xfffu);
}

// nv::InitCheck (called by nn::streamplay and other sdk code) aborts unless the driver pointer that nv::InitializeGraphics stores is non-null:
// "adrp x8, ptr@page; ldr x8, [x8, #ptr@pageoff]; cbz x8, abort". The pointer's address is decoded from the first such pair in the function.
uint64_t nv_driver_pointer() {
    const uint64_t f = module_find_symbol("_ZN2nv9InitCheckEv");
    if (!f) return 0;
    for (int i = 0; i < 24; ++i) {
        const uint32_t adrp = *reinterpret_cast<const uint32_t*>(f + 4 * i), ldr = *reinterpret_cast<const uint32_t*>(f + 4 * i + 4);
        const uint32_t cbz = *reinterpret_cast<const uint32_t*>(f + 4 * i + 8);
        if ((adrp & 0x9f000000u) != 0x90000000u || (ldr & 0xffc00000u) != 0xf9400000u || (cbz & 0xff000000u) != 0xb4000000u) continue;
        int64_t imm = static_cast<int64_t>(((adrp >> 29) & 3u) | (((adrp >> 5) & 0x7ffffu) << 2));
        if (imm & (1ll << 20)) imm -= 1ll << 21;
        return ((f + 4 * i) & ~0xfffull) + static_cast<uint64_t>(imm << 12) + (((ldr >> 10) & 0xfffu) << 3);
    }
    return 0;
}
alignas(64) uint8_t g_nv_driver[0x1000];   // stand-in driver object: nothing reads it so far, InitCheck only tests for null

void initialize_graphics(::Ctx* c) {
    const uint64_t flag = graphics_initialized_flag();
    if (flag) reinterpret_cast<volatile uint32_t*>(flag)[0] = 1;
    const uint64_t drv = nv_driver_pointer();
    if (drv && !*reinterpret_cast<uint64_t*>(drv)) *reinterpret_cast<uint64_t*>(drv) = reinterpret_cast<uint64_t>(g_nv_driver);
    NXLOG_I("switch2", "nv driver pointer at %llx set to a host stand-in", static_cast<unsigned long long>(drv));
    NXLOG_I("switch2", "nv::InitializeGraphics(%llx, %llx): GPU driver boot skipped (NVN runs on the host); gs initialized flag at %llx",
            static_cast<unsigned long long>(c->x[0]), static_cast<unsigned long long>(c->x[1]), static_cast<unsigned long long>(flag));
}

// nv::GetGraphicsMemoryInfo(nv::MemoryInfo*) asks nn::nvsrv (the skipped driver) for GPU memory usage. The SDK itself answers a
// zeroed 0x40-byte MemoryInfo while no driver is up; do the same (Mario Kart World polls it on a worker thread).
void nv_get_graphics_memory_info(::Ctx* c) {
    if (c->x[0]) std::memset(reinterpret_cast<void*>(c->x[0]), 0, 0x40);
}

// nn::vi on Switch 2 runs over nn::vi2::sdk and the GraphicsSupervisor, which need the skipped GPU boot. The game only needs a display,
// a layer and a native window handle to give NVN; nxrt's NVN presents to its own window, so these answer on the host with stand-in
// objects (static, so they are valid guest addresses) and nn::Result 0.
alignas(16) uint8_t g_display[0x100], g_layer[0x100], g_native_window[0x100];
void vi_ok(::Ctx* c) { c->x[0] = 0; }
void vi_open_default_display(::Ctx* c) {
    if (c->x[0]) *reinterpret_cast<uint64_t*>(c->x[0]) = reinterpret_cast<uint64_t>(g_display);
    NXLOG_I("switch2", "nn::vi::OpenDefaultDisplay -> host display");
    c->x[0] = 0;
}
void vi_create_layer(::Ctx* c) {
    if (c->x[0]) *reinterpret_cast<uint64_t*>(c->x[0]) = reinterpret_cast<uint64_t>(g_layer);
    NXLOG_I("switch2", "nn::vi::CreateLayer -> host layer");
    c->x[0] = 0;
}
void vi_get_native_window(::Ctx* c) {
    if (c->x[0]) *reinterpret_cast<uint64_t*>(c->x[0]) = reinterpret_cast<uint64_t>(g_native_window);
    NXLOG_I("switch2", "nn::vi::GetNativeWindow -> host window handle");
    c->x[0] = 0;
}

// nn::vi::SetLayerNext{Extended,Standard}ContentLuminanceRangeMetadata(Layer*, uint16_t min, uint16_t max): what the game declares about its
// picture for an HDR TV (Pokopia: extended 0..400, standard 0..300 nits, from its graphics-system defaults, every time it makes the layer). The
// values go to the HDR extras ([hdr] mode = native uses them); nn::Result 0.
void vi_layer_extended_luminance(::Ctx* c) {
    if (g_layer_luminance) g_layer_luminance(true, static_cast<uint16_t>(c->x[1]), static_cast<uint16_t>(c->x[2]));
    c->x[0] = 0;
}
void vi_layer_standard_luminance(::Ctx* c) {
    if (g_layer_luminance) g_layer_luminance(false, static_cast<uint16_t>(c->x[1]), static_cast<uint16_t>(c->x[2]));
    c->x[0] = 0;
}

// nn::vi::GetDisplayVsyncEvent(SystemEventType*, Display*): the host display's 60 Hz vsync event (services/vi_nv.cpp), attached to the
// guest's event by the SDK's own nn::os::AttachReadableHandleToSystemEvent (managed handle, auto clear: each wait takes one vsync).
// Without it the event stays uninitialised and the first WaitSystemEvent aborts (Mario Kart World's frame pacing waits on it).
void vi_get_display_vsync_event(::Ctx* c) {
    const char* symbol = "_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE";
    uint64_t attach = nxmodule_find_export(symbol);
    if (!attach) attach = module_find_symbol(symbol);
    const uint64_t ev = c->x[0];
    const uint32_t h = ev && attach && fn_lookup(attach) ? services::viapi::display_vsync_handle() : 0;
    if (!h) {
        NXLOG_W("switch2", "nn::vi::GetDisplayVsyncEvent: no event (attach %llx)", static_cast<unsigned long long>(attach));
        c->x[0] = 0x272;   // vi OperationFailed (services/vi_nv.cpp kViOperationFailed)
        return;
    }
    const uint64_t lr = c->x[30], fn = c->fn;
    c->x[0] = ev;
    c->x[1] = h;
    c->x[2] = 1;   // the handle belongs to the event (DestroySystemEvent closes it)
    c->x[3] = 1;   // EventClearMode_AutoClear
    dispatch_call(c, attach);
    c->x[30] = lr;
    c->fn = fn;
    NXLOG_I("switch2", "nn::vi::GetDisplayVsyncEvent -> host 60 Hz vsync (handle %x)", h);
    c->x[0] = 0;
}

void streamplay_native_window(::Ctx* c) { c->x[0] = reinterpret_cast<uint64_t>(g_native_window); }

// nn::vi::QueryDisplayBufferMaxResolution(BufferMaxResolution*, const Display*): the largest buffer the display takes, 0 720p, 1 1080p, 2 1440p,
// 3 2160p. The SDK's own asks vi2 about its DefaultDisplay and answers 0x272 for the host's stand-in display, which Fortune's Weave (main
// 0x1818350) reads as 0, its lowest render config in every mode: DLSS from 640x360 to 1280x720. A Switch 2 dock gives 2160p (the game then
// renders 1280x720 into 2560x1440 at graphics scale 0), the handheld panel 1080p (nxnative-penis6 9d1a455e17). [vi] buffer_max_resolution
// (0-3) answers another value.
void vi_query_buffer_max_resolution(::Ctx* c) {
    static const int64_t forced = config_get_int("vi", "buffer_max_resolution", -1);
    const uint32_t v = forced >= 0 && forced <= 3 ? static_cast<uint32_t>(forced) : (services::amctl::docked() ? 3u : 1u);
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) NXLOG_I("switch2", "nn::vi::QueryDisplayBufferMaxResolution -> %u (%s)", v, v == 3 ? "2160p" : v == 2 ? "1440p" : v == 1 ? "1080p" : "720p");
    if (c->x[0]) *reinterpret_cast<uint32_t*>(c->x[0]) = v;
    c->x[0] = 0;
}

// nn::vi::QueryDisplayHdrStatus(bool* enabled, HdrOutputFormat*, uint16_t* peak, const Display*) for game::Info vi_hdr_status_sdr: HDR off,
// format 0, peak 400. This is what an SDR display gives: the vi2 client (sdk 0x5EA700) maps the server's raw format 1 to HdrOutputFormat 0
// and 2 to 1, and DefaultDisplay::QueryHdrStatus (sdk 0x5DD610) sets enabled = (format == 1); Eden-NS2's GetHdrStatus answers raw 1. Without
// this the SDK path read the cache fields of a stand-in display (format 1, HDR off). Fortune's Weave (main 0x180D220 and its brightness
// update at main 0x826C04) takes its nits from the paper white when the format is 1, but asks for the paper white only with HDR on, so
// they came out 0 (main+0x21A75C0..CC): NaN in its push constants (+0x40), a NaN bloom threshold and a black picture. With format 0 it
// keeps its 300-nit SDR base (225/300/400/300), as under Eden; the peak is stored but not read then.
void vi_query_hdr_status_sdr(::Ctx* c) {
    if (c->x[0]) *reinterpret_cast<uint8_t*>(c->x[0]) = 0;
    if (c->x[1]) *reinterpret_cast<uint32_t*>(c->x[1]) = 0;
    if (c->x[2]) *reinterpret_cast<uint16_t*>(c->x[2]) = 400;
    c->x[0] = 0;
}

void register_graphics_symbol(const char* name, HleFn fn) {
    hle_register(name, fn);
    module_override_symbol(name);
#ifndef _WIN32
    // Imports resolve by name; calls through the SDK's own function pointers use its guest address.
    if (auto addr = nxmodule_find_export(name)) fn_register(addr, fn);
#endif
}

}  // namespace

void install_switch2_graphics_hle(LayerLuminanceCallback layer_luminance) {
    if (game::info().platform != game::Platform::Switch2) return;
    g_layer_luminance = layer_luminance;
    struct { const char* name; HleFn fn; } const items[] = {
        {"_ZN2nv18InitializeGraphicsEPvm", initialize_graphics},
        {"_ZN2nv18InitializeGraphicsEv", initialize_graphics},
        {"_ZN2nv26InitializeGraphicsDevtoolsEPvm", initialize_graphics},
        {"_ZN2nv21GetGraphicsMemoryInfoEPNS_10MemoryInfoE", nv_get_graphics_memory_info},
        // nn::streamplay (GameShare): the guest displays go through nn::vi2::sdk and the GPU driver. Nobody streams to a guest here, so
        // creating them succeeds without doing anything and a guest's window handle is the host one.
        {"_ZN2nn10streamplay24CreateIndividualDisplaysEi", vi_ok},
        {"_ZN2nn10streamplay21GetNativeWindowHandleENS0_7GuestIdE", streamplay_native_window},
        {"_ZN2nn2vi10InitializeEv", vi_ok},
        {"_ZN2nn2vi8FinalizeEv", vi_ok},
        {"_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE", vi_open_default_display},
        {"_ZN2nn2vi12CloseDisplayEPNS0_7DisplayE", vi_ok},
        {"_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE", vi_create_layer},
        {"_ZN2nn2vi12DestroyLayerEPNS0_5LayerE", vi_ok},
        {"_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE", vi_get_native_window},
        {"_ZN2nn2vi23SetDisplayVrrCapabilityEPNS0_7DisplayEb", vi_ok},
        // xc2: the SDK 3.5 vi::Layer object is opaque to the host stand-in; the scaling mode only sizes the display.
        {"_ZN2nn2vi19SetLayerScalingModeEPNS0_5LayerENS0_11ScalingModeE", vi_ok},
        {"_ZN2nn2vi31QueryDisplayBufferMaxResolutionEPNS0_19BufferMaxResolutionEPKNS0_7DisplayE", vi_query_buffer_max_resolution},
        {"_ZN2nn2vi20GetDisplayVsyncEventEPNS_2os15SystemEventTypeEPNS0_7DisplayE", vi_get_display_vsync_event},
        {"_ZN2nn2vi52SetLayerNextHdrExtendedContentLuminanceRangeMetadataEPNS0_5LayerEtt", vi_layer_extended_luminance},
        {"_ZN2nn2vi52SetLayerNextHdrStandardContentLuminanceRangeMetadataEPNS0_5LayerEtt", vi_layer_standard_luminance},
        // Fortune's Weave: the gamut half of the same HDR metadata; the SDK's own one reaches the skipped GPU driver through nvnBootstrapLoader
        {"_ZN2nn2vi35SetLayerNextHdrContentGamutMetadataEPNS0_5LayerENS0_15HdrContentGamutE", vi_ok},
    };
    for (const auto& it : items) register_graphics_symbol(it.name, it.fn);
    if (game::info().vi_hdr_status_sdr) {
        const char* sym = "_ZN2nn2vi21QueryDisplayHdrStatusEPbPNS0_15HdrOutputFormatEPtPKNS0_7DisplayE";
        register_graphics_symbol(sym, vi_query_hdr_status_sdr);
    }
    NXLOG_I("switch2", "Switch 2 platform: graphics system boot answered on the host");
}

}  // namespace nxrt
