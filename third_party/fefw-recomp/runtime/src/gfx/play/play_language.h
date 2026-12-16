// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "nxrt/services.h"

namespace nxrt::play {

// The menu edits the next launch's preference. Only the title profile knows
// which locales the game accepts and whether an explicit override is active.
struct GameLanguageChoices {
    using Lang = services::Language;
    static constexpr int capacity = static_cast<int>(Lang::Count) + 2;
    const char* zh[capacity] = {"自动（跟随系统）"};
    const char* en[capacity] = {"Auto (system)"};
    const char* keys[capacity] = {""};
    int count = 1;
    int selected = 0;

    GameLanguageChoices(const services::TitleProfile& title, const std::string& saved) {
        const auto supported = [&](Lang lang) {
            return (title.supported_languages & (1u << static_cast<uint32_t>(lang))) != 0;
        };
        Lang pick = title.language_override ? title.language : services::title_language(saved, title.supported_languages);
        // Some profiles advertise both the legacy and modern codes for the same script.
        const Lang hans = supported(Lang::SimplifiedChinese) ? Lang::SimplifiedChinese : Lang::Chinese;
        const Lang hant = supported(Lang::TraditionalChinese) ? Lang::TraditionalChinese : Lang::Taiwanese;
        if (pick == Lang::Chinese) pick = hans;
        if (pick == Lang::Taiwanese) pick = hant;
        const auto add = [&](Lang lang, const char* chinese, const char* english) {
            if (!supported(lang)) return;
            if (pick == lang) selected = count;
            zh[count] = chinese;
            en[count] = english;
            keys[count++] = services::language_name(lang);
        };
        add(hans, "简体中文", "Simplified Chinese");
        add(hant, "繁体中文", "Traditional Chinese");
        add(Lang::Japanese, "日语", "Japanese");
        add(Lang::AmericanEnglish, "英语（美国）", "English (US)");
        add(Lang::BritishEnglish, "英语（英国）", "English (UK)");
        add(Lang::French, "法语", "French");
        add(Lang::CanadianFrench, "法语（加拿大）", "French (Canada)");
        add(Lang::German, "德语", "German");
        add(Lang::Italian, "意大利语", "Italian");
        add(Lang::Spanish, "西班牙语", "Spanish");
        add(Lang::LatinAmericanSpanish, "西班牙语（拉美）", "Spanish (Latin America)");
        add(Lang::Korean, "韩语", "Korean");
        add(Lang::Dutch, "荷兰语", "Dutch");
        add(Lang::Portuguese, "葡萄牙语", "Portuguese");
        add(Lang::BrazilianPortuguese, "葡萄牙语（巴西）", "Portuguese (Brazil)");
        add(Lang::Russian, "俄语", "Russian");
        if (!selected && (title.language_override || !saved.empty())) {
            // Preserve a manually edited or unsupported value until the player deliberately changes it.
            selected = count;
            zh[count] = "不支持的设置";
            en[count++] = "Unsupported";
        }
    }
};

}  // namespace nxrt::play
