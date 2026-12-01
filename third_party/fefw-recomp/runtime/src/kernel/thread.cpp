// SPDX-License-Identifier: GPL-3.0-or-later
// Guest threads: one Win32 thread per guest thread, a TLS region per thread (TPIDRRO_EL0) and a static TLS block (TPIDR_EL0).
// Pattern from SuperMarioWonderRecomp runtime/src/kernel.cpp new_thread / thread_main (MIT, Copyright (c) 2026 BelmanteGu) and
// smo-recomp runtime/os/os_threads.c (thread start with console core model).
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>

#include "kernel_internal.h"
#include "thread_list.h"
#include "nxrt/game.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/gauge.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"

namespace nxrt::kernel {
namespace {

thread_local KThread* t_self = nullptr;
thread_local std::shared_ptr<KThread> t_keepalive;   // released explicitly before ExitThread (which skips destructors)

void finish_current(KThread& t) {
    diag_unregister_thread();
    detail::thread_mark_exited(t);
    t_self = nullptr;
}

DWORD WINAPI host_thread_main(LPVOID param) {
    auto* box = static_cast<std::shared_ptr<KThread>*>(param);
    t_keepalive = std::move(*box);
    delete box;
    KThread* t = t_keepalive.get();
    t_self = t;
    t->host_tid = GetCurrentThreadId();
    log_set_thread_name(t->name.c_str());
    diag_register_thread(t->name.c_str(), &t->ctx, t->id);
    NXLOG_D("thread", "%s (id 0x%llx) starts at 0x%llx, core mask %llx prio %d", t->name.c_str(), (unsigned long long)t->id,
            (unsigned long long)t->entry, (unsigned long long)t->core_mask, t->prio);
    dispatch_call(&t->ctx, t->entry);
    NXLOG_D("thread", "%s returned from its entry function", t->name.c_str());
    finish_current(*t);
    t_keepalive.reset();
    return 0;
}

}  // namespace

// The TLS region (tls) and the static TLS block (tp_block) are not freed here: they come from mem::alloc_kernel, a bump allocator with no free,
// so there is nothing to give back. They cost 0x1000 bytes plus the block (at least 0x1000) per thread ever created, a
// few hundred KiB an hour at the S34 soak rate, against the 4 GiB kernel region.
// CPU time a thread has used, in system ticks. Win32 gives kernel + user time in 100 ns units; the split keeps the product in 64 bits.
uint64_t thread_cpu_ticks(const KThread& thread) {
    HANDLE h = &thread == current_thread() ? GetCurrentThread() : static_cast<HANDLE>(thread.host_handle);
    if (!h) return 0;                                      // thread not started yet
    FILETIME created{}, exited{}, kernel_time{}, user_time{};
    if (!GetThreadTimes(h, &created, &exited, &kernel_time, &user_time)) return 0;
    auto to_u64 = [](const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    const uint64_t t100ns = to_u64(kernel_time) + to_u64(user_time);
    constexpr uint64_t kUnitsPerSecond = 10000000;
    const uint64_t hz = kernel::tick_hz();
    return (t100ns / kUnitsPerSecond) * hz + (t100ns % kUnitsPerSecond) * hz / kUnitsPerSecond;
}

KThread::~KThread() {
    if (host_handle) CloseHandle(static_cast<HANDLE>(host_handle));
}

KThread* current_thread() { return t_self; }
::Ctx* current_ctx() { return t_self ? &t_self->ctx : nullptr; }

uint32_t thread_start(uint32_t handle) {
    auto t = handle_as<KThread>(handle);
    if (!t) return kInvalidHandle;
    {
        AcquireSRWLockExclusive(&detail::g_k);
        const bool already = t->started;
        t->started = true;
        ReleaseSRWLockExclusive(&detail::g_k);
        if (already) return kInvalidState;
    }
    SIZE_T stack = 0;
    int64_t mb = config_get_int("threads", "host_stack_mb", 64);
    stack = static_cast<SIZE_T>((mb < 1 ? 64 : mb) << 20);
    auto* box = new std::shared_ptr<KThread>(t);
    DWORD tid = 0;
    HANDLE h = CreateThread(nullptr, stack, host_thread_main, box, CREATE_SUSPENDED | STACK_SIZE_PARAM_IS_A_RESERVATION, &tid);
    if (!h) {
        NXLOG_E("thread", "CreateThread failed for %s (error %lu)", t->name.c_str(), GetLastError());
        delete box;
        t->started = false;
        return kOutOfResource;
    }
    t->host_handle = h;
    t->host_tid = tid;
    sched_apply(*t);
    ResumeThread(h);
    return kOk;
}

void thread_exit() {
    KThread* t = t_self;
    if (t) {
        // Always logged: a film's player threads tear themselves down, and "which thread exited, from where" is what tells a
        // clean end apart from a thread bailing out of an error path (2026-11-22).
        {
            const ::Ctx* c = current_ctx();
            NXLOG_I("thread", "%s exits (svcExitThread) at guest lr 0x%llx, entry 0x%llx", t->name.c_str(),
                    static_cast<unsigned long long>(c ? c->x[30] : 0),
                    static_cast<unsigned long long>(t->entry));
        }
        finish_current(*t);
        t_keepalive.reset();     // the object may die here: t must not be touched again
    }
    ExitThread(0);
    for (;;) {}
}

uint32_t main_thread_adopt(uint64_t stack_size, const char* name) {
    ThreadParams p;
    p.name = name ? name : "main";
    p.prio = 44;
    p.core = 0;
    const uint64_t stack = mem::alloc_kernel(stack_size, mem::kAllocGranularity);
    if (!stack) return 0;
    mem::vm_set(stack, stack_size, mem::kMemStack, 3);
    p.stack_top = stack + stack_size;
    uint32_t h = thread_create(p);
    if (!h) return 0;
    auto t = handle_as<KThread>(h);
    HANDLE real = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &real, THREAD_ALL_ACCESS, FALSE, 0);
    t->host_handle = real;
    t->host_tid = GetCurrentThreadId();
    t->started = true;
    t_self = t.get();
    log_set_thread_name(t->name.c_str());
    diag_register_thread(t->name.c_str(), &t->ctx, t->id);
    sched_apply(*t);
    occ_tag_main(*t);
    NXLOG_I("thread", "host thread %lu is now the guest main thread (stack 0x%llx..0x%llx)", GetCurrentThreadId(), (unsigned long long)stack, (unsigned long long)p.stack_top);
    return h;
}

void main_thread_release() {
    if (KThread* t = t_self) finish_current(*t);
}

bool thread_join(uint32_t handle, uint32_t timeout_ms) {
    auto t = handle_as<KThread>(handle);
    if (!t || !t->started) return true;
    HANDLE h = static_cast<HANDLE>(t->host_handle);
    if (!h) return true;
    return WaitForSingleObject(h, timeout_ms) == WAIT_OBJECT_0;
}

bool thread_set_priority(KThread& t, int hos_prio) {
    if (hos_prio < 0 || hos_prio > 63) return false;
    t.prio = hos_prio;
    sched_apply(t);
    return true;
}

bool thread_set_core_mask(KThread& t, int ideal, uint64_t mask) {
    const int n = app_core_count();
    uint64_t usable = mask & ((1ull << n) - 1);
    if (n == 3 && (mask & 8)) usable |= 4;   // Switch 1: the system core maps onto core 2
    if (!usable) return false;
    if (ideal == -2) ideal = 0;
    if (ideal == -1) {                                 // IdealCoreDontCare: the first core of the mask
        ideal = 0;
        for (int k = 0; k < n; k++)
            if (usable >> k & 1) { ideal = k; break; }
    }
    if (ideal >= 0) {
        if (ideal > n - 1) ideal = n - 1;
        if (!(usable >> ideal & 1)) {                 // ideal core outside the mask: take the first core of the mask
            for (int k = 0; k < n; k++)
                if (usable >> k & 1) { ideal = k; break; }
        }
        t.ideal_core = ideal;
    }
    t.core_mask = usable;
    sched_apply(t);
    return true;
}

void kernel_reset() {
    std::vector<std::shared_ptr<KThread>> all = threads();
    for (auto& t : all) {
        if (t.get() == t_self || !t->started || t->exited || !t->host_handle) continue;
        if (WaitForSingleObject(static_cast<HANDLE>(t->host_handle), 5000) != WAIT_OBJECT_0)
            NXLOG_E("thread", "kernel_reset: %s is still running after 5 s", t->name.c_str());
    }
    detail::forget_threads();
    handles_reset();
    detail::sync_reset();
}

}  // namespace nxrt::kernel

