// SPDX-License-Identifier: GPL-3.0-or-later
// Thread, event, synchronisation, time and diagnostic SVCs. Semantics from the Switchbrew SVC page; structure of the handlers
// adapted from SuperMarioWonderRecomp runtime/src/kernel.cpp svc_impl (MIT, Copyright (c) 2026 BelmanteGu; see THIRD_PARTY_NOTICES.md).
// Argument registers (AArch64): see include/nxrt/svc.h.
#ifdef _WIN32
#include <windows.h>
#else
#include "../../platform/posix/memory_copy.h"
#include <cstdlib>
#endif

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <cstdio>
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/runtime.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"
#include "nxrt/svc.h"
#ifndef _WIN32
#include "nxrt/services.h"
#endif
#include "kernel_internal.h"


namespace nxrt {
namespace {

using namespace kernel;

std::atomic<void (*)()> g_exit_hook{nullptr};

uint64_t& X(::Ctx* c, int n) { return c->x[n]; }

bool read_guest_debug(uint64_t address, void* out, size_t size) {
    if (!size) return true;
#ifdef _WIN32
    if (!mem::is_mapped(address, size)) return false;
    std::memcpy(out, reinterpret_cast<const void*>(address), size);
    return true;
#else
    return mem::copy_from_guest(out, address, size);
#endif
}

std::string process_state() {
#ifdef _WIN32
    return summary();
#else
    return svc_summary();
#endif
}

void svc_exit_process(::Ctx* c) {
    NXLOG_I("svc", "svcExitProcess from thread %s", current_thread() ? current_thread()->name.c_str() : "?");
    {   // who asked: lr and the x29 frame chain (a game that quits during boot leaves no other trace)
        std::string chain;
        char buf[32];
        std::snprintf(buf, sizeof buf, "lr=0x%llx", static_cast<unsigned long long>(c->x[30]));
        chain += buf;
        uint64_t f = c->x[29];
        for (int i = 0; i < 24 && f; ++i) {
            uint64_t frame[2];
            if (!read_guest_debug(f, frame, sizeof frame)) break;
            const uint64_t next = frame[0], ret = frame[1];
            std::snprintf(buf, sizeof buf, " <- 0x%llx", static_cast<unsigned long long>(ret));
            if (ret) chain += buf;
            if (next <= f) break;
            f = next;
        }
        NXLOG_I("svc", "svcExitProcess caller chain: %s", chain.c_str());
    }
    NXLOG_I("runtime", "state at svcExitProcess:\n%s", process_state().c_str());
    if (auto fn = g_exit_hook.load(std::memory_order_acquire)) fn();
    log_flush();
#ifdef _WIN32
    ExitProcess(0);
#else
    services::stop_hid_sampling();
    std::_Exit(0);
#endif
}

void svc_nop_ok(::Ctx* c) { svc_ret(c, kOk); }
void svc_nop_void(::Ctx*) {}

// svcBreak(reason, arg, size): the guest aborted. Bit 31 of reason = "notification only" (the process continues). Otherwise this is
// fatal: log what the SDK said (an nn::Result for reason 4 with size 4) and raise the guest-break exception so the crash handler
// prints the guest context.
void svc_break(::Ctx* c) {
    uint32_t reason = static_cast<uint32_t>(X(c, 0));
    uint64_t arg = X(c, 1), size = X(c, 2);
    bool notify_only = (reason & 0x80000000u) != 0;
    char extra[96] = "";
    // SDK 20's nn::diag abort passes the Result with reason 0 (Panic), older SDKs with reason 4: any 4-byte argument is shown.
    uint32_t r = 0;
    if (size == sizeof r && read_guest_debug(arg, &r, sizeof r)) {
        snprintf(extra, sizeof extra, " (4-byte argument 0x%x: as a Result module %u, description %u)", r, r & 0x1FF, (r >> 9) & 0x1FFF);
    }
    NXLOG_E("svc", "svcBreak reason 0x%x arg 0x%llx size 0x%llx%s lr=0x%llx in f_%llx", reason, (unsigned long long)arg, (unsigned long long)size, extra,
            (unsigned long long)X(c, 30), (unsigned long long)c->fn);
    if (notify_only) return;
    NXLOG_I("runtime", "state at svcBreak:\n%s", process_state().c_str());
    log_flush();
#ifdef _WIN32
    RaiseException(0xE0000003, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    TerminateProcess(GetCurrentProcess(), 2);
#else
    std::_Exit(2);
#endif
}

void svc_output_debug_string(::Ctx* c) {       // x0 pointer, x1 length
    uint64_t p = X(c, 0), n = X(c, 1);
    if (n > 1024) n = 1024;
    std::string s(static_cast<size_t>(n), '\0');
    if (!read_guest_debug(p, s.data(), s.size())) return svc_ret(c, kInvalidPointer);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == '\0')) s.pop_back();
    NXLOG_I("guest", "%s", s.c_str());
    svc_ret(c, kOk);
}

void svc_return_from_exception(::Ctx* c) {
    NXLOG_E("svc", "svcReturnFromException(0x%llx): guest exception handlers are not supported", (unsigned long long)X(c, 0));
    log_flush();
#ifdef _WIN32
    RaiseException(0xE0000003, EXCEPTION_NONCONTINUABLE, 0, nullptr);
#else
    std::_Exit(2);
#endif
}

}  // namespace

void svc_set_exit_hook(void (*fn)()) { g_exit_hook.store(fn, std::memory_order_release); }

void svc_register_thread_group() {
    svc_register_basic_threads();
    svc_register(0x07, svc_exit_process);
    svc_register(0x26, svc_break);
    svc_register(0x27, svc_output_debug_string);
    svc_register(0x28, svc_return_from_exception);
    svc_register(0x32, svc_nop_ok);          // SetThreadActivity: threads run until they exit
    svc_register(0x36, svc_nop_void);        // SynchronizePreemptionState
}

}  // namespace nxrt


