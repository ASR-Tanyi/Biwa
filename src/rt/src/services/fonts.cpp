// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "fonts.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "biwa/core/file.h"
#include "embedded.h"

namespace biwa::rt::services {
namespace {

constexpr std::uint32_t kStandard = 0;  // the font types
constexpr std::uint32_t kChineseSimplified = 1;
constexpr std::uint32_t kExtendedChineseSimplified = 2;
constexpr std::uint32_t kChineseTraditional = 3;
constexpr std::uint32_t kKorean = 4;

constexpr std::uint32_t kBfttfMagic = 0x36F81A1E;
constexpr std::uint32_t kBfttfKey = 0x49621806;

std::uint32_t BigEndian(std::span<const std::byte> bytes, std::size_t offset) {
    std::uint32_t value = 0;
    std::memcpy(&value, bytes.data() + offset, sizeof value);
    return std::endian::native == std::endian::little ? std::byteswap(value) : value;
}

// A BFTTF's font: after its magic and the font's size, each word XOR the key.
Result<std::vector<std::byte>> Decode(std::span<const std::byte> bfttf) {
    const std::uint32_t size = BigEndian(bfttf, 4) ^ kBfttfKey;
    if (size > bfttf.size() - kFontHeaderSize) {
        return Failf(Errc::kCorrupt, "a BFTTF of {} bytes for a font of {}", bfttf.size(), size);
    }
    std::vector<std::byte> font(bfttf.begin() + kFontHeaderSize, bfttf.begin() + kFontHeaderSize + size);
    for (std::size_t i = 0; i < font.size(); ++i) {
        font[i] ^= static_cast<std::byte>(kBfttfKey >> (24 - (8 * (i % 4))));
    }
    return font;
}

Result<std::vector<std::byte>> ReadFont(const std::filesystem::path& path) {
    Result<std::vector<std::byte>> font = ReadFileBytes(path);
    if (!font) {
        return font;
    }
    if (font->size() >= kFontHeaderSize && BigEndian(*font, 0) == kBfttfMagic) {
        font = Decode(*font);
        if (!font) {
            return font;
        }
    }
    const std::uint32_t magic = font->size() < 12 ? 0 : BigEndian(*font, 0);
    if (magic == 0x74746366) {  // "ttcf"
        return Fail(Errc::kUnsupported, "a collection of fonts, not one font");
    }
    if (magic != 0x00010000 && magic != 0x4F54544F) {  // TrueType, or "OTTO"
        return Fail(Errc::kCorrupt, "not a TrueType or OpenType font");
    }
    return font;
}

// The characters an East Asian text is written with, by their Unicode blocks, first to last: CJK's
// radicals, punctuation, kana, ideographs and what stands between them, Hangul's syllables, and the
// compatibility, vertical and full- and half-width forms.
constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 6> kEastAsian = {
    {{0x2E80, 0x2FFF}, {0x3001, 0x9FFF}, {0xAC00, 0xD7A3}, {0xF900, 0xFAFF}, {0xFE30, 0xFE4F}, {0xFF01, 0xFFEE}}};
constexpr std::uint32_t kWhiteSquare = 0x25A1;
constexpr std::uint32_t kEmSpace = 0x2003;
constexpr std::uint32_t kIdeographicSpace = 0x3000;

// A TrueType character map of format 12: a header of 16 bytes, then groups of characters whose
// glyphs follow one another (the first character, the last, the first's glyph).
constexpr std::uint32_t kGroupsFormat = 12;
constexpr std::size_t kGroupsHeader = 16;
constexpr std::size_t kGroupSize = 12;

std::uint32_t BigEndian16(std::span<const std::byte> bytes, std::size_t offset) {
    return (std::to_integer<std::uint32_t>(bytes[offset]) << 8) | std::to_integer<std::uint32_t>(bytes[offset + 1]);
}
void PutBigEndian(std::span<std::byte> bytes, std::size_t offset, std::uint32_t value) {
    for (std::size_t i = 0; i < sizeof value; ++i) {
        bytes[offset + i] = static_cast<std::byte>(value >> (24 - (8 * i)));
    }
}

}  // namespace

std::vector<std::byte> WithSquares(std::span<const std::byte> font) {
    std::vector<std::byte> made(font.begin(), font.end());
    // The cmap in the font's table directory (an entry: tag, checksum, offset, size), and in it the
    // maps of all of Unicode (an entry: platform, encoding, offset).
    std::size_t entry = 0;
    const std::uint32_t tables = BigEndian16(font, 4);
    for (std::uint32_t i = 0; i < tables; ++i) {
        const std::size_t at = 12 + (std::size_t{i} * 16);
        if (BigEndian(font, at) == 0x636D6170) {  // "cmap"
            entry = at;
        }
    }
    if (entry == 0) {
        return made;
    }
    const std::span<const std::byte> cmap = font.subspan(BigEndian(font, entry + 8), BigEndian(font, entry + 12));
    std::vector<std::size_t> records;
    std::size_t map = 0;
    for (std::uint32_t i = 0; i < BigEndian16(cmap, 2); ++i) {
        const std::size_t record = 4 + (std::size_t{i} * 8);
        const std::size_t at = BigEndian(cmap, record + 4);
        if (BigEndian16(cmap, at) == kGroupsFormat) {
            records.push_back(record);
            map = at;
        }
    }
    if (records.empty()) {
        return made;
    }
    // Each group by its first character: its last, and the first's glyph.
    std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> groups;
    const std::uint32_t count = BigEndian(cmap, map + 12);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t at = map + kGroupsHeader + (i * kGroupSize);
        groups[BigEndian(cmap, at)] = {BigEndian(cmap, at + 4), BigEndian(cmap, at + 8)};
    }
    const auto glyph = [&](std::uint32_t character) -> std::uint32_t {
        const auto after = groups.upper_bound(character);
        if (after == groups.begin()) {
            return 0;
        }
        const auto& [first, group] = *std::prev(after);
        return character <= group.first ? group.second + (character - first) : 0;
    };
    const auto show = [&](std::uint32_t character, std::uint32_t as) {
        if (as != 0 && glyph(character) == 0) {
            groups[character] = {character, as};
        }
    };
    show(kIdeographicSpace, glyph(kEmSpace));
    const std::uint32_t square = glyph(kWhiteSquare);
    for (const auto& [first, last] : kEastAsian) {
        for (std::uint32_t character = first; character <= last; ++character) {
            show(character, square);
        }
    }

