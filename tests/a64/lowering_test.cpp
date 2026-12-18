// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/a64/lowering.h"

#include <gtest/gtest.h>

#include <bitset>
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

// Phase 2: the same calls on the function's locals, and the registers each instruction read and
// wrote, for whoever declares them, writes them back and reads them again.
TEST(A64LoweringTest, WritesRegistersAsLocals) {
    const auto as_locals = [](std::uint32_t word) {
        biwa::a64::CallWriter writer;
        writer.locals = true;
        const std::optional<Op> op = biwa::a64::Decode(word);
        EXPECT_TRUE(op && biwa::a64::Lower(writer, *op, word, 0x1000) == Lowered::kDone);
        return writer;
    };
    using biwa::a64::CallWriter;
    const CallWriter adds = as_locals(0xB1000821);  // adds x1, x1, #2
    EXPECT_EQ(adds.text,
              "const uint64_t t0 = sem_addsub(true, false, x1, 2);\n"
              "const uint32_t t1 = sem_addsub_flags(true, false, x1, 2);\n"
              "x1 = t0;\n"
              "nzcv = t1;\n");
    EXPECT_EQ(adds.read_registers.to_ullong(), 1ULL << 1);
    EXPECT_EQ(adds.written_registers.to_ullong(), (1ULL << 1) | (1ULL << CallWriter::kFlags));
    EXPECT_EQ(as_locals(0x9100003F).text, "sp = sem_addsub(true, false, x1, 0);\n");  // mov sp, x1
    EXPECT_EQ(as_locals(0x4EA21C20).text,
              "v0 = sem_vlogic(2, true, v1, v2, sem_vzero());\n");    // orr v0.16b, v1.16b, v2.16b
    EXPECT_EQ(as_locals(0xD51B4400).text, "BIWA_WRITE_FPCR(x0);\n");  // msr fpcr, x0: FPCR stays in c
    std::bitset<CallWriter::kRegisters> registers;
    registers.set(3).set(CallWriter::kSp).set(CallWriter::kFlags).set(CallWriter::kV0 + 2).set(CallWriter::kFpcr);
    EXPECT_EQ(CallWriter::Declarations(registers),
              "uint64_t x3 = c->x[3];\nuint64_t sp = c->sp;\nuint32_t nzcv __attribute__((unused)) = c->nzcv;\n"
              "SemVec v2 = sem_v(c, 2);\n");
    EXPECT_EQ(CallWriter::WriteBack(registers), "c->x[3] = x3; c->sp = sp; c->nzcv = nzcv; sem_set_v(c, 2, v2); ");
    EXPECT_EQ(CallWriter::Reload(registers), "x3 = c->x[3]; sp = c->sp; nzcv = c->nzcv; v2 = sem_v(c, 2); ");
}

TEST(A64LoweringTest, WritesLoadsAndStoresAsC) {
    // An access is a statement of its own, its value a temporary, in the order the instruction makes them.
    EXPECT_EQ(AsC(0xF9400020), "const uint64_t t0 = sem_load(c->x[1], 3, 1);\nc->x[0] = t0;\n");  // ldr x0, [x1]
    EXPECT_EQ(AsC(0xF9400820),
              "const uint64_t t0 = sem_load(sem_address(c->x[1], 16), 3, 1);\nc->x[0] = t0;\n");  // ldr x0, [x1, #16]
    EXPECT_EQ(AsC(0x39000420), "sem_store(sem_address(c->x[1], 1), 0, c->x[0]);\n");              // strb w0, [x1, #1]
    EXPECT_EQ(AsC(0x18000040, 0x1000), "const uint64_t t0 = sem_load(4104, 2, 1);\nc->x[0] = t0;\n");  // ldr w0, .+8
    EXPECT_EQ(AsC(0xB8A27820),
              "const uint64_t t0 = sem_load(sem_address(c->x[1], sem_extend(c->x[2], 3, 2)), 2, 2);\n"
              "c->x[0] = t0;\n");  // ldrsw x0, [x1, x2, lsl #2]
    EXPECT_EQ(AsC(0xA9BF7BFD),
              "sem_store(sem_address(c->sp, -16), 3, c->x[29]);\n"
              "sem_store(sem_address(c->sp, -8), 3, c->x[30]);\n"
              "c->sp = sem_address(c->sp, -16);\n");  // stp x29, x30, [sp, #-16]!
    EXPECT_EQ(AsC(0xA8C17BFD),
              "const uint64_t t0 = sem_load(c->sp, 3, 1);\n"
              "const uint64_t t1 = sem_load(sem_address(c->sp, 8), 3, 1);\n"
              "c->x[30] = t1;\n"
              "c->x[29] = t0;\n"
              "c->sp = sem_address(c->sp, 16);\n");  // ldp x29, x30, [sp], #16
    EXPECT_EQ(AsC(0xF9800020), "");                  // prfm pldl1keep, [x1]
    EXPECT_EQ(AsC(0xF8800420), std::nullopt);        // the prefetch slot of a post-indexed load: unallocated
}

