// SPDX-License-Identifier: GPL-3.0-or-later
#include "nvn_impl.h"
#include "nvn_texture_layout.h"
#include <cstring>

namespace nxrt::nvn {
namespace {
// ---- builder queries that need the layout (the rest of the builder is in api_texture_builder.cpp) -----------------------
size_t nvnTextureBuilderGetStorageSize(const NVNtextureBuilder* builder) {
    if (!builder) return 0;
    const be::TexLayout L = be::compute_texture_layout(decode(builder));
    return L.valid ? static_cast<size_t>(L.storage_size) : 0;
}

size_t nvnTextureBuilderGetStorageAlignment(const NVNtextureBuilder* builder) {
    if (!builder) return 0;
    const be::TexLayout L = be::compute_texture_layout(decode(builder));
    return L.valid ? static_cast<size_t>(L.alignment) : 0;
}

NVNstorageClass nvnTextureBuilderGetStorageClass(const NVNtextureBuilder* builder) {
    (void)builder;
    return 0;
}

void nvnTextureBuilderGetSparseTileLayout(const NVNtextureBuilder* builder, NVNtextureSparseTileLayout* layout) {
    if (!builder) {
        if (layout) std::memset(layout, 0, sizeof *layout);
        return;
    }
    be::fill_sparse_layout(decode(builder), layout);
}

size_t nvnTextureBuilderGetZCullStorageSize(const NVNtextureBuilder* builder) {
    (void)builder;
    return 0;
}

}  // namespace

void register_api_texture_layout() {
    NVN_REG(nvnTextureBuilderGetStorageSize);
    NVN_REG(nvnTextureBuilderGetStorageAlignment);
    NVN_REG(nvnTextureBuilderGetStorageClass);
    NVN_REG(nvnTextureBuilderGetSparseTileLayout);
    NVN_REG(nvnTextureBuilderGetZCullStorageSize);
}
}  // namespace nxrt::nvn
