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

void svc_get_thread_priority(::Ctx* c) {       // w1 handle -> w1 priority
    auto t = handle_as<KThread>(static_cast<uint32_t>(c->x[1]));
    // The retail 3.0.1 sdk (HANDOVER 89) asks for the priority of a handle the process never handed out (12, from a global it
    // keeps next to the thread manager) and turns a failure into svcBreak. Horizon's handle table starts at small values, so a
    // small handle the table does not know is answered with the calling thread's priority instead of an error.
    if (!t && static_cast<uint32_t>(c->x[1]) < 0x1000) {
        KThread* self = current_thread();
        if (self) {
            static std::atomic<int> n{0};
            if (n.fetch_add(1) < 4)
                NXLOG_W("svc", "GetThreadPriority(handle 0x%x): not in the handle table, answering with the caller's priority %d",
                        static_cast<uint32_t>(c->x[1]), static_cast<int>(self->prio));
            c->x[1] = static_cast<uint32_t>(self->prio);
            return svc_ret(c, kOk);
        }
    }
    // The value this line used to add was read from a hard-coded absolute address in the retail sdk module's image
    // (0x750092ccf0, g_OsBootParamter[0]). That address only exists once the game's own sdk is mapped at kSdkBase, so every
    // run without it - the unit tests, and a build whose modules land at another base - faulted here instead of returning.
    if (!t) { NXLOG_I("svc", "GetThreadPriority(handle 0x%x): invalid", static_cast<uint32_t>(c->x[1])); return svc_ret(c, kInvalidHandle); }
    c->x[1] = static_cast<uint32_t>(t->prio);
    svc_ret(c, kOk);
}

void svc_set_thread_priority(::Ctx* c) {       // w0 handle, w1 priority
    auto t = handle_as<KThread>(static_cast<uint32_t>(c->x[0]));
    if (!t) return svc_ret(c, kInvalidHandle);
    if (!thread_set_priority(*t, static_cast<int32_t>(c->x[1]))) return svc_ret(c, kInvalidPriority);
    svc_ret(c, kOk);
}

void svc_get_thread_core_mask(::Ctx* c) {      // w2 handle -> w1 ideal core, x2 affinity mask
    auto t = handle_as<KThread>(static_cast<uint32_t>(c->x[2]));
    if (!t) return svc_ret(c, kInvalidHandle);
    std::lock_guard guard(t->placement_lock);
    c->x[1] = static_cast<uint32_t>(t->ideal_core);
    c->x[2] = t->core_mask;
    svc_ret(c, kOk);
}

void svc_set_thread_core_mask(::Ctx* c) {      // w0 handle, w1 ideal core (0..3, -1 do not care, -2 process default, -3 keep), x2 mask
    auto t = handle_as<KThread>(static_cast<uint32_t>(c->x[0]));
    auto fail = [&](uint32_t r) {
        NXLOG_W("svc", "SetThreadCoreMask(0x%x, ideal %d, mask 0x%llx) failed: 0x%x", static_cast<uint32_t>(c->x[0]), static_cast<int32_t>(c->x[1]),
                static_cast<unsigned long long>(c->x[2]), r);
        return svc_ret(c, r);
    };
    if (!t) {
        NXLOG_W("svc", "SetThreadCoreMask(0x%x, ideal %d, mask 0x%llx): not a thread handle", static_cast<uint32_t>(c->x[0]), static_cast<int32_t>(c->x[1]),
                static_cast<unsigned long long>(c->x[2]));
        return svc_ret(c, kInvalidHandle);
    }
    int32_t ideal = static_cast<int32_t>(c->x[1]);
    uint64_t mask = c->x[2];
    if (ideal == -3) {                                   // keep the ideal core, replace the mask
        if (!mask) return fail(kInvalidCombination);
        // thread_set_core_mask reads the current ideal core with the mask locked.
    } else if (ideal != -2 && (ideal < -1 || ideal > std::max(7, app_core_count() - 1))) {              // -1 = IdealCoreDontCare: only the mask matters
        return fail(kInvalidCoreId);
    } else if (!mask) {
        return fail(kInvalidCombination);
    }
    if (!thread_set_core_mask(*t, ideal, mask)) return fail(kInvalidCombination);
    svc_ret(c, kOk);
}

void svc_get_current_processor_number(::Ctx* c) { c->x[0] = static_cast<uint32_t>(sched_current_core()); }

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
    svc_register(0x0C, svc_get_thread_priority);
    svc_register(0x0D, svc_set_thread_priority);
    svc_register(0x0E, svc_get_thread_core_mask);
    svc_register(0x0F, svc_set_thread_core_mask);
    svc_register(0x10, svc_get_current_processor_number);
    svc_register(0x16, svc_close_handle);
    svc_register(0x1E, svc_get_system_tick);
}

}  // namespace nxrt
