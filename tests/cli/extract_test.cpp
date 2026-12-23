// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include <gtest/gtest.h>

#include <string>

#include "biwa/core/file.h"
#include "biwa/core/hex.h"
#include "biwa/core/json.h"
#include "support/cli_runner.h"
#include "support/game_builder.h"
#include "support/patch_builder.h"
#include "support/romfs_builder.h"
#include "support/temp_dir.h"

namespace {

using biwa::test::PathText;
using biwa::test::RunBiwa;

constexpr std::uint64_t kTitle = 0x0100000000004000;

// A control NCA section: control.nacp and one icon.
biwa::test::NcaBuildSection ControlSection(const std::vector<std::byte>& nacp) {
    return biwa::test::RomfsSection(biwa::test::BuildIvfcSection(biwa::test::BuildRomfs(
        {{"control.nacp", nacp}, {"icon_AmericanEnglish.dat", biwa::test::Bytes("\xFF\xD8 jpeg")}})));
}

// A base game with a RomFS, its update (new code and a patch over the RomFS) and one add-on
// content, on disk, with keys for all of them.
struct Game {
    biwa::test::TempDir dir;
    std::string base;
    std::string update;
    std::string dlc;
    std::string card;       // a game card with the base game alone
    std::string full_card;  // and one with all three
    std::string keys;
    std::string work;
    std::vector<std::byte> old_image;
    std::vector<std::byte> new_image;
    std::vector<std::byte> dlc_image;
    Game() {
        old_image = biwa::test::BuildRomfs({{"a.txt", biwa::test::Bytes("old text")}});
        new_image =
            biwa::test::BuildRomfs({{"a.txt", biwa::test::Bytes("new text")}, {"b.txt", biwa::test::Bytes("b")}});
        dlc_image = biwa::test::BuildRomfs({{"extra.txt", biwa::test::Bytes("extra")}});
        const biwa::test::HashedSection old_hashed = biwa::test::BuildIvfcSection(old_image);
        const biwa::test::HashedSection new_hashed = biwa::test::BuildIvfcSection(new_image);

        biwa::test::TitleBuild base_title;
        base_title.program_sections = {biwa::test::ExefsSection(0x11, kTitle), biwa::test::RomfsSection(old_hashed)};
        base_title.control_sections = {ControlSection(biwa::test::BuildNacp("Test Game", "Test Publisher", "1.0.0"))};

        biwa::test::TitleBuild update_title;
        update_title.meta_type = 0x81;
        update_title.title_id = kTitle + 0x800;
        update_title.version = 0x10000;
        update_title.related = kTitle;
        update_title.id_seed = 0x20;
        const biwa::test::NcaBuildSection exefs = biwa::test::ExefsSection(0x22, kTitle);
        constexpr std::uint64_t kUpper = 0x0000000700000000;
        const std::uint64_t romfs_offset = biwa::nx::kNcaHeaderSize + (exefs.data.size() + 0x1FF) / 0x200 * 0x200;
        const biwa::test::PatchSection patch = biwa::test::BuildPatchSection(
            old_hashed.data, new_hashed.data, biwa::test::TestKey(4), kUpper, romfs_offset);
        biwa::test::NcaBuildSection romfs = biwa::test::RomfsSection(new_hashed, kUpper);
        romfs.encryption = biwa::nx::NcaEncryption::kAesCtrEx;
        romfs.patch_info = patch.patch_info;
        romfs.data = patch.data;
        update_title.program_sections = {exefs, romfs};
        update_title.control_sections = {ControlSection(biwa::test::BuildNacp("", "", "1.1.0", true))};

        biwa::test::TitleBuild dlc_title;
        dlc_title.meta_type = 0x82;
        dlc_title.title_id = kTitle + 0x1000 + 3;
        dlc_title.version = 0x10000;
        dlc_title.related = kTitle;
        dlc_title.id_seed = 0x40;
        dlc_title.data_sections = {biwa::test::RomfsSection(biwa::test::BuildIvfcSection(dlc_image))};

        EXPECT_TRUE(biwa::WriteFileAtomic(dir / "base.nsp", biwa::test::BuildTitleNsp(base_title)));
        EXPECT_TRUE(biwa::WriteFileAtomic(dir / "update.nsp", biwa::test::BuildTitleNsp(update_title)));
        EXPECT_TRUE(biwa::WriteFileAtomic(dir / "dlc.nsp", biwa::test::BuildTitleNsp(dlc_title)));
        std::vector<biwa::test::BuildFile> files = biwa::test::BuildTitleFiles(base_title);
        EXPECT_TRUE(biwa::WriteFileAtomic(dir / "game.xci", biwa::test::BuildXci(files)));
        for (const biwa::test::TitleBuild& title : {update_title, dlc_title}) {
            for (biwa::test::BuildFile& file : biwa::test::BuildTitleFiles(title)) {
                files.push_back(std::move(file));
            }
        }
        EXPECT_TRUE(biwa::WriteFileAtomic(dir / "full.xci", biwa::test::BuildXci(files)));
        card = PathText(dir / "game.xci");
        full_card = PathText(dir / "full.xci");
        const std::string text = biwa::test::TestKeysText(biwa::test::TestKey(1), 0);
        EXPECT_TRUE(biwa::WriteFileAtomic(dir / "prod.keys", std::as_bytes(std::span(text))));
        base = PathText(dir / "base.nsp");
        update = PathText(dir / "update.nsp");
        dlc = PathText(dir / "dlc.nsp");
        keys = PathText(dir / "prod.keys");
        work = PathText(dir / "work");
    }
};

std::string BuildIdOf(std::uint8_t seed) {
    std::array<std::uint8_t, 0x20> id{};
    for (std::size_t i = 0; i < id.size(); ++i) {
        id[i] = static_cast<std::uint8_t>(seed + i);
    }
    return biwa::ToHex(id);
}

TEST(CliExtractTest, WritesTheExefsModulesAndManifest) {
    const Game game;
    const auto r = RunBiwa({"extract", "-k", game.keys, "-o", game.work, game.base});
    ASSERT_EQ(r.code, biwa::cli::kExitOk) << r.err;
    const std::filesystem::path work(game.work);
    for (const char* file : {"exefs/main", "exefs/main.npdm", "exefs/rtld", "modules/main.bin", "modules/rtld.json"}) {
        EXPECT_TRUE(std::filesystem::exists(work / file)) << file;
    }
    const auto main = biwa::ReadJson(work / "modules/main.json");
    ASSERT_TRUE(main.has_value()) << main.error();
    EXPECT_EQ((*main)["build_id"], BuildIdOf(0x11));
    EXPECT_EQ((*main)["image_size"], 0x2100);
    EXPECT_EQ((*main)["mod0"]["bss_end"], 0x2800);
    EXPECT_EQ((*main)["segments"]["rodata"]["memory_offset"], 0x1000);

    const auto npdm = biwa::ReadJson(work / "npdm.json");
    ASSERT_TRUE(npdm.has_value()) << npdm.error();
    EXPECT_EQ((*npdm)["program_id"], "0100000000004000");
    EXPECT_EQ((*npdm)["main_thread"]["priority"], 44);
    EXPECT_EQ((*npdm)["thread_priorities"]["lowest"], 59);
    EXPECT_EQ((*npdm)["services"], biwa::Json::array({"lm", "time:*"}));

    const auto manifest = biwa::ReadJson(work / "manifest.json");
    ASSERT_TRUE(manifest.has_value()) << manifest.error();
    EXPECT_EQ((*manifest)["title_id"], "0100000000004000");
    EXPECT_TRUE((*manifest)["update"].is_null());
    EXPECT_EQ((*manifest)["inputs"][0]["file"], "base.nsp");
    EXPECT_EQ((*manifest)["inputs"][0]["type"], "application");
    const auto& outputs = (*manifest)["outputs"];
    const auto bin = std::ranges::find(outputs, "modules/main.bin", [](const auto& o) { return o["path"]; });
    ASSERT_NE(bin, outputs.end());
    const auto bytes = biwa::ReadFileBytes(work / "modules/main.bin");
    ASSERT_TRUE(bytes.has_value());
    EXPECT_EQ((*bin)["sha256"], biwa::ToHex(biwa::Sha256Of(*bytes)));
}

TEST(CliExtractTest, TheUpdatesCodeReplacesTheBase) {
    const Game game;
    const auto r = RunBiwa({"extract", "-k", game.keys, "-o", game.work, game.update, game.base});
    ASSERT_EQ(r.code, biwa::cli::kExitOk) << r.err;
    const auto main = biwa::ReadJson(std::filesystem::path(game.work) / "modules/main.json");
    ASSERT_TRUE(main.has_value());
    EXPECT_EQ((*main)["build_id"], BuildIdOf(0x22));
    const auto manifest = biwa::ReadJson(std::filesystem::path(game.work) / "manifest.json");
    ASSERT_TRUE(manifest.has_value());
    EXPECT_EQ((*manifest)["update"]["version"], 0x10000);
    EXPECT_EQ((*manifest)["inputs"].size(), 2u);
}

TEST(CliExtractTest, WritesTheRomfsWithTheUpdateAndAddOnContent) {
    const Game game;
    const auto r = RunBiwa({"extract", "-k", game.keys, "-o", game.work, "-j", "3", game.dlc, game.base, game.update});
    ASSERT_EQ(r.code, biwa::cli::kExitOk) << r.err;
    const std::filesystem::path work(game.work);
    EXPECT_EQ(biwa::ReadFileBytes(work / "romfs.bin").value_or(std::vector<std::byte>{}), game.new_image);
    EXPECT_EQ(biwa::ReadFileBytes(work / "aoc/3.bin").value_or(std::vector<std::byte>{}), game.dlc_image);
    EXPECT_FALSE(std::filesystem::exists(work / "romfs.bin.part"));

    const auto manifest = biwa::ReadJson(work / "manifest.json");
    ASSERT_TRUE(manifest.has_value());
    EXPECT_EQ((*manifest)["dlc"][0]["index"], 3);
    const auto& outputs = (*manifest)["outputs"];
    const auto romfs = std::ranges::find(outputs, "romfs.bin", [](const auto& o) { return o["path"]; });
    ASSERT_NE(romfs, outputs.end());
    EXPECT_EQ((*romfs)["size"], game.new_image.size());
    EXPECT_EQ((*romfs)["source"]["nca"], biwa::ToHex(std::array<std::uint8_t, 16>{0x20}) + ".nca");
    EXPECT_EQ((*romfs)["source"]["hashes_checked"], true);

    // romfs reads the work folder's romfs.bin.
    const auto ls = RunBiwa({"romfs", "cat", game.work, "b.txt"});
    EXPECT_EQ(ls.code, biwa::cli::kExitOk) << ls.err;
    EXPECT_EQ(ls.out, "b");

    // Without the update, the base game's RomFS.
    const auto base_only = RunBiwa({"extract", "-k", game.keys, "-o", game.work, game.base});
    ASSERT_EQ(base_only.code, biwa::cli::kExitOk) << base_only.err;
    EXPECT_EQ(biwa::ReadFileBytes(work / "romfs.bin").value_or(std::vector<std::byte>{}), game.old_image);
}

// A game card's image in place of the base game's NSP, the update and add-on content in it or beside
// it: the same work folder.
TEST(CliExtractTest, TakesGameCards) {
    const Game game;
    const std::filesystem::path work(game.work);
    for (const std::vector<std::string>& inputs :
         {std::vector{game.card, game.update, game.dlc}, std::vector{game.full_card},
          std::vector{game.full_card, game.update, game.dlc}}) {
        std::filesystem::remove_all(work);
        std::vector<std::string_view> args = {"extract", "-k", game.keys, "-o", game.work};
        args.insert(args.end(), inputs.begin(), inputs.end());
        const auto r = RunBiwa(args);
        ASSERT_EQ(r.code, biwa::cli::kExitOk) << r.err;
        EXPECT_EQ(biwa::ReadFileBytes(work / "romfs.bin").value_or(std::vector<std::byte>{}), game.new_image);
        EXPECT_EQ(biwa::ReadFileBytes(work / "aoc/3.bin").value_or(std::vector<std::byte>{}), game.dlc_image);
        const auto main = biwa::ReadJson(work / "modules/main.json");
        ASSERT_TRUE(main.has_value());
        EXPECT_EQ((*main)["build_id"], BuildIdOf(0x22));
        const auto manifest = biwa::ReadJson(work / "manifest.json");
        ASSERT_TRUE(manifest.has_value());
        EXPECT_EQ((*manifest)["title_id"], "0100000000004000");
        EXPECT_EQ((*manifest)["update"]["version"], 0x10000);
        EXPECT_EQ((*manifest)["inputs"].size(), 3U);  // each title once
        EXPECT_EQ((*manifest)["dlc"].size(), 1U);
    }
    std::filesystem::remove_all(work);
    const auto r = RunBiwa({"extract", "-k", game.keys, "-o", game.work, game.card});
    ASSERT_EQ(r.code, biwa::cli::kExitOk) << r.err;
    EXPECT_EQ(biwa::ReadFileBytes(work / "romfs.bin").value_or(std::vector<std::byte>{}), game.old_image);
}

// Of two updates, whichever order they come in, the latest.
TEST(CliExtractTest, KeepsTheLatestUpdate) {
    const Game game;
    biwa::test::TitleBuild later;
    later.meta_type = 0x81;
    later.title_id = kTitle + 0x800;
    later.version = 0x20000;
    later.related = kTitle;
    later.id_seed = 0x60;
    later.program_sections = {biwa::test::ExefsSection(0x44, kTitle),
                              biwa::test::RomfsSection(biwa::test::BuildIvfcSection(game.new_image))};
    ASSERT_TRUE(biwa::WriteFileAtomic(game.dir / "later.nsp", biwa::test::BuildTitleNsp(later)));
    const std::string update = PathText(game.dir / "later.nsp");
    for (const std::vector<std::string>& inputs :
         {std::vector{game.full_card, update}, std::vector{update, game.full_card}}) {
        std::vector<std::string_view> args = {"extract", "-k", game.keys, "-o", game.work};
        args.insert(args.end(), inputs.begin(), inputs.end());
        const auto r = RunBiwa(args);
        ASSERT_EQ(r.code, biwa::cli::kExitOk) << r.err;
        const auto manifest = biwa::ReadJson(std::filesystem::path(game.work) / "manifest.json");
        ASSERT_TRUE(manifest.has_value());
        EXPECT_EQ((*manifest)["update"]["version"], 0x20000);
        const auto main = biwa::ReadJson(std::filesystem::path(game.work) / "modules/main.json");
        ASSERT_TRUE(main.has_value());
        EXPECT_EQ((*main)["build_id"], BuildIdOf(0x44));
    }
}

TEST(CliExtractTest, WritesControlDataAndTheTitle) {
    const Game game;
    auto r = RunBiwa({"extract", "-k", game.keys, "-o", game.work, game.base});
    ASSERT_EQ(r.code, biwa::cli::kExitOk) << r.err;
    const std::filesystem::path work(game.work);
    EXPECT_TRUE(std::filesystem::exists(work / "control/control.nacp"));
    EXPECT_EQ(biwa::ReadFileText(work / "control/icon_AmericanEnglish.jpg").value_or(""), "\xFF\xD8 jpeg");
    auto manifest = biwa::ReadJson(work / "manifest.json");
    ASSERT_TRUE(manifest.has_value());
    EXPECT_EQ((*manifest)["title"]["name"], "Test Game");
    EXPECT_EQ((*manifest)["title"]["publisher"], "Test Publisher");
    EXPECT_EQ((*manifest)["title"]["display_version"], "1.0.0");

    // The update's NACP has compressed titles: its version, the base game's names.
    r = RunBiwa({"extract", "-k", game.keys, "-o", game.work, game.base, game.update});
    ASSERT_EQ(r.code, biwa::cli::kExitOk) << r.err;
    manifest = biwa::ReadJson(work / "manifest.json");
    ASSERT_TRUE(manifest.has_value());
    EXPECT_EQ((*manifest)["title"]["name"], "Test Game");
    EXPECT_EQ((*manifest)["title"]["display_version"], "1.1.0");
}

TEST(CliExtractTest, ProblemsHaveExitCodes) {
    const Game game;
    EXPECT_EQ(RunBiwa({"extract", "-k", game.keys, game.base}).code, biwa::cli::kExitUsage);
    EXPECT_EQ(RunBiwa({"extract", "-k"}).code, biwa::cli::kExitUsage);
    EXPECT_EQ(RunBiwa({"extract", "-k", game.keys, "-o", game.work, "-j", "0", game.base}).code, biwa::cli::kExitUsage);

    auto r = RunBiwa({"extract", "-k", game.keys, "-o", game.work, game.update});
    EXPECT_EQ(r.code, biwa::cli::kExitInput);
    EXPECT_EQ(r.err, "biwa extract: the base game's NSP or XCI is needed\n");

    r = RunBiwa({"extract", "-k", game.keys, "-o", game.work, game.base, game.base});
    EXPECT_EQ(r.code, biwa::cli::kExitInput);

    biwa::test::TitleBuild other;
    other.meta_type = 0x81;
    other.title_id = 0x0100000000005800;
    other.related = 0x0100000000005000;
    other.id_seed = 0x30;
    other.program_sections = {biwa::test::ExefsSection(0x33, 0x0100000000005000)};
    ASSERT_TRUE(biwa::WriteFileAtomic(game.dir / "other.nsp", biwa::test::BuildTitleNsp(other)));
    r = RunBiwa({"extract", "-k", game.keys, "-o", game.work, game.base, PathText(game.dir / "other.nsp")});
    EXPECT_EQ(r.code, biwa::cli::kExitInput);
    EXPECT_EQ(r.err, "biwa extract: other.nsp is for 0100000000005000, not for 0100000000004000\n");
}

}  // namespace
