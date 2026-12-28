// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// What the user sets of the console: the files, the languages a game is given, and the user's fonts.

#include "settings.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "biwa/core/file.h"
#include "biwa/window/host.h"
#include "services/fonts.h"

namespace {

using biwa::Errc;
using biwa::rt::GameLanguage;
using biwa::rt::LanguageFor;
using biwa::rt::LoadSettings;
using biwa::rt::Settings;
using biwa::rt::SharedFonts;
using biwa::rt::services::FontPriority;
using biwa::rt::services::LacksFont;
using biwa::rt::services::LoadFonts;
using biwa::rt::services::StandIn;
using biwa::rt::services::WithSquares;
using biwa::window::Locale;

class SettingsTest : public testing::Test {
   protected:
    void SetUp() override {
        const auto* const test = testing::UnitTest::GetInstance()->current_test_info();
        root_ = std::filesystem::path(testing::TempDir()) / std::format("biwa_settings_{}", test->name());
        std::filesystem::remove_all(root_);
        std::filesystem::create_directories(global());
        std::filesystem::create_directories(work());
    }
    void TearDown() override { std::filesystem::remove_all(root_); }
    [[nodiscard]] std::filesystem::path global() const { return root_ / "global"; }
    [[nodiscard]] std::filesystem::path work() const { return root_ / "work"; }
    static void Write(const std::filesystem::path& path, std::string_view text) {
        ASSERT_TRUE(biwa::WriteFileAtomic(path, std::as_bytes(std::span(text))));
    }

