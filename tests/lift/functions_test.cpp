// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/functions.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace {

using biwa::lift::Block;
using biwa::lift::BlockExit;
using biwa::lift::Entry;
using biwa::lift::EntrySource;
using biwa::lift::JumpTable;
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

// ADRP + ADD finds an address only while the ADRP's register still holds the page: a move, a load
// or a call (X0..X18) in between ends it; a callee-saved register keeps it across a call.
TEST(FunctionsTest, ForgetsAPageWhenItsRegisterMayChange) {
    const auto finds_0x90 = [](std::uint32_t adrp, std::uint32_t between, std::uint32_t add) {
        Module module = TestModule();
        for (const auto& [at, word] : {std::pair{0x14u, adrp}, {0x18u, between}, {0x1Cu, add}}) {
            std::memcpy(&module.image[at], &word, 4);
        }
        const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, Seeds());
        return std::ranges::any_of(analysis.entries, [](const Entry& entry) { return entry.address == 0x90; });
    };
    const std::uint32_t adrp_x1 = 0x90000001;                     // adrp x1, 0
    const std::uint32_t add_x1 = 0x91024022;                      // add x2, x1, #0x90
    EXPECT_TRUE(finds_0x90(adrp_x1, 0xD503201F, add_x1));         // nop
    EXPECT_FALSE(finds_0x90(adrp_x1, 0xD2820001, add_x1));        // mov x1, #0x1000
    EXPECT_FALSE(finds_0x90(adrp_x1, 0xF9400421, add_x1));        // ldr x1, [x1, #8]
    EXPECT_FALSE(finds_0x90(adrp_x1, 0x9400000A, add_x1));        // bl f1
    EXPECT_TRUE(finds_0x90(0x90000013, 0x9400000A, 0x91024262));  // adrp x19, 0; bl f1; add x2, x19, #0x90
    // Neither ADRP to XZR nor an ADD from SP pairs a page.
    EXPECT_FALSE(finds_0x90(0x9000001F, 0xD503201F, 0x910243E2));  // adrp xzr, 0; nop; add x2, sp, #0x90
}

// Only ADD #:lo12: (no LSL #12) after ADRP makes an address constant: offset arithmetic on the page
// does not.
TEST(FunctionsTest, PairsAPageOnlyWithAnUnshiftedAdd) {
    const auto finds_0x1000 = [](std::uint32_t adrp, std::uint32_t add) {
        Module module = TestModule();
        module.image.resize(0x2000);
        module.text = {0, 0x2000};
        const std::uint32_t ret = 0xD65F03C0;
        std::memcpy(&module.image[0x1000], &ret, 4);
        for (const auto& [at, word] : {std::pair{0x14u, adrp}, {0x18u, add}}) {
            std::memcpy(&module.image[at], &word, 4);
        }
        const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, Seeds());
        return std::ranges::any_of(analysis.entries, [](const Entry& entry) { return entry.address == 0x1000; });
    };
    EXPECT_FALSE(finds_0x1000(0x90000001, 0x91400422));  // adrp x1, 0; add x2, x1, #1, lsl #12
    EXPECT_TRUE(finds_0x1000(0xB0000001, 0x91000022));   // adrp x1, 0x1000; add x2, x1, #0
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

