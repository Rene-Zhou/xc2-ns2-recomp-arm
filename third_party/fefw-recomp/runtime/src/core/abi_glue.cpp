// SPDX-License-Identifier: GPL-3.0-or-later
// Kernel calls and system register access for lifted guest code.
#include <mutex>
#include <set>

#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/svc.h"

namespace nxrt {
namespace {
std::mutex g_sysreg_lock;
std::set<uint32_t> g_sysregs_seen;
}  // namespace
}  // namespace nxrt

extern "C" {

void guest_svc(Ctx* c, uint32_t number) { nxrt::svc_dispatch(c, number, c->x[30]); }

// System registers the lifter does not model inline: the generic timer counters are real (19.2 MHz system tick), other reads give 0, writes are ignored; each register is reported once.
uint64_t guest_mrs(Ctx* c, uint32_t sysreg) {
    switch (sysreg) {                       // the generic timer: the SDK reads CNTPCT_EL0 33 times (nn::os::GetSystemTick and friends)
        case 0xdf00: return nxrt::kernel::tick_hz();                 // CNTFRQ_EL0: 19.2 MHz (Switch 1) or 31.25 MHz (Switch 2)
        case 0xdf01:                                                // CNTPCT_EL0
        case 0xdf02: return nxrt::kernel::system_tick();            // CNTVCT_EL0
        default: break;
    }
    std::lock_guard<std::mutex> lk(nxrt::g_sysreg_lock);
    if (nxrt::g_sysregs_seen.insert(sysreg).second) NXLOG_W("guest", "MRS of system register 0x%04x (not modelled): returns 0 (in f_%llx)", sysreg, static_cast<unsigned long long>(c->fn));
    return 0;
}

void guest_msr(Ctx* c, uint32_t sysreg, uint64_t value) {
    std::lock_guard<std::mutex> lk(nxrt::g_sysreg_lock);
    if (nxrt::g_sysregs_seen.insert(sysreg | 0x10000u).second) NXLOG_W("guest", "MSR to system register 0x%04x = 0x%llx (not modelled): ignored (in f_%llx)", sysreg, static_cast<unsigned long long>(value), static_cast<unsigned long long>(c->fn));
}

}  // extern "C"
