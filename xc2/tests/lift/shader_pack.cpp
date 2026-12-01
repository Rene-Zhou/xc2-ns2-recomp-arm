// SPDX-License-Identifier: GPL-3.0-or-later
#include "nvn_shaders.h"
#include "nvn_impl.h"
#include "nxrt/nvn.h"
#include <array>
#include <cstring>
#include "nxrt/config.h"
#include <chrono>
#include <cstdlib>
#include <unistd.h>
#include <filesystem>
#include <fstream>
#include <thread>

namespace {
using namespace nxrt::nvn::be;
namespace fs = std::filesystem;
struct ShaderBlob { const uint32_t* words; size_t bytes; };
#include "mask_clear_shaders.inc"

bool build(const fs::path& dir, const fs::path& order, const std::string& hash) {
    std::ofstream(order) << hash << '\n';
    ShaderCache cache;
    if (!cache.open(dir.string())) return false;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!fs::exists(dir.parent_path() / "spirv.preload.pack.new")) {
        if (std::chrono::steady_clock::now() >= until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

// Use the same bootstrap thunk as a lifted SDK client. This block exists only in guest memory.
bool capture_program(const fs::path& root) {
    using namespace nxrt::nvn;
    const auto out = root / "missing";
    nxrt::config_set("nvn", "dump_missing", out.c_str());
    nxrt::config_set("nvn", "shader_cache", (root / "spirv").c_str());
    install();
    register_api_program();
    abi::Caller<uint64_t(const char*)> lookup(nxrt::hle_address("nvnBootstrapLoader"));
    abi::Caller<NVNboolean(NVNprogram*, NVNdevice*)> init(lookup("nvnProgramInitialize"));
    abi::Caller<NVNboolean(NVNprogram*, int, const NVNshaderData*)> set(lookup("nvnProgramSetShaders"));
    abi::Caller<void(NVNprogram*)> finish(lookup("nvnProgramFinalize"));
    NVNprogram program{};
    if (!init || !set || !finish || !init(&program, nullptr)) return false;
    // SM86 EXIT, 16 bytes. NVN2 control layout, compute stage, one invocation.
    const std::array<uint32_t, 4> code{0x794d, 0, 7u << 23, 0};
    std::array<uint32_t, 0xd8 / 4> control{};
    control[0] = kShaderControlMagic;
    control[1] = 201;
    control[0x30 / 4] = sizeof control;
    control[0x38 / 4] = control[0x44 / 4] = sizeof code;
    control[0x54 / 4] = 5u << 16;
    control[0x58 / 4] = control[0x5c / 4] = control[0x60 / 4] = 1;
    NVNshaderData data{};
    data.data = reinterpret_cast<uint64_t>(code.data());
    data.control = control.data();
    set(&program, 1, &data);
    set(&program, 1, &data);
    finish(&program);
    const auto hash = shader_hash(reinterpret_cast<const uint8_t*>(code.data()), sizeof code);
    std::array<uint32_t, 4> got_code{};
    decltype(control) got_control{};
    std::ifstream manifest(out / "manifest.tsv");
    std::string header, row, extra;
    return std::ifstream(out / ("code_" + hash + ".bin"), std::ios::binary)
               .read(reinterpret_cast<char*>(got_code.data()), sizeof got_code) && got_code == code &&
           std::ifstream(out / ("ctrl_" + hash + ".bin"), std::ios::binary)
               .read(reinterpret_cast<char*>(got_control.data()), sizeof got_control) && got_control == control &&
           std::getline(manifest, header) && std::getline(manifest, row) && row.find(hash) != std::string::npos &&
           !std::getline(manifest, extra);
}

bool run(const fs::path& root) {
    const auto dir = root / "spirv";
    fs::create_directory(dir);
    const auto order = root / "order.txt";
    nxrt::config_set("nvn", "shader_order", order.c_str());
    const ShaderBlob shaders[] = {kMaskClearVertBlob, kMaskClearFrag[0][0]};
    std::ofstream index(dir / "results.tsv");
    index << "hash\tresources\n";
    std::vector<std::string> hashes;
    for (const auto& shader : shaders) {
        auto hash = shader_hash(reinterpret_cast<const uint8_t*>(shader.words), static_cast<uint32_t>(shader.bytes));
        std::ofstream(dir / (hash + ".spv"), std::ios::binary).write(reinterpret_cast<const char*>(shader.words), shader.bytes);
        index << hash << "\t\n";
        hashes.push_back(hash);
    }
    index.close();
    if (!build(dir, order, hashes[0])) return false;
    fs::remove(dir / (hashes[0] + ".spv"));
    if (!build(dir, order, hashes[1])) return false;
    fs::remove(dir / (hashes[1] + ".spv"));
    {
        ShaderCache cache;
        if (!cache.open(dir.string()) || !cache.load_stub(hashes[0]) || !cache.load_stub(hashes[1])) return false;
    }
    std::ofstream(root / "spirv.preload.pack.new", std::ios::binary) << "interrupted";
    ShaderCache recovered;
    return recovered.open(dir.string()) && recovered.load_stub(hashes[0]) && recovered.load_stub(hashes[1]);
}
}

bool shader_pack_recovery(const std::filesystem::path& root);

int main() {
    auto pattern = (fs::temp_directory_path() / "xc2-shader-pack-XXXXXX").string();
    if (!mkdtemp(pattern.data())) return 1;
    const bool ok = run(pattern) && shader_pack_recovery(pattern) && capture_program(pattern);
    fs::remove_all(pattern);
    return ok ? 0 : 1;
}
