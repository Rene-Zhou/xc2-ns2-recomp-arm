// SPDX-License-Identifier: GPL-3.0-or-later
// Thread, event, synchronisation, time and diagnostic SVCs. Semantics from the Switchbrew SVC page; structure of the handlers
// adapted from SuperMarioWonderRecomp runtime/src/kernel.cpp svc_impl (MIT, Copyright (c) 2026 BelmanteGu; see THIRD_PARTY_NOTICES.md).
// Argument registers (AArch64): see include/nxrt/svc.h.
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/module.h"
#include "nxrt/svc.h"
#ifdef _WIN32
#include "kernel_internal.h"
#endif

#include <algorithm>

namespace nxrt {
namespace {
using namespace kernel;

void svc_create_thread(::Ctx* c) {            // x1 entry, x2 arg, x3 stack top, w4 priority, w5 core -> x1 handle
    int32_t prio = static_cast<int32_t>(c->x[4]), core = static_cast<int32_t>(c->x[5]);
    if (prio < 0 || prio > 63) return svc_ret(c, kInvalidPriority);
    if (core != -2 && (core < 0 || core > std::max(7, app_core_count() - 1))) return svc_ret(c, kInvalidCoreId);
    ThreadParams p;
    p.entry = c->x[1];
    p.arg = c->x[2];
    p.stack_top = c->x[3];
    p.prio = prio;
    p.core = core;
    uint32_t h = thread_create(p);
    if (!h) return svc_ret(c, kOutOfResource);
#ifdef _WIN32
    thread_diag_note_created(h);
#endif
    NXLOG_D("svc", "CreateThread entry %s prio %d core %d -> handle 0x%x", module_describe(p.entry).c_str(), prio, core, h);
    c->x[1] = h;
    svc_ret(c, kOk);
}

void svc_start_thread(::Ctx* c) { svc_ret(c, thread_start(static_cast<uint32_t>(c->x[0]))); }

void svc_exit_thread(::Ctx*) { thread_exit(); }

void svc_sleep_thread(::Ctx* c) {              // x0 ns (0, -1, -2 = yield variants)
    int64_t ns = static_cast<int64_t>(c->x[0]);
    if (ns > 0) sleep_ns(ns);
    else yield_host();
}

void svc_close_handle(::Ctx* c) {
    uint32_t h = static_cast<uint32_t>(c->x[0]);
    if (h == kPseudoCurrentThread || h == kPseudoCurrentProcess || !handle_get(h)) {
        NXLOG_W("svc", "CloseHandle(0x%x): not a handle (lr=0x%llx)", h, static_cast<unsigned long long>(c->x[30]));
        return svc_ret(c, kInvalidHandle);
    }
    handle_close(h);
    svc_ret(c, kOk);
}

void svc_get_system_tick(::Ctx* c) { c->x[0] = system_tick(); }

}  // namespace

void svc_register_basic_threads() {
    svc_register(0x08, svc_create_thread);
    svc_register(0x09, svc_start_thread);
    svc_register(0x0A, svc_exit_thread);
    svc_register(0x0B, svc_sleep_thread);
    svc_register(0x16, svc_close_handle);
    svc_register(0x1E, svc_get_system_tick);
}

}  // namespace nxrt
