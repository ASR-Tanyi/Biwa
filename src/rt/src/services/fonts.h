// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>

#include "biwa/core/error.h"
#include "biwa/rt/system.h"

namespace biwa::rt::services {

// The shared memory of pl:u, which the SDK maps whole: all the fonts there are fit in it.
inline constexpr std::size_t kFontMemorySize = 0x1100000;
// Before each font in it: a marker, and the font's size.
inline constexpr std::size_t kFontHeaderSize = 8;

// The user's own fonts, for the console's: each file of `folder` that there is, named after the font
// type it is for (kFontFiles) with .ttf, .otf or .bfttf (as a console's fonts are kept: decoded).
// Errors name the file: not a font, a collection of fonts, or more of them than the memory holds.
inline constexpr std::array<std::string_view, kFontTypes> kFontFiles = {
    "FontStandard", "FontChineseSimplified", "FontExtendedChineseSimplified", "FontChineseTraditional",
    "FontKorean",   "FontNintendoExtended"};
Result<SharedFonts> LoadFonts(const std::filesystem::path& folder);

// The font types a language's text looks in, the first first: its own script's, then the standard
// one, then the others by type.
std::array<std::uint32_t, kFontTypes> FontPriority(std::string_view language);

// Whether a language is written with characters the stand-in font lacks and `fonts` has none for.
bool LacksFont(std::string_view language, const SharedFonts& fonts);

}  // namespace biwa::rt::services