// Four functions with Clang's jump tables (bytes from an ADR base with a MOV of the index, halfwords
// entered by B.LS, 32-bit offsets from the table itself, an index masked again after the check)
// and a PLT stub.
Module JumpTableModule() {
    const std::vector<std::pair<std::uint64_t, std::uint32_t>> code = {
        {0x000, 0x71000C1F},  // f: cmp w0, #3
        {0x004, 0x54000208},  // b.hi 0x44
        {0x008, 0x2A0003E8},  // mov w8, w0
        {0x00C, 0xD503201F},  // nop
        {0x010, 0x10007F89},  // adr x9, 0x1000: a table of bytes
        {0x014, 0x1000008A},  // adr x10, 0x24
        {0x018, 0x3868692B},  // ldrb w11, [x9, x8]
        {0x01C, 0x8B0B094A},  // add x10, x10, x11, lsl #2
        {0x020, 0xD61F0140},  // br x10
        {0x024, 0x52800020},  // mov w0, #1
        {0x028, 0xD65F03C0},  // ret
        {0x02C, 0x52800040},  // mov w0, #2
        {0x030, 0xD65F03C0},  // ret
        {0x034, 0x52800060},  // mov w0, #3
        {0x038, 0xD65F03C0},  // ret
        {0x03C, 0x52800080},  // mov w0, #4
        {0x040, 0xD65F03C0},  // ret
        {0x044, 0x52800000},  // mov w0, #0
        {0x048, 0xD65F03C0},  // ret
        {0x080, 0x51001408},  // g: sub w8, w0, #5
        {0x084, 0x7100091F},  // cmp w8, #2
        {0x088, 0x54000049},  // b.ls 0x90
        {0x08C, 0x1400000D},  // b 0xc0
        {0x090, 0xB0000009},  // adrp x9, 0x1000
        {0x094, 0x91004129},  // add x9, x9, #0x10: a table of halfwords
        {0x098, 0x1000008A},  // adr x10, 0xa8
        {0x09C, 0x7868792B},  // ldrh w11, [x9, x8, lsl #1]
        {0x0A0, 0x8B0B094A},  // add x10, x10, x11, lsl #2
        {0x0A4, 0xD61F0140},  // br x10
        {0x0A8, 0x528000A0},  // mov w0, #5
        {0x0AC, 0xD65F03C0},  // ret
        {0x0B0, 0x528000C0},  // mov w0, #6
        {0x0B4, 0xD65F03C0},  // ret
        {0x0B8, 0x528000E0},  // mov w0, #7
        {0x0BC, 0xD65F03C0},  // ret
        {0x0C0, 0x52800000},  // mov w0, #0
        {0x0C4, 0xD65F03C0},  // ret
        {0x100, 0x7100041F},  // h: cmp w0, #1
        {0x104, 0x54000128},  // b.hi 0x128
        {0x108, 0xB0000009},  // adrp x9, 0x1000
        {0x10C, 0x91008129},  // add x9, x9, #0x20: a table of offsets from itself
        {0x110, 0xB8A0592A},  // ldrsw x10, [x9, w0, uxtw #2]
        {0x114, 0x8B0A012A},  // add x10, x9, x10
        {0x118, 0xD61F0140},  // br x10
        {0x11C, 0xD65F03C0},  // ret
        {0x120, 0x52800020},  // mov w0, #1
        {0x124, 0xD65F03C0},  // ret
        {0x128, 0xD61F00A0},  // br x5: no table
        {0x180, 0xD0000010},  // plt: adrp x16, 0x2000
        {0x184, 0xF9400E11},  // ldr x17, [x16, #0x18]
        {0x188, 0x91006210},  // add x16, x16, #0x18
        {0x18C, 0xD61F0220},  // br x17
        {0x1C0, 0x12001C28},  // k: and w8, w1, #0xff
        {0x1C4, 0x7100091F},  // cmp w8, #2
        {0x1C8, 0x54000188},  // b.hi 0x1f8
        {0x1CC, 0x12001C29},  // and w9, w1, #0xff: the same value as w8
        {0x1D0, 0x1000718C},  // adr x12, 0x1000
        {0x1D4, 0x1000008A},  // adr x10, 0x1e4
        {0x1D8, 0x3869698B},  // ldrb w11, [x12, x9]
        {0x1DC, 0x8B0B094A},  // add x10, x10, x11, lsl #2
        {0x1E0, 0xD61F0140},  // br x10
        {0x1E4, 0xD65F03C0},  // ret
        {0x1E8, 0xD503201F},  // nop
        {0x1EC, 0xD65F03C0},  // ret
        {0x1F0, 0xD503201F},  // nop
        {0x1F4, 0xD65F03C0},  // ret
        {0x1F8, 0xD65F03C0},  // ret
    };
    Module module;
    module.image.resize(0x2020);
    module.text = {0, 0x200};
    module.rodata = {0x1000, 0x1030};
    module.data = {0x2000, 0x2020};
    for (const auto& [at, word] : code) {
        std::memcpy(&module.image[at], &word, 4);
    }
    const std::vector<std::uint8_t> tables = {
        0,    2,    4,    6,    0,    0,    0,    0,   0, 0, 0, 0, 0, 0, 0, 0,  // 0x1000
        0,    0,    2,    0,    4,    0,    0,    0,   0, 0, 0, 0, 0, 0, 0, 0,  // 0x1010
        0xFC, 0xF0, 0xFF, 0xFF, 0x00, 0xF1, 0xFF, 0xFF};                        // 0x1020
    std::memcpy(&module.image[0x1000], tables.data(), tables.size());
    module.fdes = {{0x000, 0x4C, 0}, {0x080, 0x48, 0}, {0x100, 0x2C, 0}, {0x1C0, 0x3C, 0}};
    return module;
}

