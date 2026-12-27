// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "biwa/core/error.h"
#include "biwa/core/json.h"
#include "biwa/window/host.h"

namespace biwa::rt {

// What the user sets of the console (docs/design/05-runtime-os.md, "Settings"): a file for all games
// (settings.json in window::GlobalConfigFolder), the game's (<work>/settings.json) on top, and the
// command line on top of both.
struct Settings {
    // The console's language: "auto", the host's, or one of kLanguageCodes.
    std::string language = "auto";
    // On the television, or in the hands: games draw at a lower resolution there.
    bool docked = true;
    // The folder with the user's own system fonts (services/fonts.h), if there is one.
    std::optional<std::filesystem::path> fonts;
    friend bool operator==(const Settings&, const Settings&) = default;
};

inline constexpr std::string_view kAutoLanguage = "auto";
// Whether a language setting is "auto" or a code the console has.
bool IsLanguage(std::string_view language);

// The file's form: {"version": 1, "language": "zh-Hans", "mode": "handheld", "fonts": "<folder>"}, each
// replacing `base`'s where it is there (a relative folder is the file's own folder's, `folder`).
// Errc::kCorrupt names what it cannot read.
Status ApplySettings(const Json& json, const std::filesystem::path& folder, Settings& base);
// The defaults, then the files that exist. The fonts by default are in <global folder>/fonts, if it
// exists. Errc::kCorrupt names the file that is wrong.
Result<Settings> LoadSettings(const std::optional<std::filesystem::path>& global_folder,
                              const std::filesystem::path& work);

// The console's language for the languages the host's user prefers: the first it has one for, or
// American English.
std::string_view LanguageFor(std::span<const window::Locale> locales);

// The language a game runs in: the console's if the game has it (`supported`, the NACP's bits; none
// set for a game that does not say), else the nearest it has, as the console chooses one for it.
std::string_view GameLanguage(std::string_view console, std::uint32_t supported);
// The languages the game says it has (control/control.nacp of the work folder), or 0.
std::uint32_t SupportedLanguages(const std::filesystem::path& work);

}  // namespace biwa::rt
