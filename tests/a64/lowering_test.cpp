// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/a64/lowering.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>

namespace {

using biwa::a64::Lowered;

// The C the lowering writes for `word` at `pc`, or nullopt when it does not lower it.
std::optional<std::string> AsC(std::uint32_t word, std::uint64_t pc = 0x1000) {
    biwa::a64::CallWriter writer;
    const std::optional<biwa::a64::Op> op = biwa::a64::Decode(word);
    if (!op || biwa::a64::Lower(writer, *op, word, pc) != Lowered::kDone) {
        return std::nullopt;
    }
    return writer.text;
}

TEST(A64LoweringTest, WritesTheSemanticCallsAsC) {
    EXPECT_EQ(AsC(0x91004020), "sem_addsub_imm(c, true, false, false, 0, 1, 16);\n");  // add x0, x1, #0x10
    EXPECT_EQ(AsC(0xB2400C20), "sem_logical_imm(c, true, 1, 0, 1, 15);\n");            // orr x0, x1, #0xf
    EXPECT_EQ(AsC(0x10000080, 0x1018), "sem_set_x(c, 0, 4136);\n");                    // adr x0, .+16
    EXPECT_EQ(AsC(0xB0000000, 0x12345678), "sem_set_x(c, 0, 0x12346000ull);\n");       // adrp x0, .+0x1000
    EXPECT_EQ(AsC(0xFA421020), "sem_ccmp_reg(c, true, true, 1, 2, 1, 0);\n");          // ccmp x1, x2, #0, ne
    EXPECT_EQ(AsC(0xFA431825), "sem_ccmp(c, true, true, 1, 3, 1, 5);\n");              // ccmp x1, #3, #5, ne
    EXPECT_EQ(AsC(0x9B031C20), "sem_madd(c, true, false, 0, 1, 3, 7);\n");             // madd x0, x1, x3, x7
}

TEST(A64LoweringTest, RejectsReservedFieldsAndLeavesOtherGroups) {
    biwa::a64::CallWriter writer;
    EXPECT_EQ(biwa::a64::Lower(writer, biwa::a64::Op::ADD_imm, 0x91800000, 0), Lowered::kUndefined);  // shift 2
    EXPECT_EQ(biwa::a64::Lower(writer, biwa::a64::Op::STRx_LDRx_imm_2, 0xF9400020, 0), Lowered::kOther);
    EXPECT_EQ(writer.text, "");
}

}  // namespace