TEST(FunctionsTest, FollowsJumpTablesAndPltStubs) {
    const std::vector<Entry> seeds = {{0x000, EntrySource::kModuleEntry, 0},
                                      {0x080, EntrySource::kFde, 1},
                                      {0x100, EntrySource::kFde, 2},
                                      {0x180, EntrySource::kProfile, 0},
                                      {0x1C0, EntrySource::kFde, 3}};
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(JumpTableModule(), seeds);
    ASSERT_EQ(analysis.functions.size(), 5u);
    const auto& f = analysis.functions[0];
    EXPECT_EQ(f.blocks, (std::vector<Block>{{0x00, 0x08, BlockExit::kConditional, 0x44},
                                            {0x08, 0x24, BlockExit::kJumpTable, 0x1000},
                                            {0x24, 0x2C, BlockExit::kReturn, 0},
                                            {0x2C, 0x34, BlockExit::kReturn, 0},
                                            {0x34, 0x3C, BlockExit::kReturn, 0},
                                            {0x3C, 0x44, BlockExit::kReturn, 0},
                                            {0x44, 0x4C, BlockExit::kReturn, 0}}));
    EXPECT_EQ(f.jump_tables, (std::vector<JumpTable>{{0x20, 0x1000, 0x24, 1, false, 2, 4, {0x24, 0x2C, 0x34, 0x3C}}}));
    const auto& g = analysis.functions[1];
    EXPECT_EQ(g.blocks[2], (Block{0x90, 0xA8, BlockExit::kJumpTable, 0x1010}));
    EXPECT_EQ(g.jump_tables, (std::vector<JumpTable>{{0xA4, 0x1010, 0xA8, 2, false, 2, 3, {0xA8, 0xB0, 0xB8}}}));
    const auto& h = analysis.functions[2];
    EXPECT_EQ(h.blocks, (std::vector<Block>{{0x100, 0x108, BlockExit::kConditional, 0x128},
                                            {0x108, 0x11C, BlockExit::kJumpTable, 0x1020},
                                            {0x11C, 0x120, BlockExit::kReturn, 0},
                                            {0x120, 0x128, BlockExit::kReturn, 0},
                                            {0x128, 0x12C, BlockExit::kIndirect, 0}}));
    EXPECT_EQ(h.jump_tables, (std::vector<JumpTable>{{0x118, 0x1020, 0x1020, 4, true, 0, 2, {0x11C, 0x120}}}));
    EXPECT_EQ(analysis.functions[3].blocks, (std::vector<Block>{{0x180, 0x190, BlockExit::kImport, 0x2018}}));
    EXPECT_EQ(analysis.functions[4].jump_tables,
              (std::vector<JumpTable>{{0x1E0, 0x1000, 0x1E4, 1, false, 2, 3, {0x1E4, 0x1EC, 0x1F4}}}));
}

