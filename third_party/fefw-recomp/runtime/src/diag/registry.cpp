// SPDX-License-Identifier: GPL-3.0-or-later
// Thread registry and recent-file ring (declared in nxrt/diag.h).
#include "host_thread_id.h"
#ifndef _WIN32
#include "nxrt/kernel.h"
#include "posix_thread_sample.h"
#include "../../platform/posix/read_mapped.h"
#endif

#include <mutex>
#include <string>
#include <vector>

#include "nxrt/diag.h"

namespace nxrt {
namespace {

std::mutex g_lock;
std::vector<ThreadRecord> g_threads;
thread_local ::Ctx* t_ctx = nullptr;
thread_local size_t t_index = ~size_t(0);


}  // namespace

size_t diag_register_thread(const char* name, ::Ctx* ctx, uint64_t guest_tid) {
    ThreadRecord r;
#ifdef _WIN32
    HANDLE real = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &real,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    r.host_handle = real;
#endif
    r.name = name ? name : "";
    r.host_tid = static_cast<uint32_t>(host_thread_id());
    r.ctx = ctx;
    r.guest_tid = guest_tid;
    t_ctx = ctx;
    std::lock_guard<std::mutex> lk(g_lock);
    // reuse a free slot (host_tid == 0)
    for (size_t i = 0; i < g_threads.size(); i++)
        if (g_threads[i].host_tid == 0) {
            g_threads[i] = r;
            t_index = i;
            return i;
        }
    g_threads.push_back(r);
    t_index = g_threads.size() - 1;
    return t_index;
}

void diag_unregister_thread() {
    std::lock_guard<std::mutex> lk(g_lock);
    if (t_index < g_threads.size() && g_threads[t_index].host_tid == static_cast<uint32_t>(host_thread_id())) {
#ifdef _WIN32
        if (g_threads[t_index].host_handle) CloseHandle(g_threads[t_index].host_handle);
#endif
        g_threads[t_index] = ThreadRecord{};
    }
    t_index = ~size_t(0);
    t_ctx = nullptr;
}

void diag_set_thread_ctx(::Ctx* ctx) {
    t_ctx = ctx;
    if (t_index != ~size_t(0)) {
        std::lock_guard<std::mutex> lk(g_lock);
        if (t_index < g_threads.size()) g_threads[t_index].ctx = ctx;
    }
}

::Ctx* diag_thread_ctx() {
#ifndef _WIN32
    if (!t_ctx) return kernel::current_ctx();
#endif
    return t_ctx;
}

std::vector<ThreadRecord> diag_threads() {
    std::lock_guard<std::mutex> lk(g_lock);
    std::vector<ThreadRecord> out;
    for (auto& t : g_threads) {
        if (!t.host_tid) continue;
        out.push_back(t);
        out.back().host_handle = nullptr;   // the registry's handle can be closed by the owning thread at any time: never hand it out
    }
    return out;
}

#ifndef _WIN32
std::vector<detail::ThreadSample> detail::thread_samples() {
    std::lock_guard<std::mutex> lk(g_lock);
    std::vector<ThreadSample> out;
    for (const auto& rec : g_threads) {
        if (!rec.host_tid) continue;
        ThreadSample& s = out.emplace_back();
        s.rec = rec;
        // Keep registration and its Ctx alive through the register read.
        if (rec.ctx) s.have_context = mem::read_mapped(s.registers, &rec.ctx->x[29], sizeof s.registers);
        s.rec.ctx = nullptr;
    }
    return out;
}
#endif

std::vector<ThreadRecord> diag_threads_dup() {
#ifndef _WIN32
    return diag_threads();
#else
    std::lock_guard<std::mutex> lk(g_lock);
    std::vector<ThreadRecord> out;
    for (auto& t : g_threads) {
        if (!t.host_tid) continue;
        ThreadRecord r = t;
        r.host_handle = nullptr;
        if (t.host_handle) {
            HANDLE d = nullptr;
            if (!DuplicateHandle(GetCurrentProcess(), static_cast<HANDLE>(t.host_handle), GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS)) d = nullptr;
            r.host_handle = d;
        }
        out.push_back(std::move(r));
    }
    return out;
#endif
}

void diag_threads_release(std::vector<ThreadRecord>& recs) {
#ifdef _WIN32
    for (ThreadRecord& r : recs)
        if (r.host_handle) CloseHandle(static_cast<HANDLE>(r.host_handle));
#endif
    recs.clear();
}


}  // namespace nxrt