    // The cmap again at the font's end, the new map after its own.
    made.resize((made.size() + 3) / 4 * 4);
    const std::size_t begin = made.size();
    made.insert(made.end(), cmap.begin(), cmap.end());
    made.resize((made.size() + 3) / 4 * 4);
    const std::size_t at = made.size();
    const std::size_t size = kGroupsHeader + (groups.size() * kGroupSize);
    made.resize(at + size);
    PutBigEndian(made, at, kGroupsFormat << 16);
    PutBigEndian(made, at + 4, static_cast<std::uint32_t>(size));
    PutBigEndian(made, at + 12, static_cast<std::uint32_t>(groups.size()));
    std::size_t next = at + kGroupsHeader;
    for (const auto& [first, group] : groups) {
        PutBigEndian(made, next, first);
        PutBigEndian(made, next + 4, group.first);
        PutBigEndian(made, next + 8, group.second);
        next += kGroupSize;
    }
    for (const std::size_t record : records) {
        PutBigEndian(made, begin + record + 4, static_cast<std::uint32_t>(at - begin));
    }
    PutBigEndian(made, entry + 8, static_cast<std::uint32_t>(begin));
    PutBigEndian(made, entry + 12, static_cast<std::uint32_t>(made.size() - begin));
    return made;
}

std::span<const std::byte> StandIn(const SharedFonts& fonts) {
    if (std::ranges::any_of(fonts, [](const auto& font) { return font != nullptr; })) {
        return embedded::StandardFont();
    }
    static const std::vector<std::byte> squares = WithSquares(embedded::StandardFont());
    return squares;
}

Result<SharedFonts> LoadFonts(const std::filesystem::path& folder) {
    const auto text = [](const std::filesystem::path& path) {
        const std::u8string name = path.u8string();
        return std::string(name.begin(), name.end());
    };
    std::error_code error;
    if (!std::filesystem::is_directory(folder, error)) {
        return Failf(Errc::kNotFound, "there is no folder {}", text(folder));
    }
    SharedFonts fonts;
    std::uint64_t taken = kFontHeaderSize + embedded::StandardFont().size() + 3;
    for (std::size_t type = 0; type < kFontTypes; ++type) {
        for (const std::string_view extension : {".ttf", ".otf", ".bfttf"}) {
            const std::filesystem::path path = folder / std::format("{}{}", kFontFiles.at(type), extension);
            if (fonts.at(type) != nullptr || !std::filesystem::exists(path, error)) {
                continue;
            }
            Result<std::vector<std::byte>> font = ReadFont(path);
            if (!font) {
                return Failf(font.error().code(), "{}: {}", text(path), font.error().message());
            }
            // One font for several types is in the memory once.
            const auto same = std::ranges::find_if(
                fonts, [&](const auto& earlier) { return earlier != nullptr && *earlier == *font; });
            if (same != fonts.end()) {
                fonts.at(type) = *same;
                continue;
            }
            taken += kFontHeaderSize + font->size() + 3;
            if (taken > kFontMemorySize) {
                return Failf(Errc::kUnsupported, "{}: the fonts take more than the {:.1f} MB there are for them",
                             text(path), static_cast<double>(kFontMemorySize) / 1e6);
            }
            fonts.at(type) = std::make_shared<const std::vector<std::byte>>(*std::move(font));
        }
    }
    return fonts;
}

std::array<std::uint32_t, kFontTypes> FontPriority(std::string_view language) {
    std::array<std::uint32_t, kFontTypes> types = {0, 1, 2, 3, 4, 5};
    const auto first = [&](std::uint32_t type, std::size_t place) {
        const auto at = std::ranges::find(types, type);
        std::rotate(types.begin() + static_cast<std::ptrdiff_t>(place), at, at + 1);
    };
    if (language == "zh-Hans" || language == "zh-CN") {
        first(kChineseSimplified, 0);
        first(kExtendedChineseSimplified, 1);
    } else if (language == "zh-Hant" || language == "zh-TW") {
        first(kChineseTraditional, 0);
    } else if (language == "ko") {
        first(kKorean, 0);
    }
    return types;
}

bool LacksFont(std::string_view language, const SharedFonts& fonts) {
    const std::uint32_t type = FontPriority(language).front();
    return (type != kStandard || language == "ja") && fonts.at(type) == nullptr;
}

}  // namespace biwa::rt::services