// B.AL and B.NV always branch: the code after them is not reached through them.
TEST(FunctionsTest, TakesBAlAsABranch) {
    Module module = TestModule();
    const std::uint32_t b_al = 0x5400004E;  // b.al 0x14, in place of b 0x14
    std::memcpy(&module.image[0x0C], &b_al, 4);
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, Seeds());
    EXPECT_EQ(analysis.functions[0].blocks[1], (Block{0x08, 0x10, BlockExit::kBranch, 0x14}));
}

// The slice looks past instructions that only seem to write the index: CCMN's flags field and a
// SIMD load's base register without writeback.
TEST(FunctionsTest, SeesPastInstructionsThatDoNotWriteTheIndex) {
    for (const std::uint32_t word : {0xBA400828u, 0xFD400100u}) {  // ccmn x1, #0, #8, eq; ldr d0, [x8]
        Module module = JumpTableModule();
        std::memcpy(&module.image[0x0C], &word, 4);  // in place of the nop after mov w8, w0
        const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, {{0x000, EntrySource::kModuleEntry, 0}});
        EXPECT_EQ(analysis.functions[0].jump_tables.size(), 1u) << std::hex << word;
    }
}

// The ADD's extend applies to the loaded entry: SXTB makes 0xFE a step back.
TEST(FunctionsTest, ExtendsTableEntriesAsTheAddDoes) {
    Module module = JumpTableModule();
    const std::uint32_t add = 0x8B2B894A;  // add x10, x10, w11, sxtb #2
    std::memcpy(&module.image[0x1C], &add, 4);
    module.image[0x1003] = std::byte{0xFE};
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, {{0x000, EntrySource::kModuleEntry, 0}});
    ASSERT_EQ(analysis.functions[0].jump_tables.size(), 1u);
    EXPECT_EQ(analysis.functions[0].jump_tables[0].targets, (std::vector<std::uint64_t>{0x1C, 0x24, 0x2C, 0x34}));
}

// A PLT stub's ADD and LDR name the same slot; otherwise it is no stub.
TEST(FunctionsTest, RecognisesOnlyConsistentPltStubs) {
    Module module = JumpTableModule();
    const std::uint32_t add = 0x91008210;  // add x16, x16, #0x20, while the LDR reads #0x18
    std::memcpy(&module.image[0x188], &add, 4);
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, {{0x180, EntrySource::kProfile, 0}});
    EXPECT_EQ(analysis.functions[0].blocks, (std::vector<Block>{{0x180, 0x190, BlockExit::kIndirect, 0}}));
}

// A table whose bounds check is missing, or whose entries leave the function, stays an indirect
// jump through dispatch.
TEST(FunctionsTest, LeavesTablesItCannotBoundIndirect) {
    Module module = JumpTableModule();
    const std::uint32_t nop = 0xD503201F;
    std::memcpy(&module.image[0x000], &nop, 4);  // f without its CMP
    module.image[0x1010 + 4] = std::byte{0x40};  // g's third entry far outside g
    const std::vector<Entry> seeds = {{0x000, EntrySource::kModuleEntry, 0}, {0x080, EntrySource::kFde, 1}};
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, seeds);
    ASSERT_EQ(analysis.functions.size(), 2u);
    EXPECT_EQ(analysis.functions[0].blocks[1], (Block{0x08, 0x24, BlockExit::kIndirect, 0}));
    EXPECT_TRUE(analysis.functions[0].jump_tables.empty());
    EXPECT_EQ(analysis.functions[1].blocks[2], (Block{0x90, 0xA8, BlockExit::kIndirect, 0}));
}

