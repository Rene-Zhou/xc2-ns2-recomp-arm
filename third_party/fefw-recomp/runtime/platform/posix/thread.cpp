// SPDX-License-Identifier: GPL-3.0-or-later
#include "fiber_internal.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "../../src/diag/host_thread_id.h"
#include "../../src/kernel/thread_list.h"
#include "../../src/kernel/kernel_internal.h"

#include <pthread.h>
#include <time.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>

namespace nxrt::kernel {
namespace {
thread_local std::shared_ptr<KThread> self;
std::mutex state_lock;
std::condition_variable finished;

void enter_thread(std::shared_ptr<KThread> thread) {
    self = std::move(thread);
    self->host_tid = static_cast<uint32_t>(host_thread_id());
    log_set_thread_name(self->name.c_str());
    diag_register_thread(self->name.c_str(), &self->ctx, self->id);
}

uint64_t read_cpu_ticks(pthread_t host) {
    uint64_t ns;
#ifdef __APPLE__
    thread_basic_info_data_t info{};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(pthread_mach_thread_np(host), THREAD_BASIC_INFO,
                    reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS) return 0;
    ns = (uint64_t(info.user_time.seconds) + info.system_time.seconds) * 1000000000
       + (uint64_t(info.user_time.microseconds) + info.system_time.microseconds) * 1000;
#else
    clockid_t clock;
    timespec time{};
    if (pthread_getcpuclockid(host, &clock) || clock_gettime(clock, &time)) return 0;
    ns = uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
#endif
    const uint64_t hz = tick_hz();
    return ns / 1000000000 * hz + ns % 1000000000 * hz / 1000000000;
}

void leave_thread(void*) {
    if (!self) return;
    diag_unregister_thread();
    posix::release_thread_fiber();
    {
        std::lock_guard guard(state_lock);
        self->final_cpu_ticks = read_cpu_ticks(pthread_self());
        self->host_thread.reset();
        detail::thread_mark_exited(*self);
        self.reset();
    }
    finished.notify_all();
}

void* run_thread(void* opaque) {
    std::unique_ptr<std::shared_ptr<KThread>> arg(static_cast<std::shared_ptr<KThread>*>(opaque));
    enter_thread(std::move(*arg));
    arg.reset();
    sched_apply(*self);
    pthread_cleanup_push(leave_thread, nullptr);
    dispatch_call(&self->ctx, self->entry);
    pthread_cleanup_pop(1);
    return nullptr;
}
}

uint64_t thread_cpu_ticks(const KThread& thread) {
    std::lock_guard guard(state_lock);
    return thread.host_thread ? read_cpu_ticks(*thread.host_thread) : thread.final_cpu_ticks;
}

KThread::~KThread() = default;
KThread* current_thread() { return self.get(); }
::Ctx* current_ctx() {
    if (auto* fiber = posix::current_fiber_ctx()) return fiber;
    return self ? &self->ctx : nullptr;
}

// The guest sees its preferred virtual core; the host scheduler can migrate the pthread.
int sched_current_core() {
    const auto* t = current_thread();
    return t ? std::max(0, t->ideal_core.load()) : 0;
}

void sched_apply(KThread& t) {
    std::lock_guard guard(state_lock);
    if (!t.host_thread) return;
    int policy;
    sched_param param{};
    if (pthread_getschedparam(*t.host_thread, &policy, &param)) return;
    const int lo = sched_get_priority_min(policy), hi = sched_get_priority_max(policy);
    // Linux SCHED_OTHER has one priority. Horizon priority still orders kernel waiters.
    if (lo < 0 || hi <= lo) return;
    param.sched_priority = hi - (hi - lo) * t.prio.load() / 63;
    pthread_setschedparam(*t.host_thread, policy, &param);
}

uint32_t thread_start(uint32_t handle) {
    auto thread = handle_as<KThread>(handle);
    if (!thread) return kInvalidHandle;
    std::lock_guard guard(state_lock);
    if (thread->started) return kInvalidState;
    auto mb = config_get_int("threads", "host_stack_mb", 64);
    if (mb < 1) mb = 64;
    if (static_cast<uint64_t>(mb) > std::numeric_limits<size_t>::max() >> 20) return kOutOfResource;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) return kOutOfResource;
    int rc = pthread_attr_setstacksize(&attr, static_cast<size_t>(mb) << 20);
    if (!rc) rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (!rc) {
        auto* arg = new std::shared_ptr<KThread>(thread);
        pthread_t host;
        rc = pthread_create(&host, &attr, run_thread, arg);
        if (rc) delete arg;
        else thread->host_thread = host;
    }
    pthread_attr_destroy(&attr);
    if (rc) {
        NXLOG_E("thread", "cannot start %s: %s", thread->name.c_str(), std::strerror(rc));
        return kOutOfResource;
    }
    thread->started = true;
    return kOk;
}

bool thread_join(uint32_t handle, uint32_t timeout_ms) {
    auto thread = handle_as<KThread>(handle);
    if (!thread) return true;
    std::unique_lock guard(state_lock);
    if (!thread->started) return true;
    auto exited = [&] { return thread->exited.load(); };
    if (timeout_ms == UINT32_MAX) {
        finished.wait(guard, exited);
        return true;
    }
    return finished.wait_for(guard, std::chrono::milliseconds(timeout_ms), exited);
}

void thread_exit() {
    posix::exit_to_thread_root();
    leave_thread(nullptr);
    pthread_exit(nullptr);
}

uint32_t main_thread_adopt(uint64_t size, const char* name) {
    if (self) return self->handle;
    if (!size) return 0;
    const uint64_t stack = mem::alloc_kernel(size, mem::kAllocGranularity);
    if (!stack) return 0;
    ThreadParams p{};
    p.stack_top = stack + size;
    p.name = name ? name : "main";
    auto handle = thread_create(p);
    if (!handle) return 0;
    mem::vm_set(stack, size, mem::kMemStack, 3);
    std::lock_guard guard(state_lock);
    enter_thread(handle_as<KThread>(handle));
    self->host_thread = pthread_self();
    self->started = true;
    return handle;
}

void main_thread_release() { leave_thread(nullptr); }

void kernel_reset() {
    for (auto& thread : threads()) {
        if (thread == self) {
            main_thread_release();
            continue;
        }
        std::unique_lock guard(state_lock);
        if (thread->started && !finished.wait_for(guard, std::chrono::seconds(5), [&] { return thread->exited.load(); })) {
            NXLOG_E("thread", "kernel_reset: %s is still running", thread->name.c_str());
            return;
        }
    }
    detail::sync_reset();
    detail::forget_threads();
    handles_reset();
}
}
