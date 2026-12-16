// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <dlfcn.h>
#include <memory>
#include <string>

namespace nxrt::gfx::detail {

struct OverlayFace {
    std::string file;
    int index = 0;
};

// Fontconfig is optional both when building a kit and on the system running it.
// Resolve the libfontconfig.so.1 API without requiring development headers.
inline OverlayFace match_overlay_face(const char* library = "libfontconfig.so.1") {
    std::unique_ptr<void, decltype(&dlclose)> lib(dlopen(library, RTLD_LAZY | RTLD_LOCAL), dlclose);
    if (!lib) return {};
    struct Pattern;
    struct Config;
    struct CharSet;
    using Byte = unsigned char;
    constexpr int match_pattern = 0, result_match = 0;
    const auto parse = reinterpret_cast<Pattern* (*)(const Byte*)>(dlsym(lib.get(), "FcNameParse"));
    const auto destroy = reinterpret_cast<void (*)(Pattern*)>(dlsym(lib.get(), "FcPatternDestroy"));
    const auto substitute = reinterpret_cast<int (*)(Config*, Pattern*, int)>(dlsym(lib.get(), "FcConfigSubstitute"));
    const auto defaults = reinterpret_cast<void (*)(Pattern*)>(dlsym(lib.get(), "FcDefaultSubstitute"));
    const auto match = reinterpret_cast<Pattern* (*)(Config*, Pattern*, int*)>(dlsym(lib.get(), "FcFontMatch"));
    const auto get_string = reinterpret_cast<int (*)(const Pattern*, const char*, int, Byte**)>(dlsym(lib.get(), "FcPatternGetString"));
    const auto get_int = reinterpret_cast<int (*)(const Pattern*, const char*, int, int*)>(dlsym(lib.get(), "FcPatternGetInteger"));
    const auto get_chars = reinterpret_cast<int (*)(const Pattern*, const char*, int, CharSet**)>(dlsym(lib.get(), "FcPatternGetCharSet"));
    const auto has = reinterpret_cast<int (*)(const CharSet*, unsigned)>(dlsym(lib.get(), "FcCharSetHasChar"));
    if (!parse || !destroy || !substitute || !defaults || !match || !get_string || !get_int || !get_chars || !has)
        return {};

    using OwnedPattern = std::unique_ptr<Pattern, decltype(destroy)>;
    constexpr auto request = "sans-serif:lang=zh-cn:charset=41 8bbe 7f6e:outline=true";
    OwnedPattern query(parse(reinterpret_cast<const Byte*>(request)), destroy);
    if (!query || !substitute(nullptr, query.get(), match_pattern)) return {};
    defaults(query.get());
    int result = 0;
    OwnedPattern font(match(nullptr, query.get(), &result), destroy);
    // A best-effort match may be Latin-only. Require both menu scripts.
    Byte* file = nullptr;
    CharSet* chars = nullptr;
    int index = 0;
    if (!font || result != result_match ||
        get_string(font.get(), "file", 0, &file) != result_match || !file ||
        get_int(font.get(), "index", 0, &index) != result_match || index < 0 ||
        get_chars(font.get(), "charset", 0, &chars) != result_match || !chars ||
        !has(chars, 'A') || !has(chars, 0x8bbe) || !has(chars, 0x7f6e)) return {};

    // Fontconfig can return web or bitmap fonts that the atlas cannot open.
    const std::string path(reinterpret_cast<const char*>(file));
    if (!path.ends_with(".ttc") && !path.ends_with(".otc") && !path.ends_with(".ttf") && !path.ends_with(".otf"))
        return {};
    // FreeType packs named variable-font instances in the upper bits. ImGui
    // takes just the face number within the collection.
    return {path, index & 0xffff};
}

// Standard Noto Sans CJK collections order faces JP, KR, SC, TC, HK.
template <class Load>
bool load_linux_overlay_face(const OverlayFace& preferred, Load load) {
    if (!preferred.file.empty() && load(preferred.file.c_str(), preferred.index)) return true;
    for (const char* file : {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
                             "/usr/share/fonts/google-noto-sans-cjk-fonts/NotoSansCJK-Regular.ttc",
                             "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
                             "/usr/share/fonts/noto/NotoSansCJK-Regular.ttc"}) {
        if (load(file, 2)) return true;
    }
    return false;
}

}  // namespace nxrt::gfx::detail