// A table bounded by the index's AND alone, as Clang emits for `switch (x & 3)` covering every
// value: f at 0 in an FDE of 0x3C bytes, its table of bytes at 0x1000.
Module MaskedTableModule() {
    const std::vector<std::pair<std::uint64_t, std::uint32_t>> code = {
        {0x00, 0x12000408},  // f: and w8, w0, #3
        {0x04, 0x10007FE9},  // adr x9, 0x1000
        {0x08, 0x100000AA},  // adr x10, 0x1c
        {0x0C, 0x3868692B},  // ldrb w11, [x9, x8]
        {0x10, 0x8B0B094A},  // add x10, x10, x11, lsl #2
        {0x14, 0xD61F0140},  // br x10
        {0x18, 0xD503201F},  // nop
        {0x1C, 0x52800020},  // mov w0, #1
        {0x20, 0xD65F03C0},  // ret
        {0x24, 0x52800040},  // mov w0, #2
        {0x28, 0xD65F03C0},  // ret
        {0x2C, 0x52800060},  // mov w0, #3
        {0x30, 0xD65F03C0},  // ret
        {0x34, 0x52800080},  // mov w0, #4
        {0x38, 0xD65F03C0},  // ret
    };
    Module module;
    module.image.resize(0x1100);
    module.text = {0, 0x100};
    module.rodata = {0x1000, 0x1100};
    for (const auto& [at, word] : code) {
        std::memcpy(&module.image[at], &word, 4);
    }
    const std::vector<std::uint8_t> entries = {0, 2, 4, 6};
    std::memcpy(&module.image[0x1000], entries.data(), entries.size());
    module.fdes = {{0x00, 0x3C, 0}};
    return module;
}

std::vector<JumpTable> MaskedTables(const Module& module) {
    return biwa::lift::Analyze(module, {{0x00, EntrySource::kModuleEntry, 0}}).functions.at(0).jump_tables;
}

// With no CMP, the AND bounds the index: 2^k entries.
TEST(FunctionsTest, BoundsATableByTheIndexsMask) {
    const biwa::lift::Analysis analysis =
        biwa::lift::Analyze(MaskedTableModule(), {{0x00, EntrySource::kModuleEntry, 0}});
    ASSERT_EQ(analysis.functions.size(), 1u);
    EXPECT_EQ(analysis.functions[0].blocks, (std::vector<Block>{{0x00, 0x18, BlockExit::kJumpTable, 0x1000},
                                                                {0x1C, 0x24, BlockExit::kReturn, 0},
                                                                {0x24, 0x2C, BlockExit::kReturn, 0},
                                                                {0x2C, 0x34, BlockExit::kReturn, 0},
                                                                {0x34, 0x3C, BlockExit::kReturn, 0}}));
    EXPECT_EQ(analysis.functions[0].jump_tables,
              (std::vector<JumpTable>{{0x14, 0x1000, 0x1C, 1, false, 2, 4, {0x1C, 0x24, 0x2C, 0x34}}}));

    // A byte's mask is the most: 256 entries (the rest of the table zeros, so the first target).
    Module byte = MaskedTableModule();
    const std::uint32_t and_ff = 0x12001C08;  // and w8, w0, #0xff
    std::memcpy(&byte.image[0x00], &and_ff, 4);
    const std::vector<JumpTable> tables = MaskedTables(byte);
    ASSERT_EQ(tables.size(), 1u);
    EXPECT_EQ(tables[0].count, 256u);
    EXPECT_EQ(tables[0].targets, (std::vector<std::uint64_t>{0x1C, 0x24, 0x2C, 0x34}));
}

