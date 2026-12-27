// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "settings.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <system_error>
#include <utility>
#include <vector>

#include "biwa/core/file.h"
#include "biwa/rt/system.h"

namespace biwa::rt {
namespace {

// The languages of a NACP's bits, from the lowest.
constexpr std::array<std::string_view, 16> kNacpLanguages = {"en-US", "en-GB",   "ja",      "fr",    "de", "es-419",
                                                             "es",    "it",      "nl",      "fr-CA", "pt", "ru",
                                                             "ko",    "zh-Hant", "zh-Hans", "pt-BR"};
constexpr std::size_t kNacpSize = 0x4000;
constexpr std::size_t kNacpSupportedLanguages = 0x302C;

// The language's own name in a code: "zh" of "zh-Hans".
std::string_view Base(std::string_view code) { return code.substr(0, code.find('-')); }

}  // namespace

bool IsLanguage(std::string_view language) {
    return language == kAutoLanguage || std::ranges::contains(kLanguageCodes, language);
}

Status ApplySettings(const Json& json, const std::filesystem::path& folder, Settings& base) {
    if (!json.is_object()) {
        return Fail(Errc::kCorrupt, "not a JSON object");
    }
    Settings settings = base;
    for (const auto& [key, value] : json.items()) {
        if (key == "version") {
            if (value != 1) {
                return Failf(Errc::kCorrupt, "version {}, not 1", value.dump());
            }
        } else if (!value.is_string()) {
            return Failf(Errc::kCorrupt, "\"{}\" is not a text", key);
        } else if (const auto text = value.get<std::string>(); key == "language") {
            if (!IsLanguage(text)) {
                return Failf(Errc::kCorrupt, "\"{}\" is no language of the console's", text);
            }
            settings.language = text;
        } else if (key == "mode") {
            if (text != "docked" && text != "handheld") {
                return Failf(Errc::kCorrupt, "\"{}\" is no mode: docked or handheld", text);
            }
            settings.docked = text == "docked";
        } else if (key == "fonts") {
            settings.fonts = folder / std::filesystem::path(std::u8string(text.begin(), text.end()));
        } else {
            return Failf(Errc::kCorrupt, "\"{}\" is no setting", key);
        }
    }
    base = std::move(settings);
    return {};
}

Result<Settings> LoadSettings(const std::optional<std::filesystem::path>& global_folder,
                              const std::filesystem::path& work) {
    Settings settings;
    std::error_code error;
    if (global_folder && std::filesystem::is_directory(*global_folder / "fonts", error)) {
        settings.fonts = *global_folder / "fonts";
    }
    for (const std::optional<std::filesystem::path>& folder : {global_folder, std::optional(work)}) {
        if (!folder || !std::filesystem::exists(*folder / "settings.json", error)) {
            continue;
        }
        const std::filesystem::path path = *folder / "settings.json";
        const Result<Json> json = ReadJson(path);
        if (!json) {
            return std::unexpected(json.error());
        }
        if (const Status applied = ApplySettings(*json, *folder, settings); !applied) {
            const std::u8string name = path.u8string();
            return Failf(Errc::kCorrupt, "{}: {}", std::string(name.begin(), name.end()), applied.error().message());
        }
    }
    return settings;
}

std::string_view LanguageFor(std::span<const window::Locale> locales) {
    for (const auto& [language, country] : locales) {
        const auto in = [&](std::initializer_list<std::string_view> places) {
            return std::ranges::contains(places, country);
        };
        if (language == "zh") {
            return in({"Hant", "TW", "HK", "MO"}) ? "zh-Hant" : "zh-Hans";
        }
        if (language == "en") {
            return country.empty() || in({"US", "CA", "PH"}) ? "en-US" : "en-GB";
        }
        if (language == "fr" && in({"CA"})) {
            return "fr-CA";
        }
        if (language == "es" && !country.empty() && !in({"ES"})) {
            return "es-419";
        }
        if (language == "pt" && in({"BR"})) {
            return "pt-BR";
        }
        if (const auto* const code = std::ranges::find(kLanguageCodes, language); code != kLanguageCodes.end()) {
            return *code;
        }
    }
    return kDefaultLanguage;
}

std::string_view GameLanguage(std::string_view console, std::uint32_t supported) {
    // zh-CN and zh-TW are older names of the scripts'.
    const std::string_view wanted = console == "zh-CN" ? "zh-Hans" : console == "zh-TW" ? "zh-Hant" : console;
    const auto has = [&](std::string_view code) {
        const auto* const at = std::ranges::find(kNacpLanguages, code);
        return at != kNacpLanguages.end() && (supported >> (at - kNacpLanguages.begin()) & 1U) != 0;
    };
    if ((supported & 0xFFFFU) == 0 || has(wanted)) {
        return wanted;
    }
    for (const std::string_view code : kNacpLanguages) {  // the language as written or spoken elsewhere
        if (Base(code) == Base(wanted) && has(code)) {
            return code;
        }
    }
    return *std::ranges::find_if(kNacpLanguages, has);  // English first
}

std::uint32_t SupportedLanguages(const std::filesystem::path& work) {
    const Result<std::vector<std::byte>> nacp = ReadFileBytes(work / "control" / "control.nacp");
    std::uint32_t supported = 0;
    if (nacp && nacp->size() == kNacpSize) {
        std::memcpy(&supported, nacp->data() + kNacpSupportedLanguages, sizeof supported);
    }
    return supported;
}

}  // namespace biwa::rt
