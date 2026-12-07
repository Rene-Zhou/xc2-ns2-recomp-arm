// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace nxrt::services {
void register_npad_readers();
void install_npad_hle();
}

namespace nxrt::controller {

// Owns the SDL input subsystems and publishes controller snapshots to guest HID.
// Open, pump and close on the main thread; guest worker calls to pump are ignored.
class Session {
public:
    Session() = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    bool open();
    ~Session();
private:
    bool active_ = false;
    bool owns_platform_ = false;
};

void pump();
}
