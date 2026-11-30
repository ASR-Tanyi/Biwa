// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/a64/lowering.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>

namespace {

using biwa::a64::Lowered;
using biwa::a64::Op;

// The C the lowering writes for `word` at `pc`, or nullopt when it does not lower it.
std::optional<std::string> AsC(std::uint32_t word, std::uint64_t pc = 0x1000) {
    biwa::a64::CallWriter writer;
    const std::optional<Op> op = biwa::a64::Decode(word);
    if (!op || biwa::a64::Lower(writer, *op, word, pc) != Lowered::kDone) {
        return std::nullopt;
    }
    return writer.text;
}

TEST(A64LoweringTest, WritesTheOperationsAsC) {
    EXPECT_EQ(AsC(0x91004020), "c->x[0] = sem_addsub(true, false, c->x[1], 16);\n");      // add x0, x1, #0x10
    EXPECT_EQ(AsC(0x9100003F), "c->sp = sem_addsub(true, false, c->x[1], 0);\n");         // mov sp, x1
    EXPECT_EQ(AsC(0xF100083F), "c->nzcv = sem_addsub_flags(true, true, c->x[1], 2);\n");  // cmp x1, #2
    EXPECT_EQ(AsC(0xB2400C20), "c->x[0] = sem_logical(true, 1, false, c->x[1], 15);\n");  // orr x0, x1, #0xf
    EXPECT_EQ(AsC(0xAA0103E0), "c->x[0] = sem_logical(true, 1, false, 0, c->x[1]);\n");   // mov x0, x1
    EXPECT_EQ(AsC(0x52A00020), "c->x[0] = 0x10000ull;\n");                                // mov w0, #0x10000
    EXPECT_EQ(AsC(0x10000080, 0x1018), "c->x[0] = 4136;\n");                              // adr x0, .+16
    EXPECT_EQ(AsC(0xB0000000, 0x12345678), "c->x[0] = 0x12346000ull;\n");                 // adrp x0, .+0x1000
    EXPECT_EQ(AsC(0xFA421020),
              "c->nzcv = sem_ccmp(true, true, c->x[1], c->x[2], c->nzcv, 1, 0);\n");              // ccmp x1, x2, #0, ne
    EXPECT_EQ(AsC(0xFA431825), "c->nzcv = sem_ccmp(true, true, c->x[1], 3, c->nzcv, 1, 5);\n");   // ccmp x1, #3, #5, ne
    EXPECT_EQ(AsC(0x9B031C20), "c->x[0] = sem_madd(true, false, c->x[1], c->x[3], c->x[7]);\n");  // madd x0, x1, x3, x7
    EXPECT_EQ(
        AsC(0x8B020C20),
        "c->x[0] = sem_addsub(true, false, c->x[1], sem_shift(true, c->x[2], 0, 3));\n");  // add x0, x1, x2, lsl #3
    EXPECT_EQ(AsC(0xEA020020),
              "c->x[0] = sem_logical(true, 3, false, c->x[1], c->x[2]);\n"
              "c->nzcv = sem_nz(true, sem_logical(true, 3, false, c->x[1], c->x[2]));\n");  // ands x0, x1, x2
}

TEST(A64LoweringTest, WritesLoadsAndStoresAsC) {
    EXPECT_EQ(AsC(0xF9400020), "c->x[0] = sem_load(c->x[1], 3, 1);\n");                   // ldr x0, [x1]
    EXPECT_EQ(AsC(0xF9400820), "c->x[0] = sem_load(sem_address(c->x[1], 16), 3, 1);\n");  // ldr x0, [x1, #16]
    EXPECT_EQ(AsC(0x39000420), "sem_store(sem_address(c->x[1], 1), 0, c->x[0]);\n");      // strb w0, [x1, #1]
    EXPECT_EQ(AsC(0x18000040, 0x1000), "c->x[0] = sem_load(4104, 2, 1);\n");              // ldr w0, .+8
    EXPECT_EQ(
        AsC(0xB8A27820),
        "c->x[0] = sem_load(sem_address(c->x[1], sem_extend(c->x[2], 3, 2)), 2, 2);\n");  // ldrsw x0, [x1, x2, lsl #2]
    EXPECT_EQ(AsC(0xA9BF7BFD),
              "sem_store(sem_address(c->sp, -16), 3, c->x[29]);\n"
              "sem_store(sem_address(c->sp, -8), 3, c->x[30]);\n"
              "c->sp = sem_address(c->sp, -16);\n");  // stp x29, x30, [sp, #-16]!
    EXPECT_EQ(AsC(0xA8C17BFD),
              "c->x[30] = sem_load(sem_address(c->sp, 8), 3, 1);\n"
              "c->x[29] = sem_load(c->sp, 3, 1);\n"
              "c->sp = sem_address(c->sp, 16);\n");  // ldp x29, x30, [sp], #16
    EXPECT_EQ(AsC(0xA9410C42),
              "c->x[3] = sem_load(sem_address(c->x[2], 24), 3, 1);\n"
              "c->x[2] = sem_load(sem_address(c->x[2], 16), 3, 1);\n");  // ldp x2, x3, [x2, #16]
    EXPECT_EQ(AsC(0xF9800020), "");                                      // prfm pldl1keep, [x1]
    EXPECT_EQ(AsC(0xF8800420), std::nullopt);  // the prefetch slot of a post-indexed load: unallocated
}

// A load into XZR still accesses memory (and faults where the console would).
TEST(A64LoweringTest, KeepsLoadsIntoXzr) {
    EXPECT_EQ(AsC(0xF940003F), "(void)sem_load(c->x[1], 3, 1);\n");  // ldr xzr, [x1]
    EXPECT_EQ(AsC(0xA9407C3F),
              "(void)sem_load(sem_address(c->x[1], 8), 3, 1);\n"
              "(void)sem_load(c->x[1], 3, 1);\n");  // ldp xzr, xzr, [x1]
    EXPECT_EQ(AsC(0xF840843F),
              "(void)sem_load(c->x[1], 3, 1);\n"
              "c->x[1] = sem_address(c->x[1], 8);\n");  // ldr xzr, [x1], #8
    EXPECT_EQ(AsC(0x8B02003F), "");                     // add xzr, x1, x2: nothing to do
}

TEST(A64LoweringTest, ReadsSourcesBeforeAnInstructionChangesThem) {
    // adds x1, x1, #2: the flags need the old x1.
    EXPECT_EQ(AsC(0xB1000821),
              "{\n"
              "    const uint64_t t0 = sem_addsub(true, false, c->x[1], 2);\n"
              "    const uint32_t t1 = sem_addsub_flags(true, false, c->x[1], 2);\n"
              "    c->x[1] = t0;\n"
              "    c->nzcv = t1;\n"
              "}\n");
    // adcs x0, x1, x2: the flags are written last, so reading the old flags needs no temporary.
    EXPECT_EQ(AsC(0xBA020020),
              "c->x[0] = sem_adc(true, false, c->x[1], c->x[2], c->nzcv);\n"
              "c->nzcv = sem_adc_flags(true, false, c->x[1], c->x[2], c->nzcv);\n");
    // ldr x1, [x1], #8 (CONSTRAINED UNPREDICTABLE): the load and the writeback both read the old x1,
    // and the writeback is written last.
    EXPECT_EQ(AsC(0xF8408421),
              "{\n"
              "    const uint64_t t0 = sem_load(c->x[1], 3, 1);\n"
              "    const uint64_t t1 = sem_address(c->x[1], 8);\n"
              "    c->x[1] = t0;\n"
              "    c->x[1] = t1;\n"
              "}\n");
    // movk x3, #1: reads and writes x3 in one assignment.
    EXPECT_EQ(AsC(0xF2800023), "c->x[3] = sem_movk(true, c->x[3], 0, 1);\n");
}

TEST(A64LoweringTest, RejectsReservedFieldsAndLeavesOtherGroups) {
    biwa::a64::CallWriter writer;
    EXPECT_EQ(biwa::a64::Lower(writer, Op::ADD_imm, 0x91800000, 0), Lowered::kUndefined);       // shift 2
    EXPECT_EQ(biwa::a64::Lower(writer, Op::LDR_imm_fpsimd_2, 0xFD400020, 0), Lowered::kOther);  // ldr d0, [x1]
    writer.Commit();
    EXPECT_EQ(writer.text, "");
}

TEST(A64LoweringTest, CallWriterRefusesAReadAfterAWrite) {
    biwa::a64::CallWriter writer;
    writer.WriteX(2, biwa::a64::CallWriter::Const(1));
    EXPECT_THROW((void)writer.ReadX(2), std::logic_error);
}

// Every encoding of every form: no read after a write, and nothing given to the backend for an
// encoding it rejects.
TEST(A64LoweringTest, EveryFormReadsBeforeItWrites) {
    std::mt19937_64 random(std::hash<std::string>{}("EveryFormReadsBeforeItWrites"));
    std::size_t lowered_forms = 0;
    for (std::size_t i = 0; i < biwa::a64::kOpCount; ++i) {
        const Op op = static_cast<Op>(i);
        const biwa::a64::OpInfo& info = biwa::a64::Info(op);
        bool lowered = false;
        for (int n = 0; n < 2000; ++n) {
            const std::uint32_t word = info.value | (static_cast<std::uint32_t>(random()) & ~info.mask);
            if (biwa::a64::Decode(word) != op) {
                continue;
            }
            biwa::a64::CallWriter writer;
            Lowered result = Lowered::kOther;
            EXPECT_NO_THROW(result = biwa::a64::Lower(writer, op, word, 0x10000)) << info.id << " " << word;
            if (result == Lowered::kDone) {
                lowered = true;  // the text may be empty: a write to XZR is no write
            } else {
                writer.Commit();
                EXPECT_EQ(writer.text, "") << info.id;
            }
        }
        lowered_forms += lowered ? 1 : 0;
    }
    EXPECT_EQ(lowered_forms, 95u);
}

}  // namespace