// A load into XZR still accesses memory (and faults where the console would).
TEST(A64LoweringTest, KeepsLoadsIntoXzr) {
    EXPECT_EQ(AsC(0xF940003F), "const uint64_t t0 = sem_load(c->x[1], 3, 1);\n(void)t0;\n");  // ldr xzr, [x1]
    EXPECT_EQ(AsC(0xA9407C3F),
              "const uint64_t t0 = sem_load(c->x[1], 3, 1);\n"
              "const uint64_t t1 = sem_load(sem_address(c->x[1], 8), 3, 1);\n"
              "(void)t1;\n"
              "(void)t0;\n");  // ldp xzr, xzr, [x1]
    EXPECT_EQ(AsC(0xF840843F),
              "const uint64_t t0 = sem_load(c->x[1], 3, 1);\n"
              "(void)t0;\n"
              "c->x[1] = sem_address(c->x[1], 8);\n");  // ldr xzr, [x1], #8
    EXPECT_EQ(AsC(0x8B02003F), "");                     // add xzr, x1, x2: nothing to do
}

TEST(A64LoweringTest, ReadsSourcesBeforeAnInstructionChangesThem) {
    // adds x1, x1, #2: the flags need the old x1.
    EXPECT_EQ(AsC(0xB1000821),
              "const uint64_t t0 = sem_addsub(true, false, c->x[1], 2);\n"
              "const uint32_t t1 = sem_addsub_flags(true, false, c->x[1], 2);\n"
              "c->x[1] = t0;\n"
              "c->nzcv = t1;\n");
    // adcs x0, x1, x2: the flags are written last, so reading the old flags needs no temporary.
    EXPECT_EQ(AsC(0xBA020020),
              "c->x[0] = sem_adc(true, false, c->x[1], c->x[2], c->nzcv);\n"
              "c->nzcv = sem_adc_flags(true, false, c->x[1], c->x[2], c->nzcv);\n");
    // ldr x1, [x1], #8 (CONSTRAINED UNPREDICTABLE): the writeback reads the old x1 and is written last.
    EXPECT_EQ(AsC(0xF8408421),
              "const uint64_t t0 = sem_load(c->x[1], 3, 1);\n"
              "const uint64_t t1 = sem_address(c->x[1], 8);\n"
              "c->x[1] = t0;\n"
              "c->x[1] = t1;\n");
    // movk x3, #1: reads and writes x3 in one assignment.
    EXPECT_EQ(AsC(0xF2800023), "c->x[3] = sem_movk(true, c->x[3], 0, 1);\n");
}

