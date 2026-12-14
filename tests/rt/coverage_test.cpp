// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/coverage.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "biwa/core/file.h"
#include "support/temp_dir.h"

namespace {

std::string Read(const std::filesystem::path& path) {
    const biwa::Result<std::string> text = biwa::ReadFileText(path);
    return text ? *text : "";
}

TEST(CoverageTest, RecordsEachStartOnce) {
    biwa::rt::ClearInterpreterStarts();
    biwa::rt::RecordInterpreterStart(0x2000);
    biwa::rt::RecordInterpreterStart(0x1000);
    biwa::rt::RecordInterpreterStart(0x2000);
    EXPECT_EQ(biwa::rt::InterpreterStarts(), (std::vector<std::uint64_t>{0x1000, 0x2000}));
    biwa::rt::ClearInterpreterStarts();
    EXPECT_TRUE(biwa::rt::InterpreterStarts().empty());
}

// Threads that start the interpreter at the same addresses at once: each address is kept once.
TEST(CoverageTest, RecordsFromManyThreadsAtOnce) {
    biwa::rt::ClearInterpreterStarts();
    std::vector<std::thread> threads;
    threads.reserve(8);
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([] {
            for (std::uint64_t i = 0; i < 1000; ++i) {
                biwa::rt::RecordInterpreterStart(0x10'0000'0000 + (4 * i));
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    const std::vector<std::uint64_t> starts = biwa::rt::InterpreterStarts();
    EXPECT_EQ(starts.size(), 1000U);
    EXPECT_EQ(starts.front(), 0x10'0000'0000U);
    EXPECT_EQ(starts.back(), 0x10'0000'0000U + (std::uint64_t{4} * 999));
    biwa::rt::ClearInterpreterStarts();
}

// As found: each first start is in the module's file at once (a run may end any way after it),
// said once on the log; repeats change nothing; an address in no module is said but not kept; a
// file that cannot be written is said once and the run goes on; nothing after StopWritingCoverage.
TEST(CoverageTest, WritesEachStartAsItIsFound) {
    biwa::rt::ClearInterpreterStarts();
    const biwa::test::TempDir dir;
    const std::array<BiwaModule, 2> modules = {
        {{"main", 0x10'0000'0000, 0x3000, {}}, {"sdk", 0x10'0020'0000, 0x1000, {}}}};
    std::ostringstream log;
    biwa::rt::WriteCoverageAsFound(dir / "coverage", modules, &log);
    biwa::rt::RecordInterpreterStart(0x10'0000'0040);
    const std::string header =
        "# Where the interpreter started in main, as offsets from its base. biwa build reads "
        "them as entries.\n";
    EXPECT_EQ(Read(dir / "coverage" / "main.tsv"), header + "0x40\n");
    biwa::rt::RecordInterpreterStart(0x10'0000'0040);
    biwa::rt::RecordInterpreterStart(0x10'0020'0010);
    biwa::rt::RecordInterpreterStart(0x10'0000'0008);
    biwa::rt::RecordInterpreterStart(0x20'0000'0000);
    EXPECT_EQ(Read(dir / "coverage" / "main.tsv"), header + "0x8\n0x40\n");
    EXPECT_TRUE(Read(dir / "coverage" / "sdk.tsv").ends_with("\n0x10\n"));
    EXPECT_EQ(log.str(),
              "biwa: the interpreter started at main+0x40; coverage/main.tsv has it for the next biwa build\n"
              "biwa: the interpreter started at sdk+0x10; coverage/sdk.tsv has it for the next biwa build\n"
              "biwa: the interpreter started at main+0x8; coverage/main.tsv has it for the next biwa build\n"
              "biwa: the interpreter started at 0x2000000000, in no module\n");

    // A file in the way of the folder: said once.
    std::ofstream(dir / "blocked") << "a file";
    std::ostringstream failed;
    biwa::rt::WriteCoverageAsFound(dir / "blocked", modules, &failed);
    biwa::rt::RecordInterpreterStart(0x10'0000'0100);
    biwa::rt::RecordInterpreterStart(0x10'0000'0104);
    EXPECT_EQ(std::ranges::count(failed.str(), '\n'), 3) << failed.str();
    EXPECT_TRUE(failed.str().contains("biwa: coverage not written: ")) << failed.str();

    biwa::rt::StopWritingCoverage();
    biwa::rt::RecordInterpreterStart(0x10'0000'0200);
    EXPECT_FALSE(Read(dir / "coverage" / "main.tsv").contains("0x200"));
    biwa::rt::ClearInterpreterStarts();
}

TEST(CoverageTest, WritesOffsetsPerModuleKeepingEarlierOnes) {
    const biwa::test::TempDir dir;
    const std::array<BiwaModule, 2> modules = {
        {{"main", 0x10'0000'0000, 0x3000, {}}, {"sdk", 0x10'0020'0000, 0x1000, {}}}};
    std::ofstream(dir / "main.tsv") << "# earlier\n0x20\n0x2ff8\n";
    biwa::rt::ClearInterpreterStarts();
    for (const std::uint64_t address : {0x10'0000'0100ULL, 0x10'0000'0020ULL, 0x10'0020'0040ULL, 0x10'0000'3000ULL}) {
        biwa::rt::RecordInterpreterStart(address);  // the last lies in no module
    }
    ASSERT_TRUE(biwa::rt::WriteCoverage(dir.path(), modules));
    EXPECT_EQ(Read(dir / "main.tsv"),
              "# Where the interpreter started in main, as offsets from its base. biwa build reads them as entries.\n"
              "0x20\n0x100\n0x2ff8\n");
    const biwa::Result<std::vector<std::uint64_t>> sdk = biwa::rt::ReadCoverage(dir / "sdk.tsv");
    ASSERT_TRUE(sdk) << sdk.error();
    EXPECT_EQ(*sdk, (std::vector<std::uint64_t>{0x40}));
    biwa::rt::ClearInterpreterStarts();
}

TEST(CoverageTest, RefusesLinesThatAreNoOffset) {
    const biwa::test::TempDir dir;
    std::ofstream(dir / "main.tsv", std::ios::binary) << "0x10\r\n0x20 \n\n# note\n40\n";
    const biwa::Result<std::vector<std::uint64_t>> offsets = biwa::rt::ReadCoverage(dir / "main.tsv");
    ASSERT_FALSE(offsets);
    EXPECT_EQ(offsets.error().code(), biwa::Errc::kCorrupt);
    EXPECT_TRUE(offsets.error().message().ends_with("main.tsv:5: '40' is not an offset like 0x1234"))
        << offsets.error().message();
    EXPECT_FALSE(biwa::rt::ReadCoverage(dir / "missing.tsv"));
}

}  // namespace
