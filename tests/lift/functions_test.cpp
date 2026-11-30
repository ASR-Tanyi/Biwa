// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/functions.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace {

using biwa::lift::Block;
using biwa::lift::BlockExit;
using biwa::lift::Entry;
using biwa::lift::EntrySource;
using biwa::lift::Module;

// .text from 0 with three FDEs: f0 at 0 (0x24 bytes), f1 at 0x40 (8), f2 at 0x60 (0x10); code
// without FDEs at 0x80, 0x90 and 0xA4, and a zero word at 0xA0.
Module TestModule() {
    const std::vector<std::pair<std::uint64_t, std::uint32_t>> code = {
        {0x00, 0x94000010},  // bl f1
        {0x04, 0xB4000060},  // cbz x0, 0x10
        {0x08, 0x91000400},  // add x0, x0, #1
        {0x0C, 0x14000002},  // b 0x14
        {0x10, 0xD1000400},  // sub x0, x0, #1
        {0x14, 0x90000001},  // adrp x1, 0
        {0x18, 0x91024021},  // add x1, x1, #0x90: a function only used by address
        {0x1C, 0x10000443},  // adr x3, 0xA4
        {0x20, 0x14000010},  // b f2: a tail call
        {0x40, 0xD2800020},  // f1: mov x0, #1
        {0x44, 0x9400000F},  // bl 0x80, which does not return
        {0x60, 0xF1000C1F},  // f2: cmp x0, #3
        {0x64, 0x54000040},  // b.eq 0x6C
        {0x68, 0xD4200020},  // brk #1
        {0x6C, 0xD61F0040},  // br x2
        {0x80, 0x14000000},  // b 0x80
        {0x90, 0xD65F03C0},  // ret
        {0xA4, 0x17FFFFD7},  // b 0: a tail call into f0
    };
    Module module;
    module.image.resize(0x100);
    module.text = {0, 0x100};
    for (const auto& [at, word] : code) {
        std::memcpy(&module.image[at], &word, 4);
    }
    module.fdes = {{0x00, 0x24, 0}, {0x40, 0x08, 0}, {0x60, 0x10, 0}};
    return module;
}

std::vector<Entry> Seeds() {
    return {{0x00, EntrySource::kModuleEntry, 0},
            {0x40, EntrySource::kFde, 1},
            {0x60, EntrySource::kFde, 2},
            {0xA0, EntrySource::kRelocation, 0x1000}};
}

TEST(FunctionsTest, FollowsCallsBranchesAndAddresses) {
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(TestModule(), Seeds());
    const std::vector<Entry> entries = {
        {0x00, EntrySource::kModuleEntry, 0}, {0x40, EntrySource::kFde, 1},        {0x60, EntrySource::kFde, 2},
        {0x80, EntrySource::kCall, 0x44},     {0x90, EntrySource::kAddress, 0x18}, {0xA4, EntrySource::kAddress, 0x1C},
    };
    EXPECT_EQ(analysis.entries, entries);
    EXPECT_EQ(analysis.rejected, (std::vector<Entry>{{0xA0, EntrySource::kRelocation, 0x1000}}));
    ASSERT_EQ(analysis.functions.size(), entries.size());

    const auto& f0 = analysis.functions[0];
    EXPECT_EQ(f0.entry, 0u);
    EXPECT_EQ(f0.blocks, (std::vector<Block>{{0x00, 0x08, BlockExit::kConditional, 0x10},
                                             {0x08, 0x10, BlockExit::kBranch, 0x14},
                                             {0x10, 0x14, BlockExit::kFallthrough, 0},
                                             {0x14, 0x24, BlockExit::kTailCall, 0x60}}));
    EXPECT_EQ(f0.calls, (std::vector<std::uint64_t>{0x40}));
    // f1 calls a function that does not return: the code stops at the end of its FDE.
    EXPECT_EQ(analysis.functions[1].blocks, (std::vector<Block>{{0x40, 0x48, BlockExit::kOutOfRange, 0}}));
    EXPECT_EQ(analysis.functions[1].calls, (std::vector<std::uint64_t>{0x80}));
    EXPECT_EQ(analysis.functions[2].blocks, (std::vector<Block>{{0x60, 0x68, BlockExit::kConditional, 0x6C},
                                                                {0x68, 0x6C, BlockExit::kTrap, 0},
                                                                {0x6C, 0x70, BlockExit::kIndirect, 0}}));
    EXPECT_EQ(analysis.functions[3].blocks, (std::vector<Block>{{0x80, 0x84, BlockExit::kBranch, 0x80}}));
    EXPECT_EQ(analysis.functions[4].blocks, (std::vector<Block>{{0x90, 0x94, BlockExit::kReturn, 0}}));
    EXPECT_EQ(analysis.functions[5].blocks, (std::vector<Block>{{0xA4, 0xA8, BlockExit::kTailCall, 0}}));
}

// An ADR to a label inside its FDE (a jump-table base, say) is not an entry.
TEST(FunctionsTest, AddressConstantsInsideAnFdeAreNotEntries) {
    Module module = TestModule();
    const std::uint32_t adr = 0x10FFFFC3;  // adr x3, 0x14
    std::memcpy(&module.image[0x1C], &adr, 4);
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, Seeds());
    ASSERT_EQ(analysis.entries.size(), 5u);  // 0xA4 is no longer found, and 0x14 is no entry
    EXPECT_EQ(analysis.entries[1].address, 0x40u);
}

// An entry inside an FDE (here one a profile lists) gets a function of its own, but branches to
// it from its FDE stay branches.
TEST(FunctionsTest, KeepsBranchesToAnEntryInsideTheirFde) {
    std::vector<Entry> seeds = Seeds();
    seeds.push_back({0x14, EntrySource::kProfile, 0});
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(TestModule(), seeds);
    ASSERT_EQ(analysis.entries.size(), 7u);
    EXPECT_EQ(analysis.entries[1], (Entry{0x14, EntrySource::kProfile, 0}));
    EXPECT_EQ(analysis.functions[0].blocks[1], (Block{0x08, 0x10, BlockExit::kBranch, 0x14}));
    EXPECT_EQ(analysis.functions[1].blocks, (std::vector<Block>{{0x14, 0x24, BlockExit::kTailCall, 0x60}}));
}

}  // namespace