TEST(A64LoweringTest, WritesBranchesAsC) {
    EXPECT_EQ(AsC(0x14000010, 0x1000), "BIWA_JUMP(0x1040ull);\n");                               // b .+0x40
    EXPECT_EQ(AsC(0x94000400, 0x1004), "c->x[30] = 4104;\nBIWA_CALL(0x2004ull, 0x1008ull);\n");  // bl .+0x1000
    EXPECT_EQ(AsC(0x54FFFFC1, 0x1008),
              "if (sem_condition_holds(c->nzcv, 1)) BIWA_JUMP(0x1000ull);\n");  // b.ne .-8
    EXPECT_EQ(AsC(0x5400004E, 0x100C), "BIWA_JUMP(0x1014ull);\n");              // b.al .+8
    EXPECT_EQ(AsC(0xB4000080, 0x1010),
              "if (sem_cbz(true, false, c->x[0])) BIWA_JUMP(0x1020ull);\n");  // cbz x0, .+16
    EXPECT_EQ(AsC(0x35000083, 0x1014),
              "if (sem_cbz(false, true, c->x[3])) BIWA_JUMP(0x1024ull);\n");  // cbnz w3, .+16
    EXPECT_EQ(AsC(0xB6080045, 0x1018),
              "if (sem_tbz(false, c->x[5], 33)) BIWA_JUMP(0x1020ull);\n");  // tbz x5, #33, .+8
    EXPECT_EQ(AsC(0x37180045, 0x101C),
              "if (sem_tbz(true, c->x[5], 3)) BIWA_JUMP(0x1024ull);\n");  // tbnz w5, #3, .+8
    EXPECT_EQ(AsC(0xD61F0100), "BIWA_JUMP_INDIRECT(c->x[8]);\n");         // br x8
    EXPECT_EQ(AsC(0xD63F0100, 0x1024),
              "c->x[30] = 4136;\nBIWA_CALL_INDIRECT(c->x[8], 0x1028ull);\n");  // blr x8
    EXPECT_EQ(AsC(0xD63F03C0, 0x1028),
              "const uint64_t t0 = c->x[30];\n"
              "c->x[30] = 4140;\n"
              "BIWA_CALL_INDIRECT(t0, 0x102cull);\n");       // blr x30: the target is the old x30
    EXPECT_EQ(AsC(0xD65F03C0), "BIWA_RETURN(c->x[30]);\n");  // ret
}

TEST(A64LoweringTest, WritesExclusivesAsC) {
    EXPECT_EQ(AsC(0x885F7C20),
              "if (sem_misaligned(c->x[1], 4)) BIWA_ALIGNMENT_FAULT();\n"
              "const uint64_t t0 = sem_load_exclusive(c, c->x[1], 4);\n"
              "c->x[0] = t0;\n");  // ldxr w0, [x1]
    EXPECT_EQ(AsC(0xC87F8C82),
              "if (sem_misaligned(c->x[4], 16)) BIWA_ALIGNMENT_FAULT();\n"
              "const uint64_t t0 = sem_load_exclusive_pair(c, c->x[4]);\n"
              "const uint64_t t1 = sem_exclusive_high(c);\n"
              "c->x[2] = t0;\n"
              "c->x[3] = t1;\n");  // ldaxp x2, x3, [x4]
    EXPECT_EQ(AsC(0x887F0C82),
              "if (sem_misaligned(c->x[4], 8)) BIWA_ALIGNMENT_FAULT();\n"
              "const uint64_t t0 = sem_load_exclusive(c, c->x[4], 8);\n"
              "c->x[2] = sem_extend(t0, 2, 0);\n"
              "c->x[3] = sem_shift(true, t0, 1, 32);\n");  // ldxp w2, w3, [x4]
    EXPECT_EQ(AsC(0xC8057C20),
              "if (sem_misaligned(c->x[1], 8)) BIWA_ALIGNMENT_FAULT();\n"
              "const uint64_t t0 = sem_store_exclusive(c, c->x[1], 8, c->x[0]);\n"
              "c->x[5] = t0;\n");  // stxr w5, x0, [x1]
    EXPECT_EQ(AsC(0xC8258C82),
              "if (sem_misaligned(c->x[4], 16)) BIWA_ALIGNMENT_FAULT();\n"
              "const uint64_t t0 = sem_store_exclusive_pair(c, c->x[4], c->x[2], c->x[3]);\n"
              "c->x[5] = t0;\n");  // stlxp w5, x2, x3, [x4]
    EXPECT_EQ(AsC(0x88250C82),
              "if (sem_misaligned(c->x[4], 8)) BIWA_ALIGNMENT_FAULT();\n"
              "const uint64_t t0 = sem_store_exclusive(c, c->x[4], 8, sem_join32(c->x[2], c->x[3]));\n"
              "c->x[5] = t0;\n");  // stxp w5, w2, w3, [x4]
    EXPECT_EQ(AsC(0xC8DFFFE0),
              "if (sem_misaligned(c->sp, 8)) BIWA_ALIGNMENT_FAULT();\n"
              "const uint64_t t0 = sem_read_acquire(c->sp, 8);\n"
              "c->x[0] = t0;\n");  // ldar x0, [sp]
    EXPECT_EQ(AsC(0x889FFC20),
              "if (sem_misaligned(c->x[1], 4)) BIWA_ALIGNMENT_FAULT();\n"
              "sem_write_release(c->x[1], 4, c->x[0]);\n");  // stlr w0, [x1]
}

