// SPDX-License-Identifier: GPL-3.0-or-later
#include "hid_shm.h"
#include "nxrt/dispatch.h"
#include "nxrt/input_source.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"
#include "nxrt/nxmodule.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>

namespace nxrt::services {
using namespace hidshm;
using hid::InputSnapshot;
using hid::NpadInput;
using mem::is_mapped;

// ---- nn::hid::detail::GetNpadStates answered on the host (NXRT_HID_NPAD_HLE=1) ---------------------------------------------
// The SDK's own reader copies the state out of the applet shared memory through a per-style pointer table. Hookshot (the NS2
// Ocarina of Time recomp, host/nn_hid.c) instead overrides these entry points and writes the state straight into the caller's
// buffer for every style. Doing the same here makes the guest's input independent of that table (HANDOVER 86.18).
static void npad_hle_states(Ctx* c) {
    const int want = static_cast<int>(c->x[2]);
    uint32_t id = 0;
    if (c->x[3] && is_mapped(c->x[3], 4)) std::memcpy(&id, reinterpret_cast<const void*>(c->x[3]), 4);
    InputSnapshot snap;
    if (auto src = nxrt::hid::input_source()) {
        src->poll(snap);
    } else {
        snap.npad[0].connected = true;
        snap.npad[0].style = hid::NpadStyle::FullKey;
        snap.npad[hid::kNpadSlotHandheld].connected = true;
        snap.npad[hid::kNpadSlotHandheld].style = hid::NpadStyle::Handheld;
    }
    NpadInput in{};
    for (uint32_t slot = 0; slot < hid::kNpadSlots; ++slot) {
        if (hid::npad_id_of_slot(slot) == id) in = snap.npad[slot];
    }
    static std::atomic<uint64_t> sampling{0};
    const int n = want > 0 ? want : 0;
    int written = 0;
    for (; written < n; ++written) {
        const uint64_t e = c->x[1] + static_cast<uint64_t>(written) * sizeof(NpadCommonState);
        if (!is_mapped(e, sizeof(NpadCommonState))) break;
        NpadCommonState s{};
        s.sampling = static_cast<uint64_t>(++sampling);
        s.buttons = in.buttons | stick_buttons(in.left, in.right);
        s.lx = std::clamp<int32_t>(in.left.x, -32767, 32767);
        s.ly = std::clamp<int32_t>(in.left.y, -32767, 32767);
        s.rx = std::clamp<int32_t>(in.right.x, -32767, 32767);
        s.ry = std::clamp<int32_t>(in.right.y, -32767, 32767);
        s.attributes = in.connected ? (kAttrConnected | kAttrWired) : 0u;
        std::memcpy(reinterpret_cast<void*>(e), &s, sizeof s);
    }
    if (c->x[0] && is_mapped(c->x[0], 4)) *reinterpret_cast<int*>(c->x[0]) = written;
    c->x[0] = 0;   // Result
}

void register_npad_readers() {
    static const char* names[] = {
        "_ZN2nn3hid6detail13GetNpadStatesEPiPNS0_16NpadFullKeyStateEiRKj",
        "_ZN2nn3hid6detail13GetNpadStatesEPiPNS0_17NpadHandheldStateEiRKj",
        "_ZN2nn3hid6detail13GetNpadStatesEPiPNS0_16NpadJoyDualStateEiRKj",
        "_ZN2nn3hid6detail13GetNpadStatesEPiPNS0_16NpadJoyLeftStateEiRKj",
        "_ZN2nn3hid6detail13GetNpadStatesEPiPNS0_17NpadJoyRightStateEiRKj",
    };
    for (const char* n : names) {
        nxrt::hle_register(n, npad_hle_states);
        nxrt::module_override_symbol(n);
#ifndef _WIN32
        if (auto addr = nxrt::nxmodule_find_export(n)) nxrt::fn_register(addr, npad_hle_states);
#endif
    }
    NXLOG_I("hid", "nn::hid::detail::GetNpadStates answered on the host (%zu styles, NXRT_HID_NPAD_HLE)",
            sizeof names / sizeof names[0]);
}

void install_npad_hle() {
    if (std::getenv("NXRT_HID_NPAD_HLE")) register_npad_readers();
}

}  // namespace nxrt::services
