// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "fonts.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <format>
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

}  // namespace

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