TEST(A64LoweringTest, WritesVectorLoadsAndStoresAsC) {
    EXPECT_EQ(AsC(0x3DC00020),
              "const SemVec t0 = sem_load_vector(c->x[1], 4);\nsem_set_v(c, 0, t0);\n");  // ldr q0, [x1]
    EXPECT_EQ(AsC(0xFD000441),
              "sem_store_vector(sem_address(c->x[2], 8), 3, sem_v(c, 1));\n");  // str d1, [x2, #8]
    EXPECT_EQ(AsC(0xBC404462),
              "const SemVec t0 = sem_load_vector(c->x[3], 2);\n"
              "sem_set_v(c, 2, t0);\n"
              "c->x[3] = sem_address(c->x[3], 4);\n");  // ldr s2, [x3], #4
    EXPECT_EQ(AsC(0xAD4107E0),
              "const SemVec t0 = sem_load_vector(sem_address(c->sp, 32), 4);\n"
              "const SemVec t1 = sem_load_vector(sem_address(c->sp, 48), 4);\n"
              "sem_set_v(c, 0, t0);\n"
              "sem_set_v(c, 1, t1);\n");  // ldp q0, q1, [sp, #32]
    EXPECT_EQ(AsC(0x6DBF0C02),
              "sem_store_vector(sem_address(c->x[0], -16), 3, sem_v(c, 2));\n"
              "sem_store_vector(sem_address(c->x[0], -8), 3, sem_v(c, 3));\n"
              "c->x[0] = sem_address(c->x[0], -16);\n");  // stp d2, d3, [x0, #-16]!
    EXPECT_EQ(AsC(0x3CE27824),
              "const SemVec t0 = sem_load_vector(sem_address(c->x[1], sem_extend(c->x[2], 3, 4)), 4);\n"
              "sem_set_v(c, 4, t0);\n");  // ldr q4, [x1, x2, lsl #4]
    EXPECT_EQ(AsC(0x9C000085, 0x1068),
              "const SemVec t0 = sem_load_vector(4216, 4);\nsem_set_v(c, 5, t0);\n");  // ldr q5, .+16
}

