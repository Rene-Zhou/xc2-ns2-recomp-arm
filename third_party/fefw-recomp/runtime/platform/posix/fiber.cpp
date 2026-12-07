// SPDX-License-Identifier: GPL-3.0-or-later
#include "fiber_internal.h"
#include "../../src/core/fiber_symbols.h"
#include "../../src/eh/eh_internal.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/fiber.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"
#include "nxrt/nxmodule.h"

#include <sys/mman.h>
#include <unistd.h>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>

extern "C" void* nxrt_fiber_make(void* top, void (*entry)());
extern "C" void nxrt_fiber_swap(void** previous_sp, void* next_sp);

namespace nxrt {
namespace {

struct Fiber {
    uint64_t guest = 0, entry = 0, caller = 0;
    Ctx ctx{};                   // Lifted code retains this address across a yield, even on another worker.
    uint64_t saved_lr = 0, saved_sp = 0;
    void* mapping = MAP_FAILED;
    size_t size = 0;
    void* host_sp = nullptr;
    const char* hle = nullptr;
    uint32_t callback_flags = 0;
    std::vector<eh::detail::CatchRec*> catch_frames;
    bool is_root = false, active = false, started = false, done = false, exiting = false;
    Ctx* root_ctx = nullptr;     // The root's lifted call chain uses its original thread context.

