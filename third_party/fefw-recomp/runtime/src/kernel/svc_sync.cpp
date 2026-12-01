// SPDX-License-Identifier: GPL-3.0-or-later
// Horizon synchronization SVCs, adapted from SuperMarioWonderRecomp (MIT).
#include "nxrt/config.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/svc.h"
#include <algorithm>
#include <mutex>

#ifdef _WIN32
namespace nxrt::media { bool media_film_active(); }
#endif

namespace nxrt {
namespace {
using namespace kernel;
uint64_t& X(::Ctx* c, int n) { return c->x[n]; }

void svc_signal_event(::Ctx* c) {              // w0 event handle (writable)
    auto e = handle_as<KEvent>(static_cast<uint32_t>(X(c, 0)));
    if (!e) return svc_ret(c, kInvalidHandle);
#ifdef _WIN32
    // Name every event signal during a film, by handle and by the state object it flips: the player links specific events into
    // its MultiWait, and this is the list that has to contain the one it is sleeping on (2026-11-22).
    if (nxrt::media::media_film_active()) {
        static std::atomic<uint32_t> n{0};
        if (n.fetch_add(1, std::memory_order_relaxed) < 20000)
            NXLOG_I("sched", "svc signal event: handle 0x%x state %p", static_cast<uint32_t>(X(c, 0)), static_cast<void*>(e->state.get()));
    }
#endif
    e->state->signaled = true;
    notify_waitable_changed();
    svc_ret(c, kOk);
}

void svc_clear_event(::Ctx* c) {               // w0 event handle
    auto e = handle_as<KEvent>(static_cast<uint32_t>(X(c, 0)));
    if (!e) return svc_ret(c, kInvalidHandle);
    e->state->signaled = false;
    svc_ret(c, kOk);
}

void svc_reset_signal(::Ctx* c) {              // w0 readable event handle: InvalidState when it was not signaled
    auto e = handle_as<KEvent>(static_cast<uint32_t>(X(c, 0)));
    if (!e) return svc_ret(c, kInvalidHandle);
    if (!e->state->signaled) return svc_ret(c, kInvalidState);
    e->state->signaled = false;
    svc_ret(c, kOk);
}

void svc_create_event(::Ctx* c) {              // -> w1 write handle, w2 read handle
    auto st = std::make_shared<EventState>();
    auto w = std::make_shared<KEvent>(), r = std::make_shared<KEvent>();
    w->state = r->state = st;
    w->writable = true;
    uint32_t hw = handle_add(w), hr = handle_add(r);
    if (!hw || !hr) {
        if (hw) handle_close(hw);
        if (hr) handle_close(hr);
        return svc_ret(c, kOutOfHandles);
    }
    X(c, 1) = hw;
    X(c, 2) = hr;
    svc_ret(c, kOk);
}

void svc_wait_synchronization(::Ctx* c) {      // x1 handles*, w2 count, x3 timeout -> w1 index
    int32_t index = -1;
    uint32_t count = static_cast<uint32_t>(X(c, 2));
    if (count > 0x40) return svc_ret(c, kOutOfRange);
    uint32_t handles[0x40];
    if (count && !mem::is_mapped(X(c, 1), count * 4ull)) return svc_ret(c, kInvalidPointer);
    for (uint32_t i = 0; i < count; i++) handles[i] = *reinterpret_cast<uint32_t*>(X(c, 1) + 4 * i);
    uint32_t rc = wait_synchronization(handles, static_cast<int32_t>(count), static_cast<int64_t>(X(c, 3)), &index);
    X(c, 1) = static_cast<uint32_t>(index);
    svc_ret(c, rc);
}

void svc_cancel_synchronization(::Ctx* c) { svc_ret(c, cancel_synchronization(static_cast<uint32_t>(X(c, 0)))); }
void svc_arbitrate_lock(::Ctx* c) { svc_ret(c, arbitrate_lock(static_cast<uint32_t>(X(c, 0)), X(c, 1), static_cast<uint32_t>(X(c, 2)))); }
void svc_arbitrate_unlock(::Ctx* c) { svc_ret(c, arbitrate_unlock(X(c, 0))); }
// [kernel] pwk_log = 1: for each process-wide key a thread parks on, the guest return address it waits from - the only way to name
// the guest code behind a stuck thread without symbols (the freeze dump gives the key, this gives who sleeps on it).
void svc_wait_pwk(::Ctx* c) {
    static const bool log = ::nxrt::config_get_bool("kernel", "pwk_log", false);
    if (log) {
        struct Seen { uint64_t key; };
        static std::mutex mu;
        static std::vector<uint64_t> seen;
        const uint64_t key = X(c, 1);
        bool fresh = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (seen.size() < 400 && std::find(seen.begin(), seen.end(), key) == seen.end()) {
                seen.push_back(key);
                fresh = true;
            }
        }
        // An event type of 0 or 1 marks a SystemEventType: its futex sits at +0x20 of the type, so a waiter on it is worth waking
        // when a movie frame is handed over (the player waits on one of its own; see work/MOVIE-FREEZE-NOTES.md).
        if (key >= 0x20) {
            const uint8_t type = *reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(key - 0x20 + 0x28));
            if (type <= 1) kernel::watch_system_event(key - 0x20);
        }
        if (fresh) NXLOG_I("kernel", "WaitProcessWideKey at %llx from lr %llx (tag %llx)", static_cast<unsigned long long>(key),
                           static_cast<unsigned long long>(X(c, 30)), static_cast<unsigned long long>(X(c, 2)));
    }
    svc_ret(c, wait_process_wide_key(X(c, 0), X(c, 1), static_cast<uint32_t>(X(c, 2)), static_cast<int64_t>(X(c, 3))));
}
void svc_signal_pwk(::Ctx* c) { signal_process_wide_key(X(c, 0), static_cast<int32_t>(X(c, 1))); }   // returns void on Horizon: x0 untouched
void svc_wait_for_address(::Ctx* c) { svc_ret(c, wait_for_address(X(c, 0), static_cast<uint32_t>(X(c, 1)), static_cast<int32_t>(X(c, 2)), static_cast<int64_t>(X(c, 3)))); }
void svc_signal_to_address(::Ctx* c) { svc_ret(c, signal_to_address(X(c, 0), static_cast<uint32_t>(X(c, 1)), static_cast<int32_t>(X(c, 2)), static_cast<int32_t>(X(c, 3)))); }
}  // namespace

void svc_register_sync_group() {
    svc_register(0x11, svc_signal_event);
    svc_register(0x12, svc_clear_event);
    svc_register(0x17, svc_reset_signal);
    svc_register(0x18, svc_wait_synchronization);
    svc_register(0x19, svc_cancel_synchronization);
    svc_register(0x1A, svc_arbitrate_lock);
    svc_register(0x1B, svc_arbitrate_unlock);
    svc_register(0x1C, svc_wait_pwk);
    svc_register(0x1D, svc_signal_pwk);
    svc_register(0x34, svc_wait_for_address);
    svc_register(0x35, svc_signal_to_address);
    svc_register(0x45, svc_create_event);
}
}  // namespace nxrt