TEST(A64LoweringTest, WritesSystemInstructionsAsC) {
    EXPECT_EQ(AsC(0xD4000421), "sem_clrex(c);\nBIWA_SVC(33);\n");  // svc #0x21: the monitor is cleared first
    EXPECT_EQ(AsC(0xD4200020), "BIWA_BREAKPOINT();\n");            // brk #1
    EXPECT_EQ(AsC(0xD5033BBF), "sem_barrier(11);\n");              // dmb ish
    EXPECT_EQ(AsC(0xD5033F5F), "sem_clrex(c);\n");                 // clrex
    EXPECT_EQ(AsC(0xD50B7426), "sem_dc_zva(c->x[6]);\n");          // dc zva, x6
    // The FP control registers and the counter through the emitter's own operations.
    EXPECT_EQ(AsC(0xD53B4420), "const uint64_t t0 = BIWA_READ_FPSR();\nc->x[0] = t0;\n");    // mrs x0, fpsr
    EXPECT_EQ(AsC(0xD53B443F), "const uint64_t t0 = BIWA_READ_FPSR();\n(void)t0;\n");        // mrs xzr, fpsr
    EXPECT_EQ(AsC(0xD51B4401), "BIWA_WRITE_FPCR(c->x[1]);\n");                               // msr fpcr, x1
    EXPECT_EQ(AsC(0xD51B443F), "BIWA_WRITE_FPSR(0);\n");                                     // msr fpsr, xzr
    EXPECT_EQ(AsC(0xD53BE041), "const uint64_t t0 = BIWA_READ_CNTPCT();\nc->x[1] = t0;\n");  // mrs x1, cntvct_el0
    EXPECT_EQ(AsC(0xD53BD062), "c->x[2] = c->tpidrro_el0;\n");                               // mrs x2, tpidrro_el0
    EXPECT_EQ(AsC(0xD51BD043), "c->tpidr_el0 = c->x[3];\n");                                 // msr tpidr_el0, x3
    EXPECT_EQ(AsC(0xD51B4204), "c->nzcv = sem_nzcv_bits(c->x[4]);\n");                       // msr nzcv, x4
    EXPECT_EQ(AsC(0xD53B4205), "c->x[5] = c->nzcv;\n");                                      // mrs x5, nzcv
}

TEST(A64LoweringTest, WritesStructureLoadsAndStoresAsC) {
    // Multiple structures overwrite whole registers, wrapping from V31 to V0.
    EXPECT_EQ(AsC(0x4CDF085E),
              "const SemVec4 t0 = sem_load_multiple(c->x[2], true, 2, 1, 4);\n"
              "sem_set_v(c, 30, sem_vec4_get(t0, 0));\n"
              "sem_set_v(c, 31, sem_vec4_get(t0, 1));\n"
              "sem_set_v(c, 0, sem_vec4_get(t0, 2));\n"
              "sem_set_v(c, 1, sem_vec4_get(t0, 3));\n"
              "c->x[2] = sem_address(c->x[2], 64);\n");  // ld4 {v30.4s-v1.4s}, [x2], #64
    EXPECT_EQ(
        AsC(0x0C858082),
        "sem_store_multiple(c->x[4], false, 0, 1, 2, sem_vec4(sem_v(c, 2), sem_v(c, 3), sem_vzero(), sem_vzero()));\n"
        "c->x[4] = sem_address(c->x[4], c->x[5]);\n");  // st2 {v2.8b, v3.8b}, [x4], x5
    EXPECT_EQ(AsC(0x0C407020),
              "const SemVec4 t0 = sem_load_multiple(c->x[1], false, 0, 1, 1);\n"
              "sem_set_v(c, 0, sem_vec4_get(t0, 0));\n");  // ld1 {v0.8b}, [x1]: upper half cleared
    // A single structure reads its registers and keeps their other elements; the post-index step
    // reads the old x3 although it is also the base.
    EXPECT_EQ(AsC(0x4DC38461),
              "const SemVec4 t0 = sem_load_single(c->x[3], 3, 1, 1, sem_vec4(sem_v(c, 1), sem_vzero(), sem_vzero(), "
              "sem_vzero()));\n"
              "sem_set_v(c, 1, sem_vec4_get(t0, 0));\n"
              "c->x[3] = sem_address(c->x[3], c->x[3]);\n");  // ld1 {v1.d}[1], [x3], x3
    EXPECT_EQ(
        AsC(0x4D008007),
        "sem_store_single(c->x[0], 2, 1, 2, sem_vec4(sem_v(c, 7), sem_vzero(), sem_vzero(), sem_vzero()));\n");  // st1
                                                                                                                 // {v7.s}[2],
                                                                                                                 // [x0]
    EXPECT_EQ(AsC(0x4D40E7E4),
              "const SemVec4 t0 = sem_load_replicate(c->sp, true, 1, 3);\n"
              "sem_set_v(c, 4, sem_vec4_get(t0, 0));\n"
              "sem_set_v(c, 5, sem_vec4_get(t0, 1));\n"
              "sem_set_v(c, 6, sem_vec4_get(t0, 2));\n");  // ld3r {v4.8h-v6.8h}, [sp]
}

