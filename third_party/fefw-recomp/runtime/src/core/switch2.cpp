// SPDX-License-Identifier: GPL-3.0-or-later
// Switch 2 platform pieces that replace guest SDK code (game::Platform::Switch2 only).
#include <cstdint>

#include "nxrt/abi.h"
#include "nxrt/dispatch.h"
#include "nxrt/extras.h"
#include "nxrt/game.h"
#include "nxrt/log.h"
#include "nxrt/module.h"
#include "nxrt/nxmodule.h"
#include "nxrt/movie_vdec.h"
#include "nxrt/video_codec.h"
#include "nxrt/switch2_graphics.h"

namespace nxrt {

namespace {

#ifdef _WIN32
// nn::movie (Switch 2's multimedia library) decodes through nn::codec video decoders, which need the GraphicsSupervisor and the NVDEC of
// the skipped GPU boot. With [media] video_decoder = host (src/media/video_codec.cpp) they answer on the host and the SDK's own
// nn::movie::Initialize runs. With it off, nn::movie::Initialize reports failure (a non-zero nn::Result) and the library is never used:
// Mario Kart World's ad-board movie player checks it and leaves the movie out.
void movie_initialize_unavailable(::Ctx* c) {
    static bool logged = false;
    if (!logged) {
        logged = true;
        NXLOG_I("switch2", "nn::movie::Initialize -> unavailable (no host video decoder): movies are left out");
    }
    c->x[0] = 0x1a4cb;   // stand-in non-zero nn::Result
}

// The same without a host decoder, for a game whose movie player requires nn::movie::Initialize (which only allocates a TLS slot on the
// console, so it is left to the SDK): game::Info movie_fail_at_open. nn::movie::MediaExtractor::SetUriMedia(const char* uri, int) fails, so
// the movie does not open and the game moves on as after a skip (Fortune's Weave: the player returns 0xF from main 0x19070E0 and the
// cutscene goes on). Failing later, at the video decoder, leaves the game waiting for frames that never come.
void movie_open_unavailable(::Ctx* c) {
    const char* uri = reinterpret_cast<const char*>(static_cast<uintptr_t>(c->x[1]));
    NXLOG_I("switch2", "nn::movie::MediaExtractor::SetUriMedia(%s) -> unavailable (no host video decoder): the movie is skipped", uri ? uri : "?");
    c->x[0] = 0x1a4cb;   // stand-in non-zero nn::Result
}

#endif

// nn::nifm::HandleNetworkRequestErrorResult shows the network connection applet (library applet 0x0F) so the user can fix a failed
// network request. Library applets do not exist here and the SDK aborts when creating one fails, so the call answers as if the user
// backed out of the applet: a non-zero nn::Result (nifm, module 110), and the game carries on offline (Mario Kart World: Time Trials).
void nifm_handle_network_request_error(::Ctx* c) {
    NXLOG_I("switch2", "nn::nifm::HandleNetworkRequestErrorResult -> not resolved (no network applet): the game stays offline");
    c->x[0] = (3400u << 9) | 110u;   // stand-in nifm error result
}

void video_ok(::Ctx* c) { c->x[0] = 0; }

}  // namespace

void install_fiber_hle();   // fiber_hle.cpp: nn::os fibers on the host (Monolith job system)
namespace services {
void install_npad_hle();   // hid.cpp: nn::hid::detail::GetNpadStates on the host (NXRT_HID_NPAD_HLE=1)
}

void install_switch2_sdk_hle() {
    struct { const char* name; HleFn fn; } const items[] = {
        // nn::codec::video (hardware video decode) opens its IPC session through nn::gsv::GetUserSession(), the GraphicsSupervisor of the
        // skipped GPU boot, and locks a null session object. Mario Kart World only calls Initialize/Finalize (void) from its movie player.
        {"_ZN2nn5codec5video10InitializeEv", video_ok},
        {"_ZN2nn5codec5video8FinalizeEv", video_ok},
        {"_ZN2nn4nifm31HandleNetworkRequestErrorResultEv", nifm_handle_network_request_error},
        {"_ZN2nn4nifm17NetworkConnection31HandleNetworkRequestErrorResultEv", nifm_handle_network_request_error},
    };
    for (const auto& it : items) {
        hle_register(it.name, it.fn);
        module_override_symbol(it.name);
#ifndef _WIN32
        if (auto addr = nxmodule_find_export(it.name)) fn_register(addr, it.fn);
#endif
    }
}

#ifdef _WIN32
void install_switch2_hle() {
    if (game::info().platform != game::Platform::Switch2) return;
    install_switch2_graphics_hle(extras::hdr_note_layer_luminance);
    install_switch2_sdk_hle();
    if (!media::video_codec_enabled() && !media::movie_decoder_enabled()) {
        const bool at_open = game::info().movie_fail_at_open;
        const char* sym = at_open ? "_ZN2nn5movie14MediaExtractor11SetUriMediaEPKci" : "_ZN2nn5movie10InitializeEv";
        hle_register(sym, at_open ? movie_open_unavailable : movie_initialize_unavailable);
        module_override_symbol(sym);
    }
    install_fiber_hle();
    services::install_npad_hle();   // hid.cpp: nn::hid::detail::GetNpadStates on the host (NXRT_HID_NPAD_HLE=1, HANDOVER 86.18)
}

#endif

}  // namespace nxrt
