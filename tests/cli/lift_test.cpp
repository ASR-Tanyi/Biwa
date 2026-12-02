// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "biwa/cli/run.h"
#include "biwa/core/file.h"
#include "cli/test_module.h"
#include "support/cli_runner.h"
#include "support/temp_dir.h"

namespace {

using biwa::test::PathText;
using biwa::test::RunBiwa;
using biwa::test::TestModule;

class LiftTest : public testing::Test {
   protected:
    void SetUp() override {
        std::filesystem::create_directories(dir_ / "exefs");
        ASSERT_TRUE(biwa::WriteFileAtomic(dir_ / "exefs" / "main", TestModule()).has_value());
    }

    biwa::test::TempDir dir_;
};

TEST_F(LiftTest, SummarisesEachModule) {
    const auto r = RunBiwa({"lift", PathText(dir_.path())});
    EXPECT_EQ(r.code, biwa::cli::kExitOk) << r.err;
    EXPECT_EQ(r.out,
              "main     2 functions, 5 blocks, 0 jump tables, 0 import stubs, 0 other indirect branches, 0 rejected "
              "entries\n");
}

TEST_F(LiftTest, ExplainsAnAddressInsideAFunction) {
    const auto r = RunBiwa({"lift", "--explain", "main:0x48", PathText(dir_.path())});
    EXPECT_EQ(r.code, biwa::cli::kExitOk) << r.err;
    EXPECT_EQ(r.out,
              "main+0x48\n"
              "  not an entry\n"
              "  in the function at main+0x0 (module entry), 4 blocks:\n"
              "     main+0x0..main+0x4 branches to main+0x40\n"
              "     main+0x40..main+0x48 branches if to main+0x4c\n"
              "  -> main+0x48..main+0x4c falls through\n"
              "     main+0x4c..main+0x50 returns\n"
              "  code of its block:\n"
              "  -> main+0x48        d503201f  nop\n");
}

TEST_F(LiftTest, ExplainsAnEntry) {
    const auto r = RunBiwa({"lift", "--explain", "main:50", PathText(dir_.path())});
    EXPECT_EQ(r.code, biwa::cli::kExitOk) << r.err;
    EXPECT_TRUE(
        r.out.starts_with("main+0x50\n  entry: symbol f\n  in the function at main+0x50 (symbol f), 1 block:\n"))
        << r.out;
    EXPECT_TRUE(r.out.contains("main+0x50        d65f03c0  ret")) << r.out;
}

TEST_F(LiftTest, RejectsWhatItCannotUse) {
    EXPECT_EQ(RunBiwa({"lift"}).code, biwa::cli::kExitUsage);
    EXPECT_EQ(RunBiwa({"lift", "--explain", "main", PathText(dir_.path())}).code, biwa::cli::kExitUsage);
    EXPECT_EQ(RunBiwa({"lift", "--explain", "main:zz", PathText(dir_.path())}).code, biwa::cli::kExitUsage);
    const auto missing = RunBiwa({"lift", "--explain", "sdk:0x10", PathText(dir_.path())});
    EXPECT_EQ(missing.code, biwa::cli::kExitInput);
    EXPECT_TRUE(missing.err.contains("no module sdk")) << missing.err;
    EXPECT_EQ(RunBiwa({"lift", PathText(dir_ / "nothing")}).code, biwa::cli::kExitInput);
}

}  // namespace