TEST(A64LoweringTest, WritesScalarFloatingPointAsC) {
    // The FP cores take the CPU state (c) for FPCR and FPSR. Raising FPSR flags is an effect, so
    // each is a statement, made even when its value goes to the zero register.
    EXPECT_EQ(AsC(0x1E222820),
              "const uint64_t t0 = sem_fp_binary(c, false, 0, sem_scalar(sem_v(c, 1), 4), sem_scalar(sem_v(c, 2), "
              "4));\nsem_set_v(c, 0, sem_from_scalar(t0, 4));\n");  // fadd s0, s1, s2
    EXPECT_EQ(
        AsC(0x1E602008),
        "const uint32_t t0 = sem_fcmp(c, true, sem_scalar(sem_v(c, 0), 8), 0, false);\nc->nzcv = t0;\n");  // fcmp d0,
                                                                                                           // #0.0
    EXPECT_EQ(AsC(0x1E221434),
              "const uint32_t t0 = sem_fccmp(c, false, sem_scalar(sem_v(c, 1), 4), sem_scalar(sem_v(c, 2), 4), true, "
              "c->nzcv, 1, 4);\nc->nzcv = t0;\n");                                          // fccmpe s1, s2, #4, ne
    EXPECT_EQ(AsC(0x9E660020), "c->x[0] = sem_scalar(sem_v(c, 1), 8);\n");                  // fmov x0, d1
    EXPECT_EQ(AsC(0x9EAF0062), "sem_set_v(c, 2, sem_set_upper(sem_v(c, 2), c->x[3]));\n");  // fmov v2.d[1], x3
    EXPECT_EQ(AsC(0x1E2E1000), "sem_set_v(c, 0, sem_from_scalar(0x3f800000ull, 4));\n");    // fmov s0, #1.0
    // FNMADD: -a - n * m, both negations before the fused operation.
    EXPECT_EQ(AsC(0x1F620C20),
              "const uint64_t t0 = sem_fp_muladd(c, true, sem_fneg(true, sem_scalar(sem_v(c, 3), 8)), sem_fneg(true, "
              "sem_scalar(sem_v(c, 1), 8)), sem_scalar(sem_v(c, 2), 8));\nsem_set_v(c, 0, sem_from_scalar(t0, "
              "8));\n");  // fnmadd d0, d1, d2, d3
    // FRINTI rounds as FPCR says when it runs.
    EXPECT_EQ(AsC(0x1E27C020),
              "const uint64_t t0 = sem_fp_round_int(c, false, sem_scalar(sem_v(c, 1), 4), sem_fp_rounding(c), "
              "false);\nsem_set_v(c, 0, sem_from_scalar(t0, 4));\n");  // frinti s0, s1
    EXPECT_EQ(AsC(0x1E780020),
              "const uint64_t t0 = sem_fp_to_int(c, true, sem_scalar(sem_v(c, 1), 8), 0, 3, 32, false);\nc->x[0] = "
              "t0;\n");  // fcvtzs w0, d1
    EXPECT_EQ(
        AsC(0x1E78003F),
        "const uint64_t t0 = sem_fp_to_int(c, true, sem_scalar(sem_v(c, 1), 8), 0, 3, 32, false);\n(void)t0;\n");  // fcvtzs
                                                                                                                   // wzr,
                                                                                                                   // d1
}

