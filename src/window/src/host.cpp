// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/window/host.h"

#include <SDL.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace biwa::window {
namespace {

// The folder an environment variable names.
std::optional<std::filesystem::path> FolderIn(const char* variable) {
    const char* const value = SDL_getenv(variable);
    if (value == nullptr || *value == '\0') {
        return std::nullopt;
    }
    const std::string_view text = value;
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

}  // namespace

std::optional<std::filesystem::path> GlobalConfigFolder() {
#ifdef _WIN32
    if (const auto appdata = FolderIn("APPDATA")) {
        return *appdata / "Biwa";
    }
#else
    if (const auto config = FolderIn("XDG_CONFIG_HOME")) {
        return *config / "biwa";
    }
    if (const auto home = FolderIn("HOME")) {
        return *home / ".config" / "biwa";
    }
#endif
    return std::nullopt;
}

std::vector<Locale> PreferredLocales() {
    std::vector<Locale> locales;
    const std::unique_ptr<SDL_Locale, decltype(&SDL_free)> list(SDL_GetPreferredLocales(), SDL_free);
    for (const SDL_Locale* at = list.get(); at != nullptr && at->language != nullptr; ++at) {
        locales.push_back({.language = at->language, .country = at->country != nullptr ? at->country : ""});
    }
    return locales;
}

}  // namespace biwa::window
