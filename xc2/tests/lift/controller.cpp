// SPDX-License-Identifier: GPL-3.0-or-later
#include <SDL3/SDL.h>
#include "nxrt/controller.h"
#include "nxrt/input_source.h"
#include "nxrt/dispatch.h"
#include "nxrt/abi.h"
#include "../../../third_party/fefw-recomp/runtime/src/services/hid_shm.h"

#include <chrono>
#include <cstdio>
#include <thread>

namespace {
template <typename Predicate>
bool wait_for(Predicate ready) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    do {
        nxrt::controller::pump();
        nxrt::hid::InputSnapshot snap;
        nxrt::hid::input_source()->poll(snap);
        if (ready(snap.npad[0])) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < until);
    return false;
}
}

int main() {
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return 1;
    {
        nxrt::controller::Session session;
        if (!session.open()) return 1;
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.axis_mask = (1u << desc.naxes) - 1;
        desc.button_mask = (1u << desc.nbuttons) - 1;
        desc.name = "xc2 test controller";
        const auto id = SDL_AttachVirtualJoystick(&desc);
        if (!id || !wait_for([](const auto& pad) { return pad.connected; })) return 1;
        auto* stick = SDL_OpenJoystick(id);
        if (!stick || !SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_START, true) ||
            !SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_LEFTX, 32767)) return 1;
        if (!wait_for([](const auto& pad) {
            return (pad.buttons & nxrt::hid::btn(nxrt::hid::kBtnPlus)) && pad.left.x > 30000;
        })) return 1;
        nxrt::services::register_npad_readers();
        auto read = nxrt::hle_lookup("_ZN2nn3hid6detail13GetNpadStatesEPiPNS0_16NpadFullKeyStateEiRKj");
        if (!read) return 1;
        nxrt::services::hidshm::NpadCommonState state{};
        uint32_t count = 0, player = 0;
        Ctx ctx{};
        ctx.x[0] = reinterpret_cast<uint64_t>(&count);
        ctx.x[1] = reinterpret_cast<uint64_t>(&state);
        ctx.x[2] = 1;
        ctx.x[3] = reinterpret_cast<uint64_t>(&player);
        read(&ctx);
        if (ctx.x[0] || count != 1 || !state.attributes || state.lx <= 30000 ||
            !(state.buttons & nxrt::hid::btn(nxrt::hid::kBtnPlus))) return 1;
        SDL_CloseJoystick(stick);
        if (!SDL_DetachVirtualJoystick(id) || !wait_for([](const auto& pad) { return !pad.connected; })) return 1;
    }
    if (nxrt::hid::input_source() || !(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) return 1;
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    std::puts("Guest HID observed connect, Plus, left stick and disconnect; audio remained active");
}
