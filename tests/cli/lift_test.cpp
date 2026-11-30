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
#include "support/cli_runner.h"
#include "support/nso_builder.h"
#include "support/pfs0_builder.h"
#include "support/temp_dir.h"

namespace {

using biwa::test::PathText;
using biwa::test::PutU32;
using biwa::test::PutU64;
using biwa::test::RunBiwa;

// A small module: .text starts with a branch and MOD0; code at 0x40 calls f at 0x50, a dynamic
// symbol. .rodata holds the symbol table, strings and DT_HASH; .data the dynamic section.
std::vector<std::byte> TestModule() {
    std::vector<std::byte> text(0x100);
    PutU32(text, 0x00, 0x14000010);  // b 0x40
    PutU32(text, 0x04, 8);           // MOD0 at 8
    std::memcpy(text.data() + 8, "MOD0", 4);
    const auto relative = [](std::uint32_t target) { return target - 8; };
    PutU32(text, 0x0C, relative(0x2000));  // .dynamic
    PutU32(text, 0x10, relative(0x2100));  // .bss
    PutU32(text, 0x14, relative(0x2200));
    PutU32(text, 0x18, relative(0x1300));  // .eh_frame_hdr: empty
    PutU32(text, 0x1C, relative(0x1300));
    PutU32(text, 0x20, relative(0x2100));
    PutU32(text, 0x40, 0x94000004);  // bl f
    PutU32(text, 0x44, 0xB4000040);  // cbz x0, 0x4c
    PutU32(text, 0x48, 0xD503201F);  // nop
    PutU32(text, 0x4C, 0xD65F03C0);  // ret
    PutU32(text, 0x50, 0xD65F03C0);  // f: ret

    std::vector<std::byte> rodata(0x300);
    PutU32(rodata, 0x18, 1);         // symbol 1: name "f"
    rodata[0x1C] = std::byte{0x12};  // global function
    rodata[0x1E] = std::byte{1};     // defined
    PutU64(rodata, 0x20, 0x50);      // value
    rodata[0x101] = std::byte{'f'};  // strings at 0x1100: "\0f\0"
    PutU32(rodata, 0x200, 1);        // DT_HASH at 0x1200: one bucket, two symbols
    PutU32(rodata, 0x204, 2);

    std::vector<std::byte> data(0x100);
    const std::vector<std::uint64_t> dynamic = {6, 0x1000, 5, 0x1100, 10, 3, 4, 0x1200, 0, 0};
    for (std::size_t i = 0; i < dynamic.size(); ++i) {
        PutU64(data, i * 8, dynamic[i]);
    }
    biwa::test::NsoBuildOptions options;
    options.segments = {text, rodata, data};
    options.bss_size = 0x100;
    return biwa::test::BuildNso(options);
}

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
