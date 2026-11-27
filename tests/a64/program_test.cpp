// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The interpreter's run loop (biwa::a64::Run) on whole programs fetched from guest memory, against
// Unicorn running the same code from the same state: registers, flags, FPSR and the memory block
// must match at the end (docs/design/09-testing-and-debugging.md, "Interpreter runs").

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <format>
#include <functional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "a64/cpu_state.h"
#include "a64/memory_rig.h"
#include "a64/unicorn_cpu.h"
#include "biwa/a64/a64_sem.h"
#include "biwa/a64/decoder.h"
#include "biwa/a64/interpreter.h"

namespace {

using biwa::a64::Op;
using biwa::a64::StepResult;
using biwa::a64::StopReason;
using biwa::test::CpuState;
using biwa::test::MemoryRig;

constexpr std::uint64_t kMaxSteps = 100000;

// Runs `code` placed at in.pc in the rig's block, in Unicorn and then in Biwa, until pc reaches the
// end of the code; both must get there with the same state and memory.
void RunBoth(MemoryRig& rig, const CpuState& in, std::span<const std::uint32_t> code, std::string_view what) {
    const std::uint64_t end = in.pc + code.size_bytes();
    const biwa::test::UnicornCpu::Outcome reference = rig.Run(in, code, kMaxSteps);
    BiwaCpu cpu = biwa::test::ToBiwa(in);
    const biwa::a64::RunResult result = biwa::a64::Run(cpu, {.stop_address = end, .max_steps = kMaxSteps});
    ASSERT_EQ(result.reason, StopReason::kStopAddress)
        << std::format("{}: stopped at +{:#x} ({})", what, cpu.pc - in.pc, static_cast<int>(result.step));
    ASSERT_TRUE(reference.completed) << std::format("{}: Unicorn: {}", what, reference.error);
    ASSERT_EQ(reference.state.pc, end) << std::format("{}: Unicorn stopped at +{:#x}", what,
                                                      reference.state.pc - in.pc);
    ASSERT_EQ(rig.MemoryDiff(), "") << what;
    const std::string diff = biwa::test::Diff(reference.state, biwa::test::FromBiwa(cpu));
    ASSERT_EQ(diff, "") << std::format("{}, Unicorn != Biwa:\n", what) << diff;
}

// A program reads x0, a 16-byte aligned pointer into the block (sp points there too, its stack
// grows down), x1, a count from 1 to max_count, and x7, an FPCR value; the other registers and the
// memory are random.
struct Program {
    std::string_view name;
    std::span<const std::uint32_t> code;
    std::uint64_t max_count;
};

// Copies x1 16-byte chunks from x0 to x0 + 0x400 with pair loads and stores, summing them.
constexpr std::array<std::uint32_t, 8> kCopy = {
    0x91100002,  //  0: add x2, x0, #0x400
    0xD2800003,  //  4: mov x3, #0
    0xA8C11404,  //  8: ldp x4, x5, [x0], #16
    0xA8811444,  //  c: stp x4, x5, [x2], #16
    0x8B040063,  // 10: add x3, x3, x4
    0xCAC53463,  // 14: eor x3, x3, x5, ror #13
    0xF1000421,  // 18: subs x1, x1, #1
    0x54FFFF61,  // 1c: b.ne 0x8
};

// Fibonacci of x1 - 1, recursively, with frame records and a saved register on the stack.
constexpr std::array<std::uint32_t, 19> kFibonacci = {
    0xAA0103E0,  //  0: mov x0, x1
    0x94000002,  //  4: bl fib
    0x14000011,  //  8: b end
    0xF100081F,  //  c: fib: cmp x0, #2
    0x540001C3,  // 10: b.lo 0x48
    0xA9BE7BFD,  // 14: stp x29, x30, [sp, #-32]!
    0x910003FD,  // 18: mov x29, sp
    0xF9000BF3,  // 1c: str x19, [sp, #16]
    0xD1000413,  // 20: sub x19, x0, #1
    0xAA1303E0,  // 24: mov x0, x19
    0x97FFFFF9,  // 28: bl fib
    0xF9000FE0,  // 2c: str x0, [sp, #24]
    0xD1000660,  // 30: sub x0, x19, #1
    0x97FFFFF6,  // 34: bl fib
    0xF9400FE1,  // 38: ldr x1, [sp, #24]
    0x8B010000,  // 3c: add x0, x0, x1
    0xF9400BF3,  // 40: ldr x19, [sp, #16]
    0xA8C27BFD,  // 44: ldp x29, x30, [sp], #32
    0xD65F03C0,  // 48: ret
};

// Insertion sort of x1 signed words at x0.
constexpr std::array<std::uint32_t, 16> kSort = {
    0xD2800022,  //  0: mov x2, #1
    0xEB01005F,  //  4: outer: cmp x2, x1
    0x540001C2,  //  8: b.hs done
    0xB8627803,  //  c: ldr w3, [x0, x2, lsl #2]
    0xAA0203E4,  // 10: mov x4, x2
    0xB4000104,  // 14: inner: cbz x4, place
    0xD1000485,  // 18: sub x5, x4, #1
    0xB8657806,  // 1c: ldr w6, [x0, x5, lsl #2]
    0x6B0300DF,  // 20: cmp w6, w3
    0x5400008D,  // 24: b.le place
    0xB8247806,  // 28: str w6, [x0, x4, lsl #2]
    0xAA0503E4,  // 2c: mov x4, x5
    0x17FFFFF9,  // 30: b inner
    0xB8247803,  // 34: place: str w3, [x0, x4, lsl #2]
    0x91000442,  // 38: add x2, x2, #1
    0x17FFFFF2,  // 3c: b outer
};

// Multiply-adds of x1 pairs of doubles under the FPCR in x7, with conversions; FPSR read, cleared
// and read again.
constexpr std::array<std::uint32_t, 16> kFloat = {
    0x9E6703E0,  //  0: fmov d0, xzr
    0xD51B4407,  //  4: msr fpcr, x7
    0x6CC10801,  //  8: ldp d1, d2, [x0], #16
    0x1F420020,  //  c: fmadd d0, d1, d2, d0
    0x9E780003,  // 10: fcvtzs x3, d0
    0x8B030084,  // 14: add x4, x4, x3
    0x1E674025,  // 18: frintx d5, d1
    0x1E624046,  // 1c: fcvt s6, d2
    0x1E2628E7,  // 20: fadd s7, s7, s6
    0xF1000421,  // 24: subs x1, x1, #1
    0x54FFFF01,  // 28: b.ne 0x8
    0xD53B4425,  // 2c: mrs x5, fpsr
    0xD51B443F,  // 30: msr fpsr, xzr
    0x1E61C008,  // 34: fsqrt d8, d0
    0x1E601829,  // 38: fdiv d9, d1, d0
    0xD53B4426,  // 3c: mrs x6, fpsr
};

// Vector checksums of x1 32-byte blocks, one saturating (QC), stored back.
constexpr std::array<std::uint32_t, 15> kVector = {
    0x6F00E400,  //  0: movi v0.2d, #0
    0x6F00E404,  //  4: movi v4.2d, #0
    0x4CDFA001,  //  8: ld1 {v1.16b, v2.16b}, [x0], #32
    0x6E221C23,  //  c: eor v3.16b, v1.16b, v2.16b
    0x4E205863,  // 10: cnt v3.16b, v3.16b
    0x6E303865,  // 14: uaddlv h5, v3.16b
    0x4E658400,  // 18: add v0.8h, v0.8h, v5.8h
    0x4EA10C84,  // 1c: sqadd v4.4s, v4.4s, v1.4s
    0x2EA2C026,  // 20: umull v6.2d, v1.2s, v2.2s
    0x4EE7BCC7,  // 24: addp v7.2d, v6.2d, v7.2d
    0xF1000421,  // 28: subs x1, x1, #1
    0x54FFFEE1,  // 2c: b.ne 0x8
    0x4EB1B888,  // 30: addv s8, v4.4s
    0xD53B4422,  // 34: mrs x2, fpsr
    0x4C00A000,  // 38: st1 {v0.16b, v1.16b}, [x0]
};

// Adds 3 to the doubleword at x0, x1 times, with load-acquire / store-release exclusives.
constexpr std::array<std::uint32_t, 6> kAtomic = {
    0xC85FFC02,  //  0: ldaxr x2, [x0]
    0x91000C42,  //  4: add x2, x2, #3
    0xC803FC02,  //  8: stlxr w3, x2, [x0]
    0x35FFFFA3,  //  c: cbnz w3, 0x0
    0xF1000421,  // 10: subs x1, x1, #1
    0x54FFFF61,  // 14: b.ne 0x0
};

// A switch on the low bits of a counter through a byte table in the code, calling each case with
// BLR and returning with RET.
constexpr std::array<std::uint32_t, 19> kSwitch = {
    0xAA0103E7,  //  0: mov x7, x1
    0x924004E2,  //  4: loop: and x2, x7, #3
    0x10000103,  //  8: adr x3, table
    0x38626864,  //  c: ldrb w4, [x3, x2]
    0x100000E5,  // 10: adr x5, cases
    0x8B0408A5,  // 14: add x5, x5, x4, lsl #2
    0xD63F00A0,  // 18: blr x5
    0xF10004E7,  // 1c: subs x7, x7, #1
    0x54FFFF21,  // 20: b.ne loop
    0x1400000A,  // 24: b end
    0x06040200,  // 28: table: .byte 0, 2, 4, 6
    0x910004C6,  // 2c: cases: add x6, x6, #1
    0xD65F03C0,  // 30: ret
    0xCA0700C6,  // 34: eor x6, x6, x7
    0xD65F03C0,  // 38: ret
    0xD37DF0C6,  // 3c: lsl x6, x6, #3
    0xD65F03C0,  // 40: ret
    0x9AC75CC6,  // 44: crc32cx w6, w6, x7
    0xD65F03C0,  // 48: ret
};

constexpr std::array kPrograms = {
    Program{"Copy", kCopy, 16},     Program{"Fibonacci", kFibonacci, 13}, Program{"Sort", kSort, 24},
    Program{"Float", kFloat, 16},   Program{"Vector", kVector, 16},       Program{"Atomic", kAtomic, 32},
    Program{"Switch", kSwitch, 32},
};

class ProgramTest : public testing::TestWithParam<Program> {};

TEST_P(ProgramTest, MatchesUnicorn) {
    const Program& program = GetParam();
    std::mt19937_64 rng(std::hash<std::string_view>{}(program.name));
    MemoryRig rig(rng);
    for (int i = 0; i < 200; ++i) {
        CpuState in = biwa::test::RandomState(rng);
        in.x[0] = rig.Base(rng) & ~std::uint64_t{0xF};
        in.x[1] = 1 + rng() % program.max_count;
        in.x[7] = rng() & SEM_FPCR_MASK;
        in.sp = in.x[0];
        in.pc = rig.Code(rng);
        RunBoth(rig, in, program.code, std::format("{} #{}", program.name, i));
        if (HasFatalFailure()) {
            return;
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Programs, ProgramTest, testing::ValuesIn(kPrograms),
                         [](const testing::TestParamInfo<Program>& param) { return std::string(param.param.name); });

// Forms whose results depend on state that carries from one instruction to the next: NZCV, FPCR
// and FPSR's cumulative flags and QC.
constexpr std::array kCarryingOps = {
    Op::ADDS_imm,
    Op::SUBS_imm,
    Op::ADDS_shift,
    Op::SUBS_shift,
    Op::ANDS_shift,
    Op::ADC,
    Op::ADCS,
    Op::SBC,
    Op::SBCS,
    Op::CCMP_reg,
    Op::CCMN_imm,
    Op::CSEL,
    Op::CSINC,
    Op::CSNEG,
    Op::ADD_shift,
    Op::MADD,
    Op::UMULH,
    Op::EXTR,
    Op::UBFM,
    Op::CRC32,
    Op::FADD_float,
    Op::FMUL_float,
    Op::FDIV_float,
    Op::FSQRT_float,
    Op::FMADD_float,
    Op::FNMSUB_float,
    Op::FCMP_float,
    Op::FCMPE_float,
    Op::FCCMP_float,
    Op::FCSEL_float,
    Op::FCVT_float,
    Op::FRINTX_float,
    Op::FMAXNM_float,
    Op::FCVTZS_float_int,
    Op::SCVTF_float_int,
    Op::FMOV_float_gen,
    Op::FADD_2,
    Op::FMUL_vec_2,
    Op::FMLA_vec_2,
    Op::FRECPE_2,
    Op::FRSQRTS_2,
    Op::FCVTN,
    Op::SQADD_2,
    Op::UQSUB_2,
    Op::SQSHL_imm_2,
    Op::SQXTN_2,
    Op::SQDMULH_vec_2,
    Op::SQRSHRN_2,
    Op::ADD_vector,
    Op::EOR_asimd,
    Op::MOVI,
    Op::INS_gen,
};

// System register accesses that read or write that state.
constexpr std::uint32_t kMrsFpsr = 0xD53B4420;    // mrs xt, fpsr
constexpr std::uint32_t kMsrFpsr = 0xD51B4420;    // msr fpsr, xt
constexpr std::uint32_t kMrsNzcv = 0xD53B4200;    // mrs xt, nzcv
constexpr std::uint32_t kMsrFpcrX9 = 0xD51B4409;  // msr fpcr, x9
constexpr std::uint32_t kMovzX9 = 0xD2A00009;     // movz x9, #imm16, lsl #16

// An encoding of a random form from the list above that the interpreter runs.
std::uint32_t RandomCarrying(std::mt19937_64& rng) {
    for (;;) {
        const Op op = kCarryingOps[rng() % kCarryingOps.size()];
        const biwa::a64::OpInfo& info = biwa::a64::Info(op);
        const std::uint32_t word = (static_cast<std::uint32_t>(rng()) & ~info.mask) | info.value;
        BiwaCpu scratch{};
        if (biwa::a64::Decode(word) == op && biwa::a64::Step(scratch, word) == StepResult::kOk) {
            return word;
        }
    }
}

// Straight-line sequences of those forms, with FPCR set (from a MOVZ, as Unicorn keeps bits the
// console does not have) at the start and once more in the middle, and FPSR and NZCV read and
// written in between.
TEST(SequenceTest, MatchesUnicorn) {
    std::mt19937_64 rng(std::hash<std::string_view>{}("SequenceTest"));
    MemoryRig rig(rng);
    for (int i = 0; i < 2000; ++i) {
        std::vector<std::uint32_t> code;
        const auto set_fpcr = [&] {
            code.push_back(kMovzX9 | static_cast<std::uint32_t>((rng() & SEM_FPCR_MASK) >> 16) << 5);
            code.push_back(kMsrFpcrX9);
        };
        set_fpcr();
        for (int n = 0; n < 24; ++n) {
            if (n == 12) {
                set_fpcr();
            }
            const std::uint32_t t = static_cast<std::uint32_t>(rng() % 31);
            switch (rng() % 16) {
                case 0:
                    code.push_back(kMrsFpsr | t);
                    break;
                case 1:
                    code.push_back(kMsrFpsr | t);
                    break;
                case 2:
                    code.push_back(kMrsNzcv | t);
                    break;
                default:
                    code.push_back(RandomCarrying(rng));
            }
        }
        CpuState in = biwa::test::RandomState(rng);
        in.pc = rig.Code(rng);
        std::string words;
        for (const std::uint32_t word : code) {
            words += std::format(" {:08x}", word);
        }
        RunBoth(rig, in, code, std::format("sequence #{}:{}", i, words));
        if (HasFatalFailure()) {
            return;
        }
    }
}

}  // namespace
