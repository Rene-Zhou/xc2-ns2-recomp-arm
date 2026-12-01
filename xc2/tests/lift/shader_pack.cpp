// SPDX-License-Identifier: GPL-3.0-or-later
#include "nvn_shaders.h"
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

int main() {
    auto pattern = (fs::temp_directory_path() / "xc2-shader-pack-XXXXXX").string();
    if (!mkdtemp(pattern.data())) return 1;
    const bool ok = run(pattern);
    fs::remove_all(pattern);
    return ok ? 0 : 1;
}
