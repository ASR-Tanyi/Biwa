// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

// What the host's system says of its user.

namespace biwa::window {

// The folder for what the user sets for all games: %APPDATA%\Biwa on Windows, $XDG_CONFIG_HOME/biwa
// (or ~/.config/biwa) elsewhere; none when the environment names no such folder.
std::optional<std::filesystem::path> GlobalConfigFolder();

// A language the user reads, as the host names it: "zh", and the last of what follows it, "CN" of
// zh-Hans-CN or "Hans" of zh-Hans (empty for nothing).
struct Locale {
    std::string language;
    std::string country;
};
// Those the user prefers, the first the most.
std::vector<Locale> PreferredLocales();

}  // namespace biwa::window