// Only a low-bit mask of at most 256 entries bounds a table, all its targets in the function's code;
// otherwise the BR stays indirect.
TEST(FunctionsTest, BoundsByAMaskOnlyWhenItSurelyHolds) {
    const auto with = [](std::uint64_t at, std::uint32_t word) {
        Module module = MaskedTableModule();
        std::memcpy(&module.image[at], &word, 4);
        return module;
    };
    EXPECT_TRUE(MaskedTables(with(0x00, 0x121F0408)).empty());  // and w8, w0, #6: not the low bits
    EXPECT_TRUE(MaskedTables(with(0x00, 0x12002008)).empty());  // and w8, w0, #0x1ff: 512 entries
    EXPECT_TRUE(MaskedTables(with(0x00, 0x12000409)).empty());  // and w9, w0, #3: not the index
    Module outside = MaskedTableModule();
    outside.image[0x1001] = std::byte{0xFF};  // 0x1c + 0x3fc: past .text
    EXPECT_TRUE(MaskedTables(outside).empty());
    Module other = MaskedTableModule();
    other.fdes = {{0x00, 0x2C, 0}, {0x2C, 0x10, 0}};  // the last two targets in another function
    EXPECT_TRUE(MaskedTables(other).empty());
}

// The bits an index was taken from bound it as a mask does: a UBFX's, or a shift's of a loaded byte.
TEST(FunctionsTest, BoundsATableByTheFieldItsIndexIs) {
    const auto with = [](const std::vector<std::pair<std::uint64_t, std::uint32_t>>& code) {
        Module module = MaskedTableModule();
        for (const auto& [at, word] : code) {
            std::memcpy(&module.image[at], &word, 4);
        }
        return MaskedTables(module);
    };
    const std::vector<std::uint64_t> targets = {0x1C, 0x24, 0x2C, 0x34};
    EXPECT_EQ(with({{0x00, 0x53061C08}}),  // ubfx w8, w0, #6, #2
              (std::vector<JumpTable>{{0x14, 0x1000, 0x1C, 1, false, 2, 4, targets}}));
    EXPECT_TRUE(with({{0x00, 0x53057C08}}).empty());  // lsr w8, w0, #5: 27 bits
    EXPECT_TRUE(with({{0x00, 0x531E7408}}).empty());  // lsl w8, w0, #2
    std::vector<std::pair<std::uint64_t, std::uint32_t>> byte = {
        {0x00, 0x39400008},  // ldrb w8, [x0]
        {0x04, 0x53067D08},  // lsr w8, w8, #6: two bits left
        {0x08, 0x10007FC9},  // adr x9, 0x1000
        {0x0C, 0x1000008A},  // adr x10, 0x1c
        {0x10, 0x3868692B},  // ldrb w11, [x9, x8]
        {0x14, 0x8B0B094A},  // add x10, x10, x11, lsl #2
        {0x18, 0xD61F0140},  // br x10
    };
    EXPECT_EQ(with(byte), (std::vector<JumpTable>{{0x18, 0x1000, 0x1C, 1, false, 2, 4, targets}}));
    byte[0].second = 0x2A0003E8;  // mov w8, w0: 26 bits left
    EXPECT_TRUE(with(byte).empty());
}

// A table's code the compiler moved away from its bounds check, past another check: the descent's
// path to it has the check, wherever it lies.
TEST(FunctionsTest, BoundsATableAlongThePathToIt) {
    const std::vector<std::pair<std::uint64_t, std::uint32_t>> code = {
        {0x00, 0x71000C1F},  // f: cmp w0, #3
        {0x04, 0x54000148},  // b.hi 0x2c
        {0x08, 0x2A0003E8},  // mov w8, w0
        {0x0C, 0x34000041},  // cbz w1, 0x14: checks something else
        {0x10, 0xD503201F},  // nop
        {0x14, 0x14000009},  // b 0x38: to the table's code
        {0x18, 0x52800020},  // mov w0, #1
        {0x1C, 0xD65F03C0},  // ret
        {0x20, 0x52800040},  // mov w0, #2
        {0x24, 0xD65F03C0},  // ret
        {0x28, 0xD503201F},  // nop
        {0x2C, 0x7100043F},  // cmp w1, #1
        {0x30, 0x54FFFF60},  // b.eq 0x1c
        {0x34, 0xD65F03C0},  // ret
        {0x38, 0x10007E49},  // adr x9, 0x1000
        {0x3C, 0x10FFFEEA},  // adr x10, 0x18
        {0x40, 0x3868692B},  // ldrb w11, [x9, x8]
        {0x44, 0x8B0B094A},  // add x10, x10, x11, lsl #2
        {0x48, 0xD61F0140},  // br x10
    };
    Module module;
    module.image.resize(0x1100);
    module.text = {0, 0x100};
    module.rodata = {0x1000, 0x1100};
    for (const auto& [at, word] : code) {
        std::memcpy(&module.image[at], &word, 4);
    }
    module.image[0x1001] = std::byte{2};
    module.image[0x1002] = std::byte{4};
    module.fdes = {{0x00, 0x4C, 0}};
    EXPECT_EQ(MaskedTables(module), (std::vector<JumpTable>{{0x48, 0x1000, 0x18, 1, false, 2, 4, {0x18, 0x20, 0x28}}}));
    const std::uint32_t nop = 0xD503201F;
    std::memcpy(&module.image[0x00], &nop, 4);  // without its check
    EXPECT_TRUE(MaskedTables(module).empty());
}

