// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/xc2_modules.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/hooks.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"
#include "nxrt/svc.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>

extern "C" int xc2_rt_main(int argc, char** argv);

namespace {
namespace fs = std::filesystem;
constexpr uint64_t rtld = 0x7700000000, sdk = 0x7500000000;
constexpr uint32_t ok = 42;
std::string_view mode;

bool check_page(Ctx* c, uint64_t addr, uint32_t state, uint32_t perm) {
    struct { uint64_t addr, size; uint32_t state, attr, perm, refs[3]; } info{};
    c->x[0] = reinterpret_cast<uint64_t>(&info);
    c->x[2] = addr;
    nxrt::svc_dispatch(c, 6);
    return !c->x[0] && info.addr == addr && info.size == nxrt::mem::kPage
        && info.state == state && info.perm == perm;
}

void guest_entry(Ctx* c) {
    namespace mem = nxrt::mem;
    const bool defaults = mode == "defaults";
    auto path = [&](const char* key, const char* value) {
        return nxrt::config_get_str("fs", key) == fs::absolute(value).string();
    };
    bool config = nxrt::config_get_int("nvn", "gob_switch1") == (defaults ? 1 : 0)
        && nxrt::config_get_int("nvn", "present_interval_hz") == (defaults ? 30 : 60)
        && nxrt::config_get_int("process", "program_id") == (defaults ? 0x0100E95004038000LL : 123)
        && path("romfs", defaults ? "romfs" : mode == "cli" ? "cli-romfs" : "ini-romfs")
        && path("save_dir", defaults ? "save" : "env-save");
    bool pages = check_page(c, rtld, mem::kMemCode, 5) && check_page(c, rtld + 0x2000, mem::kMemCode, 1)
        && check_page(c, rtld + 0x3000, mem::kMemCodeData, 3);
    bool hooks = nx_hook_entry(c, rtld + 0x1470) == 1 && *reinterpret_cast<uint32_t*>(rtld + 0x3000) == 1
        && nx_spin_hook && nxrt::hle_lookup("_ZN2nn2os13LockBusyMutexEPNS0_13BusyMutexTypeE")
        && nxrt::hle_lookup("_ZN2nn5codec5video10InitializeEv") && nxrt::hle_lookup("_ZN2nn5codec5video8FinalizeEv")
        && nxrt::hle_lookup("_ZN2nn4nifm31HandleNetworkRequestErrorResultEv")
        && nxrt::hle_lookup("_ZN2nn4nifm17NetworkConnection31HandleNetworkRequestErrorResultEv")
        && nxrt::hle_lookup("_ZN2nn3hid6detail13GetNpadStatesEPiPNS0_16NpadFullKeyStateEiRKj");
    // The guest dynamic linker seals the 4 KiB data segment after setting the flag.
    c->x[0] = rtld + 0x3000;
    c->x[1] = mem::kPage;
    c->x[2] = 1;
    nxrt::svc_dispatch(c, 2);
    pages = !c->x[0] && pages && check_page(c, rtld + 0x3000, mem::kMemCodeData, 1);
    if (!(config && pages && hooks))
        std::fprintf(stderr, "boot checks: config=%d pages=%d hooks=%d\n", config, pages, hooks);
    c->x[0] = config && pages && hooks ? ok : 1;
}

// Each uncompressed segment contains four bytes. All three segment permissions
// share host page zero on Apple Silicon, with a 4 KiB guest hole after text.
void write_nso(const fs::path& path) {
    std::array<char, 0x10c> nso{};
    std::memcpy(nso.data(), "NSO0", 4);
    constexpr uint32_t offsets[] = {0, 0x2000, 0x3000};
    for (uint32_t i = 0; i < 3; ++i) {
        const uint32_t segment[] = {0x100 + i * 4, offsets[i], 4};
        std::memcpy(nso.data() + 0x10 + i * 16, segment, sizeof segment);
    }
    std::ofstream(path, std::ios::binary).write(nso.data(), nso.size());
}
}

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    mode = argv[1];
    fs::create_directories("exefs");
    write_nso("exefs/rtld");
    if (mode == "segments") {
        nxrt::svc_init();
        for (uint64_t base = 0x7000000000; base < nxrt::mem::kSdkBase; base += 1ull << 30) {
            if (!nxrt::mem::reserve_fixed(base, nxrt::mem::kAllocGranularity, "test range")) continue;
            if (!nxrt::mem::release_fixed(base)) return 1;
            if (!nxrt::module_load_nso_file("exefs/rtld", {.name="rtld", .base=base}) || !nxrt::module_link_all())
                return 1;
            Ctx c{};
            *reinterpret_cast<uint32_t*>(base + 0x3000) = 0x1234;
            const bool ok = check_page(&c, base, nxrt::mem::kMemCode, 5)
                && check_page(&c, base + 0x2000, nxrt::mem::kMemCode, 1)
                && check_page(&c, base + 0x3000, nxrt::mem::kMemCodeData, 3);
            c.x[0] = base + 0x3000;
            c.x[1] = nxrt::mem::kPage;
            c.x[2] = 1;
            nxrt::svc_dispatch(&c, 2);
            if (!ok || c.x[0] || !check_page(&c, base + 0x3000, nxrt::mem::kMemCodeData, 1)) return 1;
            if (*reinterpret_cast<uint32_t*>(base + 0x3000) != 0x1234) return 1;
            // Adjacent reprotectable blocks keep their distinct Horizon states.
            constexpr uint32_t alias_code_data = 9;
            nxrt::mem::vm_set(base + 0x2000, nxrt::mem::kPage, alias_code_data, 1);
            c.x[0] = base + 0x2000;
            c.x[1] = 2 * nxrt::mem::kPage;
            c.x[2] = 3;
            nxrt::svc_dispatch(&c, 2);
            return !c.x[0] && check_page(&c, base + 0x2000, alias_code_data, 3)
                && check_page(&c, base + 0x3000, nxrt::mem::kMemCodeData, 3) ? 0 : 1;
        }
        return 1;
    }
    write_nso("exefs/sdk");
    setenv("NXRT_HID_NPAD_HLE", "1", 1);
    if (mode != "defaults") {
        setenv("NXRT_INI", "custom.ini", 1);
        setenv("NXRT_FS_SAVE_DIR", fs::absolute("env-save").c_str(), 1);
        std::ofstream("custom.ini") << "[nvn]\ngob_switch1=0\npresent_interval_hz=60\n"
            "[process]\nprogram_id=123\n[fs]\nsave_dir=ini-save\nromfs=" << fs::absolute("ini-romfs").string() << '\n';
    }
    const FnEntry entry{rtld, guest_entry};
    const NxModule linker{.name="rtld", .index=0, .base=rtld, .text_end=rtld + 4, .fns=&entry, .nfns=1};
    const NxModule library{.name="sdk", .index=1, .base=sdk, .text_end=sdk + 4};
    const ModEntry modules[] = {{"rtld", &linker, &nxrt::kAbiVersion}, {"sdk", &library, &nxrt::kAbiVersion}};
    xc2_rt_set_modules(modules, 2);
    char program[] = "xc2_boot", exefs[] = "--exefs", folder[] = "exefs", romfs[] = "--romfs", cli[] = "cli-romfs";
    char* args[] = {program, exefs, folder, romfs, cli, nullptr};
    return xc2_rt_main(mode == "cli" ? 5 : 3, args) == ok ? 0 : 1;
}