   private:
    std::filesystem::path root_;
};

TEST_F(SettingsTest, PutsTheGamesFileOnTopOfTheGlobalOne) {
    EXPECT_EQ(LoadSettings(global(), work()).value(), Settings{});
    EXPECT_EQ(LoadSettings(std::nullopt, work()).value(), Settings{});
    Write(global() / "settings.json", R"({"version": 1, "language": "fr", "mode": "handheld", "fonts": "mine"})");
    Write(work() / "settings.json", R"({"language": "zh-Hans"})");
    EXPECT_EQ(LoadSettings(global(), work()).value(),
              (Settings{.language = "zh-Hans", .docked = false, .fonts = global() / "mine"}));
    // The fonts folder beside the global file needs no setting.
    Write(global() / "settings.json", "{}");
    std::filesystem::create_directories(global() / "fonts");
    EXPECT_EQ(LoadSettings(global(), work()).value(), (Settings{.language = "zh-Hans", .fonts = global() / "fonts"}));
}

TEST_F(SettingsTest, NamesWhatIsWrong) {
    for (const auto& [text, problem] : std::to_array<std::pair<std::string_view, std::string_view>>({
             {R"([])", "not a JSON object"},
             {R"({"version": 2})", "version 2, not 1"},
             {R"({"language": "zh"})", "\"zh\" is no language of the console's"},
             {R"({"mode": "tabletop"})", "\"tabletop\" is no mode: docked or handheld"},
             {R"({"fonts": true})", "\"fonts\" is not a text"},
             {R"({"volume": "1"})", "\"volume\" is no setting"},
         })) {
        Write(work() / "settings.json", text);
        const auto settings = LoadSettings(global(), work());
        ASSERT_FALSE(settings) << text;
        EXPECT_NE(settings.error().message().find(problem), std::string::npos) << settings.error().message();
        EXPECT_NE(settings.error().message().find("settings.json"), std::string::npos) << settings.error().message();
    }
}

TEST(LanguageTest, IsTheHosts) {
    const auto of = [](std::string_view language, std::string_view country) {
        const std::array locales = {Locale{.language = std::string(language), .country = std::string(country)}};
        return LanguageFor(locales);
    };
    EXPECT_EQ(of("zh", "CN"), "zh-Hans");
    EXPECT_EQ(of("zh", "TW"), "zh-Hant");
    EXPECT_EQ(of("zh", "HK"), "zh-Hant");
    EXPECT_EQ(of("zh", "Hant"), "zh-Hant");
    EXPECT_EQ(of("zh", "Hans"), "zh-Hans");
    EXPECT_EQ(of("zh", ""), "zh-Hans");
    EXPECT_EQ(of("en", "US"), "en-US");
    EXPECT_EQ(of("en", "AU"), "en-GB");
    EXPECT_EQ(of("en", ""), "en-US");
    EXPECT_EQ(of("fr", "CA"), "fr-CA");
    EXPECT_EQ(of("fr", "FR"), "fr");
    EXPECT_EQ(of("es", "MX"), "es-419");
    EXPECT_EQ(of("es", "ES"), "es");
    EXPECT_EQ(of("pt", "BR"), "pt-BR");
    EXPECT_EQ(of("ja", "JP"), "ja");
    EXPECT_EQ(of("fi", "FI"), "en-US");
    EXPECT_EQ(LanguageFor({}), "en-US");
    const std::array two = {Locale{.language = "fi", .country = "FI"}, Locale{.language = "de", .country = "DE"}};
    EXPECT_EQ(LanguageFor(two), "de");
}

TEST(LanguageTest, IsOneTheGameHas) {
    constexpr std::uint32_t kAmericanEnglish = 1U << 0;
    constexpr std::uint32_t kBritishEnglish = 1U << 1;
    constexpr std::uint32_t kJapanese = 1U << 2;
    constexpr std::uint32_t kFrench = 1U << 3;
    constexpr std::uint32_t kSimplifiedChinese = 1U << 14;
    EXPECT_EQ(GameLanguage("zh-Hans", kAmericanEnglish | kSimplifiedChinese), "zh-Hans");
    EXPECT_EQ(GameLanguage("zh-CN", kAmericanEnglish | kSimplifiedChinese), "zh-Hans");
    EXPECT_EQ(GameLanguage("zh-Hant", kAmericanEnglish | kSimplifiedChinese), "zh-Hans");
    EXPECT_EQ(GameLanguage("fr-CA", kAmericanEnglish | kFrench), "fr");
    EXPECT_EQ(GameLanguage("en-US", kJapanese | kBritishEnglish), "en-GB");
    EXPECT_EQ(GameLanguage("ko", kJapanese | kBritishEnglish), "en-GB");
    EXPECT_EQ(GameLanguage("ko", kJapanese), "ja");
    EXPECT_EQ(GameLanguage("ko", 0), "ko");  // it does not say
}

// The languages a game has are in its NACP.
TEST_F(SettingsTest, ReadsTheGamesLanguages) {
    EXPECT_EQ(biwa::rt::SupportedLanguages(work()), 0U);
    std::vector<std::byte> nacp(0x4000);
    nacp[0x302C] = std::byte{5};
    std::filesystem::create_directories(work() / "control");
    ASSERT_TRUE(biwa::WriteFileAtomic(work() / "control" / "control.nacp", nacp));
    EXPECT_EQ(biwa::rt::SupportedLanguages(work()), 5U);
}

// The user's fonts, by their files' names; a console's own file is decoded, and two alike are one.
TEST_F(SettingsTest, LoadsTheUsersFonts) {
    const std::string font = std::string(1, '\0') + '\1' + std::string(2, '\0') + "a font of a few words";
    std::string encoded;
    const auto put = [&](std::uint32_t word) {
        for (int shift = 24; shift >= 0; shift -= 8) {
            encoded += static_cast<char>(word >> shift);
        }
    };
    put(0x36F81A1E);
    put(static_cast<std::uint32_t>(font.size()) ^ 0x49621806);
    for (std::size_t i = 0; i < font.size(); ++i) {
        encoded += static_cast<char>(static_cast<std::uint8_t>(font[i]) ^ (0x49621806U >> (24 - (8 * (i % 4))) & 0xFF));
    }
    encoded.append(3, '\0');  // to a whole word
    const std::filesystem::path folder = global();
    Write(folder / "FontStandard.ttf", "OTTO, another font");
    Write(folder / "FontChineseSimplified.bfttf", encoded);
    Write(folder / "FontExtendedChineseSimplified.ttf", font);
    const SharedFonts fonts = LoadFonts(folder).value();
    ASSERT_NE(fonts[1], nullptr);
    EXPECT_TRUE(std::ranges::equal(*fonts[1], std::as_bytes(std::span(font))));
    EXPECT_EQ(fonts[1], fonts[2]);
    ASSERT_NE(fonts[0], nullptr);
    EXPECT_NE(fonts[0], fonts[1]);
    EXPECT_EQ(fonts[3], nullptr);
    EXPECT_FALSE(LacksFont("zh-Hans", fonts));
    EXPECT_TRUE(LacksFont("zh-Hant", fonts));
    EXPECT_TRUE(LacksFont("ko", fonts));
    EXPECT_TRUE(LacksFont("ja", {}));
    EXPECT_FALSE(LacksFont("en-US", {}));

    Write(folder / "FontKorean.ttf", "ttcf, a collection");
    EXPECT_NE(LoadFonts(folder).error().message().find("a collection of fonts"), std::string::npos);
    std::string large = "OTTO";
    large.resize(0x1100000);
    Write(folder / "FontKorean.ttf", large);
    EXPECT_NE(LoadFonts(folder).error().message().find("more than the 17.8 MB"), std::string::npos);
    Write(folder / "FontKorean.ttf", "text");
    EXPECT_EQ(LoadFonts(folder).error().code(), Errc::kCorrupt);
    EXPECT_FALSE(LoadFonts(folder / "none"));
}

// The glyph of a character in a TrueType font's map of all of Unicode (Windows', format 12).
std::uint32_t Glyph(std::span<const std::byte> font, std::uint32_t character) {
    const auto word = [&](std::size_t at, std::size_t size) {
        std::uint32_t value = 0;
        for (const std::byte byte : font.subspan(at, size)) {
            value = (value << 8) | std::to_integer<std::uint32_t>(byte);
        }
        return value;
    };
    std::size_t cmap = 0;
    for (std::size_t i = 0; i < word(4, 2); ++i) {
        if (word(12 + (16 * i), 4) == 0x636D6170) {
            cmap = word(12 + (16 * i) + 8, 4);
        }
    }
    for (std::size_t i = 0; i < word(cmap + 2, 2); ++i) {
        const std::size_t record = cmap + 4 + (8 * i);
        const std::size_t map = cmap + word(record + 4, 4);
        if (word(record, 4) != 0x0003000A || word(map, 2) != 12) {
            continue;
        }
        for (std::size_t group = 0; group < word(map + 12, 4); ++group) {
            const std::size_t at = map + 16 + (12 * group);
            if (character >= word(at, 4) && character <= word(at + 4, 4)) {
                return word(at + 8, 4) + (character - word(at, 4));
            }
        }
    }
    return 0;
}

// Without a font of the user's, the characters the runtime's own lacks are its empty square.
TEST(StandInFontTest, HasSquaresForWhatItLacks) {
    const auto user = std::make_shared<const std::vector<std::byte>>(12);
    const std::span<const std::byte> plain = StandIn({nullptr, user});
    const std::span<const std::byte> squares = StandIn({});
    const std::uint32_t square = Glyph(plain, 0x25A1);
    ASSERT_NE(square, 0U);
    for (const std::uint32_t character : {0x3013U, 0x3042U, 0x4E00U, 0x9FFFU, 0xAC00U, 0xFF01U}) {
        EXPECT_EQ(Glyph(plain, character), 0U) << character;
        EXPECT_EQ(Glyph(squares, character), square) << character;
    }
    EXPECT_EQ(Glyph(squares, 0x3000), Glyph(plain, 0x2003));  // a space
    // What it has stays, and what else it lacks.
    for (const std::uint32_t character : {0x41U, 0xE9U, 0x25A1U, 0x4DC0U, 0x1D49CU, 0xE000U}) {
        EXPECT_EQ(Glyph(squares, character), Glyph(plain, character)) << character;
    }
    // A font without such a map is left alone.
    const std::vector<std::byte> none(12);
    EXPECT_EQ(WithSquares(none), none);
}

TEST(FontPriorityTest, StartsWithTheLanguagesOwn) {
    using Types = std::array<std::uint32_t, 6>;
    EXPECT_EQ(FontPriority("en-US"), (Types{0, 1, 2, 3, 4, 5}));
    EXPECT_EQ(FontPriority("ja"), (Types{0, 1, 2, 3, 4, 5}));
    EXPECT_EQ(FontPriority("zh-Hans"), (Types{1, 2, 0, 3, 4, 5}));
    EXPECT_EQ(FontPriority("zh-Hant"), (Types{3, 0, 1, 2, 4, 5}));
    EXPECT_EQ(FontPriority("ko"), (Types{4, 0, 1, 2, 3, 5}));
}

}  // namespace