// Ignored ranges are data: no entries there, and the code before them stops where they start.
TEST(FunctionsTest, LeavesIgnoredRangesAlone) {
    std::vector<Entry> seeds = Seeds();
    seeds.push_back({0x08, EntrySource::kProfile, 0});
    const biwa::lift::AnalysisOptions options{.ignored = {{0x90, 0x94}, {0x08, 0x10}}, .jump_tables = {}};
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(TestModule(), seeds, options);
    const std::vector<Entry> entries = {
        {0x00, EntrySource::kModuleEntry, 0}, {0x40, EntrySource::kFde, 1},        {0x60, EntrySource::kFde, 2},
        {0x80, EntrySource::kCall, 0x44},     {0xA4, EntrySource::kAddress, 0x1C},
    };
    EXPECT_EQ(analysis.entries, entries);
    ASSERT_EQ(analysis.functions.size(), entries.size());
    // CBZ's fallthrough is data, and with the B gone, 0x14 is no label.
    EXPECT_EQ(analysis.functions[0].blocks, (std::vector<Block>{{0x00, 0x08, BlockExit::kConditional, 0x10},
                                                                {0x10, 0x24, BlockExit::kTailCall, 0x60}}));
}

// A table the profile gives is used for its BR, though the slice finds none there; targets that
// are not code are left to dispatch.
TEST(FunctionsTest, UsesTheProfilesJumpTables) {
    Module module = JumpTableModule();
    const std::uint32_t nop = 0xD503201F;
    std::memcpy(&module.image[0x000], &nop, 4);  // f without its CMP
    module.image[0x1004] = std::byte{0xFF};      // a fifth entry, far outside .text
    const biwa::lift::AnalysisOptions options{
        .ignored = {},
        .jump_tables = {
            {.branch = 0x20, .table = 0x1000, .base = 0x24, .entry_size = 1, .shift = 2, .count = 5, .targets = {}}}};
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, {{0x000, EntrySource::kModuleEntry, 0}}, options);
    ASSERT_EQ(analysis.functions.size(), 1u);
    EXPECT_EQ(analysis.functions[0].blocks[1], (Block{0x08, 0x24, BlockExit::kJumpTable, 0x1000}));
    EXPECT_EQ(analysis.functions[0].jump_tables,
              (std::vector<JumpTable>{{0x20, 0x1000, 0x24, 1, false, 2, 5, {0x24, 0x2C, 0x34, 0x3C}}}));

    // Signed entries step back from the base.
    module.image[0x1003] = std::byte{0xFE};
    biwa::lift::AnalysisOptions back = options;
    back.jump_tables[0].is_signed = true;
    back.jump_tables[0].count = 4;
    EXPECT_EQ(
        biwa::lift::Analyze(module, {{0x000, EntrySource::kModuleEntry, 0}}, back).functions[0].jump_tables[0].targets,
        (std::vector<std::uint64_t>{0x1C, 0x24, 0x2C, 0x34}));
}

