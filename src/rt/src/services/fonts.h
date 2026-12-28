// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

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

// The font the runtime carries, for the types `fonts` has none for. It lacks Chinese, Japanese and
// Korean, and a game shows a character its fonts lack as whatever its text library makes of it
// (another letter, say). So where the user has no font at all, those characters are an empty square
// as wide as they are (WithSquares); with one, which may have them, they are left to it.
std::span<const std::byte> StandIn(const SharedFonts& fonts);

// The TrueType font `font` with the characters of the East Asian scripts it lacks shown as its
// U+25A1, a white square, and the ideographic space as its em space: another character map (cmap,
// format 12) at its end, in place of its maps of all of Unicode. As it is where it has none.
std::vector<std::byte> WithSquares(std::span<const std::byte> font);

// Whether a language is written with characters the stand-in font lacks and `fonts` has none for.
bool LacksFont(std::string_view language, const SharedFonts& fonts);

}  // namespace biwa::rt::services