TEST(A64LoweringTest, WritesSimdCopiesAndBitwiseFormsAsC) {
    EXPECT_EQ(AsC(0x4E040C20), "sem_set_v(c, 0, sem_dup_general(true, 4, c->x[1]));\n");    // dup v0.4s, w1
    EXPECT_EQ(AsC(0x0E0C3C20), "c->x[0] = sem_element(sem_v(c, 1), 4, 1);\n");              // mov w0, v1.s[1]
    EXPECT_EQ(AsC(0x4E0C1C20), "sem_set_v(c, 0, sem_ins(sem_v(c, 0), 4, 1, c->x[1]));\n");  // mov v0.s[1], w1
    // TBX keeps Vd's byte for an index past the table, which wraps from V31 to V0.
    EXPECT_EQ(AsC(0x4E0233E0),
              "sem_set_v(c, 0, sem_tbl(true, true, sem_vec4(sem_v(c, 31), sem_v(c, 0), sem_vzero(), sem_vzero()), 2, "
              "sem_v(c, 2), sem_v(c, 0)));\n");  // tbx v0.16b, {v31.16b, v0.16b}, v2.16b
    EXPECT_EQ(AsC(0x6E621C20),
              "sem_set_v(c, 0, sem_vlogic(5, true, sem_v(c, 1), sem_v(c, 2), sem_v(c, 0)));\n");  // bsl v0.16b, v1.16b,
                                                                                                  // v2.16b
    // MOVI does not read Vd; ORR (immediate) does.
    EXPECT_EQ(AsC(0x6F00E400), "sem_set_v(c, 0, sem_movi(true, 1, 14, 0, sem_vzero()));\n");  // movi v0.2d, #0
    EXPECT_EQ(AsC(0x4F001420), "sem_set_v(c, 0, sem_movi(true, 0, 1, 1, sem_v(c, 0)));\n");   // orr v0.4s, #1
}

// The integer cores take the CPU state for FPSR.QC; like the FP cores, they are statements in order.
TEST(A64LoweringTest, WritesSimdIntegerFormsAsC) {
    EXPECT_EQ(AsC(0x4EA28420),
              "const SemVec t0 = sem_simd_int3(c, false, 16, true, false, 4, sem_v(c, 1), sem_v(c, 2), sem_vzero());\n"
              "sem_set_v(c, 0, t0);\n");  // add v0.4s, v1.4s, v2.4s
    EXPECT_EQ(AsC(0x4EA29420),
              "const SemVec t0 = sem_simd_int3(c, false, 18, true, false, 4, sem_v(c, 1), sem_v(c, 2), sem_v(c, 0));\n"
              "sem_set_v(c, 0, t0);\n");  // mla v0.4s, v1.4s, v2.4s
    EXPECT_EQ(AsC(0x7F7F1420),
              "const SemVec t0 = sem_simd_shift_imm(c, true, 2, false, true, 8, 1, sem_v(c, 1), sem_v(c, 0));\n"
              "sem_set_v(c, 0, t0);\n");  // usra d0, d1, #1
    EXPECT_EQ(AsC(0x4E614820),
              "const SemVec t0 = sem_simd_narrow(c, 1, true, false, 2, sem_v(c, 1), sem_v(c, 0));\n"
              "sem_set_v(c, 0, t0);\n");  // sqxtn2 v0.8h, v1.4s: the low half kept
    EXPECT_EQ(
        AsC(0x0F722020),
        "const SemVec t0 = sem_simd_long(c, false, 8, false, false, 2, sem_v(c, 1), sem_broadcast(sem_v(c, 2), 3, "
        "2), sem_v(c, 0));\nsem_set_v(c, 0, t0);\n");  // smlal v0.4s, v1.4h, v2.h[3]
}

