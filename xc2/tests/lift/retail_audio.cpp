// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/abi.h"
#include "nxrt/audio_sink.h"
#include "nxrt/dispatch.h"
#include "nxrt/kernel.h"
#include "nxrt/memory.h"
#include <algorithm>
#include <cstdio>

extern "C" void xc2_audio301_install();

int main() {
    using namespace nxrt;
    xc2_audio301_install();
    const auto open = hle_lookup("_ZN2nn5audio16OpenOutputStreamEPNS0_16OutputStreamTypeEPNS_2os11SystemEventEPvmRKNS0_15AudioDeviceNameERKNS0_12StreamFormatEiiNS_4util10BitFlagSetILi32ENS0_16OutputStreamFlagEEE");
    const auto start = hle_lookup("_ZN2nn5audio17StartOutputStreamEPNS0_16OutputStreamTypeE");
    const auto write = hle_lookup("_ZN2nn5audio17WriteOutputStreamEPNS0_16OutputStreamTypeEPKvi");
    const auto close = hle_lookup("_ZN2nn5audio17CloseOutputStreamEPNS0_16OutputStreamTypeE");
    if (!open || !start || !write || !close || !mem::init()) return 1;
    const uint64_t stream = mem::alloc_kernel(0x4000), event = stream + 0x100, format = stream + 0x200;
    if (!stream) return 1;
    audio::install_device_sink();
    auto sink = audio::make_device_sink();
    audio::set_sink(sink);
    auto release = std::make_shared<kernel::KEvent>();
    release->state = std::make_shared<kernel::EventState>();
    const uint32_t handle = kernel::handle_add(release);
    *reinterpret_cast<uint32_t*>(event) = handle;
    const int32_t fmt[] = {5, 2, 48000};
    std::copy_n(fmt, 3, reinterpret_cast<int32_t*>(format));
    Ctx c{};
    c.x[0] = stream;
    c.x[1] = event;
    c.x[5] = format;
    c.x[6] = 2048;
    open(&c);
    if (c.x[0] || !sink->has_device_clock()) return 1;
    const uint64_t samples = stream + 0x400;
    std::fill_n(reinterpret_cast<float*>(samples), 1024, 0.25f);
    c.x[0] = stream;
    c.x[1] = samples;
    c.x[2] = 512;
    write(&c);
    if (c.x[0] != 512 || sink->stats().frames_accepted != 512) return 1;
    c.x[0] = stream;
    start(&c);
    int32_t index = -1;
    if (kernel::wait_synchronization(&handle, 1, 2000000000, &index) || index != 0 ||
        !*reinterpret_cast<uint8_t*>(event + 0x10)) return 1;
    c.x[0] = stream;
    close(&c);
    kernel::handle_close(handle);
    mem::shutdown();
    std::puts("SDK OutputStream delivered 512 stereo frames and woke the guest release event");
}