// A module of `words` from 0 in .text (0x100 bytes), with room for a GOT at 0x1000.
Module SmallModule(const std::vector<std::pair<std::uint64_t, std::uint32_t>>& words) {
    Module module;
    module.image.resize(0x1100);
    module.text = {0, 0x100};
    for (const auto& [at, word] : words) {
        std::memcpy(&module.image[at], &word, 4);
    }
    return module;
}

// Landing pads start blocks of their FDE's function, though nothing branches there.
TEST(FunctionsTest, FollowsLandingPads) {
    Module module = SmallModule({
        {0x00, 0x94000010},  // bl 0x40
        {0x04, 0xD65F03C0},  // ret
        {0x08, 0xD2800020},  // landing pad: mov x0, #1
        {0x0C, 0xD65F03C0},  // ret
        {0x40, 0xD65F03C0},  // ret
    });
    module.fdes = {{.begin = 0x00, .size = 0x10, .lsda = 0x80, .landing_pads = {0x08}}, {0x40, 4, 0}};
    const biwa::lift::Analysis analysis =
        biwa::lift::Analyze(module, {{0x00, EntrySource::kFde, 0}, {0x40, EntrySource::kFde, 1}});
    ASSERT_EQ(analysis.functions.size(), 2u);
    EXPECT_EQ(analysis.functions[0].blocks,
              (std::vector<Block>{{0x00, 0x08, BlockExit::kReturn, 0}, {0x08, 0x10, BlockExit::kReturn, 0}}));
    EXPECT_EQ(analysis.functions[0].resume_sites, (std::vector<std::uint64_t>{0x08}));
    EXPECT_TRUE(analysis.functions[1].resume_sites.empty());
}

// After a BL to setjmp, defined in the module or imported through a PLT stub, code resumes a
// second time: the next instruction starts a block and is a resume site.
TEST(FunctionsTest, MarksWhereSetjmpReturnsAgain) {
    const std::vector<std::pair<std::uint64_t, std::uint32_t>> code = {
        {0x00, 0x94000008},  // bl 0x20
        {0x04, 0x35000040},  // cbnz w0, 0x0c
        {0x08, 0xD65F03C0},  // ret
        {0x0C, 0xD65F03C0},  // ret
        {0x20, 0xB0000010},  // adrp x16, 0x1000 (a PLT stub, or setjmp itself)
        {0x24, 0xF9400E11},  // ldr x17, [x16, #0x18]
        {0x28, 0x91006210},  // add x16, x16, #0x18
        {0x2C, 0xD61F0220},  // br x17
    };
    const std::vector<Entry> seeds = {{0x00, EntrySource::kModuleEntry, 0}};
    Module plain = SmallModule(code);
    EXPECT_TRUE(biwa::lift::Analyze(plain, seeds).functions[0].resume_sites.empty());

    Module imported = SmallModule(code);
    imported.symbols = {{}, {.name = "_setjmp", .value = 0, .size = 0, .type = 2, .binding = 1, .defined = false}};
    imported.relocations = {{.offset = 0x1018, .type = biwa::lift::kRelocJumpSlot, .symbol = 1, .addend = 0}};
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(imported, seeds);
    EXPECT_EQ(analysis.functions[0].resume_sites, (std::vector<std::uint64_t>{0x04}));
    EXPECT_EQ(analysis.functions[0].blocks[0], (Block{0x00, 0x04, BlockExit::kFallthrough, 0}));

    Module defined = SmallModule(code);
    defined.symbols = {{}, {.name = "setjmp", .value = 0x20, .size = 0x10, .type = 2, .binding = 1, .defined = true}};
    EXPECT_EQ(biwa::lift::Analyze(defined, seeds).functions[0].resume_sites, (std::vector<std::uint64_t>{0x04}));
}

}  // namespace