TEST(A64LoweringTest, WritesSimdFloatingPointAsC) {
    EXPECT_EQ(
        AsC(0x4E22D420),
        "const SemVec t0 = sem_simd_fp3(c, 0, true, false, false, false, sem_v(c, 1), sem_v(c, 2), sem_vzero());\n"
        "sem_set_v(c, 0, t0);\n");  // fadd v0.4s, v1.4s, v2.4s
    EXPECT_EQ(
        AsC(0x4FA21020),
        "const SemVec t0 = sem_simd_fp3(c, 17, true, false, false, false, sem_v(c, 1), sem_broadcast(sem_v(c, 2), 1, "
        "4), sem_v(c, 0));\nsem_set_v(c, 0, t0);\n");  // fmla v0.4s, v1.4s, v2.s[1]
    EXPECT_EQ(AsC(0x6EE19820),
              "const SemVec t0 = sem_simd_fp1(c, 6, true, false, true, sem_v(c, 1), sem_fp_rounding(c), false, 0, "
              "false);\nsem_set_v(c, 0, t0);\n");  // frinti v0.2d, v1.2d
    EXPECT_EQ(AsC(0x4F3DFC20),
              "const SemVec t0 = sem_simd_fp1(c, 7, true, false, false, sem_v(c, 1), 3, false, 3, false);\n"
              "sem_set_v(c, 0, t0);\n");  // fcvtzs v0.4s, v1.4s, #3
}

// Reserved fields, and the forms of extensions after ARMv8.0 (the A57 has only the crypto one), are
// undefined: nothing goes to the backend.
TEST(A64LoweringTest, RejectsReservedFieldsAndLaterExtensions) {
    biwa::a64::CallWriter writer;
    EXPECT_EQ(biwa::a64::Lower(writer, Op::ADD_imm, 0x91800000, 0), Lowered::kUndefined);  // shift 2
    EXPECT_EQ(biwa::a64::Lower(writer, Op::SDOT_vec, 0x4E829420, 0),
              Lowered::kUndefined);  // sdot v0.4s, v1.16b, v2.16b
    writer.Commit();
    EXPECT_EQ(writer.text, "");
    EXPECT_EQ(biwa::a64::Decode(0x4E829420), Op::SDOT_vec);
}

TEST(A64LoweringTest, WritesCryptoAsC) {
    EXPECT_EQ(AsC(0x4E284820),
              "sem_set_v(c, 0, sem_aes_round(false, sem_v(c, 0), sem_v(c, 1)));\n");  // aese v0.16b, v1.16b
    EXPECT_EQ(AsC(0x5E023020),
              "sem_set_v(c, 0, sem_sha1su0(sem_v(c, 0), sem_v(c, 1), sem_v(c, 2)));\n");  // sha1su0 v0.4s, v1.4s, v2.4s
}

TEST(A64LoweringTest, CallWriterRefusesAReadAfterAWrite) {
    biwa::a64::CallWriter writer;
    writer.WriteX(2, biwa::a64::CallWriter::Const(1));
    EXPECT_THROW((void)writer.ReadX(2), std::logic_error);
}

// Statements are written at once and register writes at Commit: an access, store or trap after a
// write would come out ahead of it, so CallWriter refuses them.
TEST(A64LoweringTest, CallWriterRefusesAnEffectAfterAWrite) {
    const auto after_a_write = [](auto effect) {
        biwa::a64::CallWriter writer;
        writer.WriteX(2, biwa::a64::CallWriter::Const(1));
        effect(writer);
    };
    using biwa::a64::CallWriter;
    EXPECT_THROW(after_a_write([](CallWriter& w) { w.Do(BIWA_SEM(sem_clrex), biwa::a64::kState); }), std::logic_error);
    EXPECT_THROW(after_a_write([](CallWriter& w) { (void)w.Access(BIWA_SEM(sem_load), CallWriter::Const(8), 3u, 1u); }),
                 std::logic_error);
    EXPECT_THROW(after_a_write([](CallWriter& w) { w.Raise(biwa::a64::Trap::kBreakpoint); }), std::logic_error);
    EXPECT_THROW(after_a_write([](CallWriter& w) { w.TrapIf(CallWriter::Const(1), biwa::a64::Trap::kAlignment); }),
                 std::logic_error);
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
    EXPECT_EQ(lowered_forms, 581u);
}

}  // namespace