    ~Fiber() { if (mapping != MAP_FAILED) munmap(mapping, size); }
};

std::mutex lock;
std::unordered_map<uint64_t, std::unique_ptr<Fiber>> fibers;
thread_local Fiber* root = nullptr;
thread_local Fiber* current = nullptr;

// Allocate the same guest-visible FiberType identity until this guest thread exits.
Fiber* current_or_adopt(Ctx* ctx) {
    if (current) return current;
    auto fiber = std::make_unique<Fiber>();
    fiber->guest = mem::alloc_kernel(0x100, 16);
    if (!fiber->guest) return nullptr;
    *reinterpret_cast<uint64_t*>(fiber->guest) = fiber->guest;
    fiber->root_ctx = ctx;
    fiber->is_root = fiber->active = fiber->started = true;
    std::lock_guard guard(lock);
    root = current = fiber.get();
    fibers.emplace(root->guest, std::move(fiber));
    return current;
}

// All lookups and transfers happen under lock. The destination releases it once it is on its
// own stack, so another pthread cannot resume or free the outgoing stack during the swap.
Fiber* available(uint64_t guest) {
    if (!guest) return root->active ? nullptr : root;
    auto it = fibers.find(guest);
    if (it == fibers.end()) return nullptr;
    Fiber* target = it->second.get();
    if (target->active || target->done || (target->is_root && target != root)) return nullptr;
    return target;
}

void transfer(Ctx* ctx, Fiber* dest) {
    Fiber* from = current;
    from->saved_lr = ctx->x[30];
    from->saved_sp = ctx->x[31];
    if (from->is_root) from->root_ctx = ctx;
    Ctx* next = dest->is_root ? dest->root_ctx : &dest->ctx;
    next->tpidr = ctx->tpidr;
    next->tpidrro = ctx->tpidrro;
    next->ex_addr = ~uint64_t(0);
    from->hle = hle_current_name();
    from->callback_flags = host_callback_flags();
    hle_restore_current(dest->hle);
    host_callback_restore(dest->callback_flags);
    auto& catches = eh::detail::catch_stack();
    catches.swap(from->catch_frames);
    catches.swap(dest->catch_frames);
    from->active = false;
    dest->active = dest->started = true;
    current = dest;
    diag_set_thread_ctx(next);
    nxrt_fiber_swap(&from->host_sp, dest->host_sp);
    lock.unlock();
    if (from->exiting) kernel::thread_exit();   // pthread_exit must unwind on its original stack.
}

[[noreturn, gnu::noinline]] void finish_fiber(Fiber* fiber) {
    lock.lock();
    fiber->done = true;
    Fiber* target = fiber->ctx.x[0] ? available(fiber->ctx.x[0]) : nullptr;
    if (target) target->caller = fiber->caller;
    if (!target) target = available(fiber->caller);
    if (!target) target = root;
    transfer(&fiber->ctx, target);
    std::abort();  // A completed fiber has no continuation.
}

[[noreturn]] void run_fiber() {
    Fiber* fiber = current;
    lock.unlock();
    dispatch_call(&fiber->ctx, fiber->entry);
    finish_fiber(fiber);  // Resolve the returning worker after any intervening migration.
}

bool make_stack(Fiber& f) {
    const long page = sysconf(_SC_PAGESIZE);
    auto mb = config_get_int("threads", "host_stack_mb", 64);
    if (mb < 1) mb = 64;
    if (page <= 0 || uint64_t(mb) > ((std::numeric_limits<size_t>::max() - page) >> 20)) return false;
    f.size = size_t(page) + (size_t(mb) << 20);
    f.mapping = mmap(nullptr, f.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (f.mapping == MAP_FAILED || mprotect(f.mapping, page, PROT_NONE)) return false;
    f.host_sp = nxrt_fiber_make(static_cast<char*>(f.mapping) + f.size, run_fiber);
    return true;
}

void initialize(Ctx* c) {
    auto fiber = std::make_unique<Fiber>();
    fiber->guest = c->x[0];
    fiber->entry = c->x[1];
    fiber->ctx.x[0] = c->x[2];
    fiber->ctx.x[31] = (c->x[3] + c->x[4]) & ~uint64_t(15);
    fiber->ctx.fpcr = c->fpcr;
    fiber->saved_sp = fiber->ctx.x[31];
    if (!make_stack(*fiber)) {
        NXLOG_E("fiber", "cannot allocate host stack for 0x%llx", (unsigned long long)fiber->guest);
    } else {
        std::lock_guard guard(lock);
        fibers.emplace(fiber->guest, std::move(fiber));
    }
    c->x[0] = 0;
}

void finalize(Ctx* c) {
    std::lock_guard guard(lock);
    auto it = fibers.find(c->x[0]);
    if (it != fibers.end()) {
        auto& f = *it->second;
        if (!f.is_root && !f.active) fibers.erase(it);
    }
    c->x[0] = 0;
}

void switch_to(Ctx* c) {
    Fiber* from = current_or_adopt(c);
    if (from) {
        lock.lock();
        if (Fiber* target = available(c->x[0])) {
            target->caller = from->guest;
            transfer(c, target);
        } else {
            lock.unlock();
        }
    }
    c->x[0] = 0;
}

void get_current(Ctx* c) {
    auto* fiber = current_or_adopt(c);
    c->x[0] = fiber ? fiber->guest : 0;
}
} // namespace

namespace posix {
Ctx* current_fiber_ctx() { return current && current != root ? &current->ctx : nullptr; }

void release_thread_fiber() {
    if (!root) return;
    std::lock_guard guard(lock);
    fibers.erase(root->guest);
    current = root = nullptr;
}

void exit_to_thread_root() {
    if (!current || current == root) return;
    lock.lock();
    current->done = true;
    root->exiting = true;
    transfer(&current->ctx, root);
    std::abort();
}
} // namespace posix

void install_fiber_hle() {
    const struct { const char* name; HleFn fn; } handlers[] = {
        {fiber_symbols::initialize_fiber, initialize}, {fiber_symbols::finalize_fiber, finalize},
        {fiber_symbols::switch_to_fiber, switch_to}, {fiber_symbols::get_current_fiber, get_current},
    };
    for (const auto& h : handlers) {
        hle_register(h.name, h.fn);
        module_override_symbol(h.name);
        if (const auto addr = nxmodule_find_export(h.name)) fn_register(addr, h.fn);
    }
}

void fiber_dump(void (*cb)(void*, uint64_t, uint64_t, uint64_t, uint64_t, int), void* user) {
    std::lock_guard guard(lock);
    for (const auto& [id, f] : fibers)
        cb(user, id, f->entry, f->saved_lr, f->saved_sp, f->done ? 2 : f->started ? 1 : 0);
}
} // namespace nxrt
