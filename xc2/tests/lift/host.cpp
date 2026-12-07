// SPDX-License-Identifier: GPL-3.0-or-later
#include <nxrecomp/ctx.h>
#include <cstdio>
#include <filesystem>
#include "../../../third_party/fefw-recomp/runtime/src/services/fs_volume.h"
#include "nxrt/dispatch.h"
#include "nxrt/flat_dispatch.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"
#include "nxrt/kernel.h"

extern "C" const NxModule nxmod_sample;
extern "C" const uint32_t nxmod_sample_abi;

static bool check_lifted_blr(uint64_t entry) {
    alignas(16) uint64_t pair[2] = {1, 1}, stack[2] = {};
    Ctx regs{};
    regs.x[31] = reinterpret_cast<uintptr_t>(stack + 2);
    auto call = [&](uint64_t target, uint64_t argument, uint64_t expected) {
        regs.x[0] = argument;
        regs.x[10] = target;
        nxrt::dispatch_call(&regs, entry);
        return regs.x[0] == expected && regs.x[31] == reinterpret_cast<uintptr_t>(stack + 2);
    };
    // update_pair is the other lifted function in this two-function ELF.
    const FnEntry& target = nxmod_sample.fns[nxmod_sample.fns[0].addr == entry ? 1 : 0];
    if (nxrt::main_flat_function(target.addr) != target.fn ||
        !call(target.addr, reinterpret_cast<uintptr_t>(pair), 2)) return false;
    auto replacement = +[](Ctx* ctx) { ctx->x[0] += 20; };
    nxrt::fn_register(target.addr, replacement);
    if (nxrt::main_flat_function(target.addr) != replacement || !call(target.addr, 7, 28)) return false;
    nxrt::fn_register(target.addr, target.fn);
    constexpr uint64_t sdk_target = 0x7500000040ull;
    nxrt::fn_register(sdk_target, replacement);
    const uint64_t hle = nxrt::hle_register("synthetic_blr", [](Ctx* ctx) { ctx->x[0] += 30; });
    return !nxrt::main_flat_function(sdk_target) && call(sdk_target, 8, 29) &&
           hle && !nxrt::main_flat_function(hle) && call(hle, 9, 40);
}

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    if (nxmod_sample_abi != NXRECOMP_ABI_VERSION || nxmod_sample.nfns != 2) {
        std::fputs("Expected two lifted functions with the runtime ABI\n", stderr);
        return 1;
    }
    namespace mem = nxrt::mem;
    constexpr uint64_t size = mem::kAllocGranularity;
    if (!mem::heap_create(2 * size) || !mem::heap_commit(size, size)) {
        std::perror("create guest heap");
        return 1;
    }
    const uint64_t alias = mem::heap_alias(size, size);
    if (!alias) {
        std::perror("map guest heap alias");
        return 1;
    }
    auto* pair = reinterpret_cast<uint64_t*>(mem::kHeapBase + size);
    pair[0] = 17;
    pair[1] = 7;
    std::string error;
    // Mount the directory as the guest sees it, then load the bytes returned by its file service.
    namespace fs = nxrt::services::fs;
    const auto path = std::filesystem::absolute(argv[1]);
    fs::Volume volume(path.parent_path().string(), false, true, 0);
    std::shared_ptr<fs::VFile> file;
    if (!volume.ok() || volume.open_file("/" + path.filename().string(), fs::kModeRead, &file)) return 1;
    int64_t file_size = 0;
    if (file->get_size(&file_size) || file_size <= 0) return 1;
    std::vector<uint8_t> bytes(static_cast<size_t>(file_size));
    uint64_t got = 0;
    if (file->read(0, bytes.data(), bytes.size(), &got) || got != bytes.size()) return 1;
    auto* image = nxrt::module_load_memory(bytes.data(), bytes.size(), {}, &error);
    if (!image || !nxrt::module_link_all() || nxrt::module_register_nxmodule(image, &nxmod_sample) != 2) {
        std::fprintf(stderr, "Loading lifted guest: %s\n", error.c_str());
        return 1;
    }
    if (!check_lifted_blr(image->entry())) {
        std::fputs("Lifted BLR failed for a main, replacement, SDK or HLE target\n", stderr);
        return 1;
    }
    namespace kernel = nxrt::kernel;
    if (!kernel::main_thread_adopt(size)) return 1;
    kernel::ThreadParams params{};
    params.entry = image->entry();
    params.arg = alias;
    const auto stack = mem::alloc_kernel(size);
    if (!stack) return 1;
    params.stack_top = stack + size;
    const auto handle = kernel::thread_create(params);
    auto thread = kernel::handle_as<kernel::KThread>(handle);
    if (!thread || thread->tls == kernel::current_thread()->tls) return 1;
    auto& ctx = thread->ctx;
    const float left[] = {1.75f, -2.25f, 4.0f, 0.5f};
    const float right[] = {2.0f, 4.0f, 0.5f, -2.0f};
    memcpy(ctx.v[0].f, left, sizeof(left));
    memcpy(ctx.v[1].f, right, sizeof(right));
    if (kernel::thread_start(handle) != kernel::kOk || !kernel::thread_join(handle, 5000)) return 1;
    if (ctx.x[8] != handle || ctx.x[9] != ctx.tpidr) {
        std::fputs("Lifted guest read an incorrect thread handle or TLS pointer\n", stderr);
        return 1;
    }
    // Truncated lane products sum to -5. The guest stores (12, 7 ^ 12).
    if (pair[0] != 12 || pair[1] != 11 || ctx.x[0] != 23) {
        std::fprintf(stderr, "Got pair (%llu, %llu) and return %llu; expected (12, 11) and 23\n",
                     (unsigned long long)pair[0], (unsigned long long)pair[1], (unsigned long long)ctx.x[0]);
        return 1;
    }
    if (!mem::heap_alias_unmap(alias) || !mem::protect(mem::kHeapBase + size, size, mem::Prot::R)) return 1;
    const auto base = mem::kHeapBase + size;
    const auto page = mem::protection_page_size();
    const bool can_split = mem::protect(base, mem::kPage, mem::Prot::RW);
    if (can_split != (page == mem::kPage) || !mem::protect(base, page, mem::Prot::RW)) return 1;
    if (!mem::heap_decommit(size, size) || mem::is_mapped(base, 1) || mem::is_mapped(alias, 1)) return 1;
    kernel::main_thread_release();
    kernel::kernel_reset();
    nxrt::modules_unload_all();
    mem::shutdown();
    return 0;
}
