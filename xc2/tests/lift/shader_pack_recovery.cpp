// SPDX-License-Identifier: GPL-3.0-or-later
#include "nvn_shaders.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {
namespace fs = std::filesystem;
using nxrt::nvn::be::ShaderCache;

std::string bytes(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

template<class T> T field(const std::string& file, size_t pos) {
    T value;
    std::memcpy(&value, file.data() + pos, sizeof value);
    return value;
}
}

// run() in shader_pack.cpp has built an active v1 pack with two different shaders and removed both loose files.
bool shader_pack_recovery(const std::filesystem::path& root) {
    const auto dir = root / "spirv", pack = root / "spirv.preload.pack", next = root / "spirv.preload.pack.new";
    const std::string active = bytes(pack);
    constexpr size_t header = 32, record = 40;
    if (active.size() < header || field<uint32_t>(active, 12) != 2) return false;
    const auto index = field<uint64_t>(active, 16);
    if (index < header || index > active.size() || active.size() - index != 2 * record) return false;
    const std::string first = active.substr(index, 16), second = active.substr(index + record, 16);
    if (fs::exists(dir / (first + ".spv")) || fs::exists(dir / (second + ".spv"))) return false;
    auto preserves = [&](const std::string& candidate) {
        std::ofstream(next, std::ios::binary).write(candidate.data(), candidate.size());
        ShaderCache cache;
        return cache.open(dir.string()) && cache.load_stub(first) && cache.load_stub(second) && bytes(pack) == active;
    };

    // Both index entries are well formed; removing one would discard a pack-only shader.
    std::string reduced = active.substr(0, active.size() - record);
    const uint32_t one = 1;
    std::memcpy(reduced.data() + 12, &one, sizeof one);
    if (!preserves(reduced)) return false;

    // Keep the complete index while breaking the zstd frame magic.
    std::string damaged = active;
    const auto frame = field<uint64_t>(active, index + 24);
    if (frame >= index) return false;
    damaged[frame] ^= 0xff;
    if (!preserves(damaged)) return false;

    // Redirect the first current shader to the other shader's intact zstd frame, keeping its ID and TSV row.
    std::string wrong_module = active;
    std::memcpy(wrong_module.data() + index + 24, active.data() + index + record + 24, 16);
    if (!preserves(wrong_module)) return false;

    // A new translation on disk changes its results.tsv row. Its stale frame no longer pins the old pack.
    {
        ShaderCache cache;
        if (!cache.open(dir.string())) return false;
        const auto* shader = cache.load_stub(second);
        if (!shader) return false;
        const std::string original(reinterpret_cast<const char*>(shader->spirv.data()), shader->spirv.size() * sizeof(uint32_t));
        const auto loose = dir / (second + ".spv");
        if (!cache.export_for_sampler_retype(second) || bytes(loose) != original || fs::exists(dir / (first + ".spv"))) return false;
        std::ofstream(loose, std::ios::binary) << "newer translation";
        if (!cache.export_for_sampler_retype(second) || bytes(loose) != "newer translation") return false;
        std::ofstream(loose, std::ios::binary).write(original.data(), original.size());
    }
    std::string results = bytes(dir / "results.tsv");
    const auto row = results.find("\n" + second + "\t");
    if (row == std::string::npos) return false;
    const auto end = results.find('\n', row + 1);
    if (end == std::string::npos) return false;
    results.insert(end, "\tupdated");
    std::ofstream(dir / "results.tsv", std::ios::binary) << results;
    std::ofstream(next, std::ios::binary).write(reduced.data(), reduced.size());
    ShaderCache updated;
    return updated.open(dir.string()) && updated.load_stub(first) && updated.load_stub(second) && bytes(pack) == reduced;
}
