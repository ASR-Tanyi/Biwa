// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The FP fast path (biwa/a64/a64_fast.h) on the cases where the host's result is not ARM's: each
// sem_fast_ core, in the fast path's FP environment, must give what its exact core gives in the
// exact model. The differential test covers random operands; these are the ones random operands
// rarely reach.

#include <gtest/gtest.h>

#include <cfenv>
#include <cstdint>

#include "biwa/a64/a64_fast.h"

namespace {

// `run` on a CPU with `fpcr`, in the fast path's environment (`fast`) or the exact model's.
template <class Run>
std::uint64_t In(std::uint32_t fpcr, bool fast, Run run) {
    std::fenv_t host{};
    std::fegetenv(&host);
    BiwaCpu cpu{};
    cpu.fpcr = fpcr;
    if (fast) {
        sem_fast_fp_enter(&cpu);
    } else {
        sem_fp_enter(&cpu);
    }
    const std::uint64_t result = run(&cpu);
    std::fesetenv(&host);
    return result;
}

// An operand as lifted code has it, from a register: a value the compiler cannot fold (it would
// fold in round-to-nearest without DAZ, whatever MXCSR says, as the fast path allows).
std::uint64_t Opaque(std::uint64_t x) {
    volatile std::uint64_t held = x;
    return held;
}

constexpr std::uint32_t kFz = SEM_FPCR_FZ;

// Whether the fast path takes the cases it can: on x86 only (elsewhere every sem_fast_ core is the
// exact one).
#if defined(__x86_64__)
constexpr bool kFastPath = true;
#else
constexpr bool kFastPath = false;
#endif
constexpr std::uint32_t kDn = SEM_FPCR_DN;

void ExpectBinary(std::uint32_t fpcr, bool dbl, unsigned op, std::uint64_t a, std::uint64_t b, std::uint64_t expected) {
    EXPECT_EQ(In(fpcr, false, [&](BiwaCpu* cpu) { return sem_fp_binary(cpu, dbl, op, Opaque(a), Opaque(b)); }),
              expected);
    EXPECT_EQ(In(fpcr, true, [&](BiwaCpu* cpu) { return sem_fast_fp_binary(cpu, dbl, op, Opaque(a), Opaque(b)); }),
              expected)
        << std::hex << a << " " << b;
}

TEST(A64FastPathTest, FlushesAsArmDoes) {
    // (1 - 2^-46) * 2^-126 is tiny before rounding and rounds to the smallest normal: ARM detects
    // tininess before rounding and flushes it with FZ, x86 after rounding, so FTZ keeps it.
    ExpectBinary(kFz, false, SEM_FP_MUL, 0x20000001, 0x1FFFFFFE, 0);
    ExpectBinary(0, false, SEM_FP_MUL, 0x20000001, 0x1FFFFFFE, 0x00800000);  // without FZ it stays
    ExpectBinary(kFz, true, SEM_FP_MUL, 0x2000000000000001, 0x1FFFFFFFFFFFFFFE, 0);
    EXPECT_EQ(
        In(kFz, true,
           [](BiwaCpu* cpu) { return sem_fast_fp_muladd(cpu, false, 0, Opaque(0x20000001), Opaque(0x1FFFFFFE)); }),
        0u);  // fused, the same
    // Tiny after rounding too: both flush.
    ExpectBinary(kFz, false, SEM_FP_MUL, 0x00FFFFFF, 0x3F000000, 0);
    // A denormal operand reads as zero with FZ (DAZ): 2^-149 * 2^100.
    ExpectBinary(kFz, false, SEM_FP_MUL, 0x00000001, 0x71800000, 0);
    ExpectBinary(0, false, SEM_FP_MUL, 0x00000001, 0x71800000, 0x27000000);
}

TEST(A64FastPathTest, GivesArmsNaNs) {
    // Default NaN with DN; an invalid operation's NaN is positive on ARM, negative on x86.
    ExpectBinary(kDn, false, SEM_FP_ADD, 0x7FC00001, 0x3F800000, 0x7FC00000);
    ExpectBinary(0, false, SEM_FP_ADD, 0x7F800001, 0x7FC00002, 0x7FC00001);  // the signalling one, quietened
    ExpectBinary(0, true, SEM_FP_SUB, 0x7FF0000000000000, 0x7FF0000000000000, 0x7FF8000000000000);
    EXPECT_EQ(In(0, true, [](BiwaCpu* cpu) { return sem_fast_fp_sqrt(cpu, false, Opaque(0xBF800000)); }), 0x7FC00000u);
    EXPECT_EQ(In(0, true,
                 [](BiwaCpu* cpu) {
                     return sem_fast_fp_muladd(cpu, true, Opaque(0x7FF8000000000001), 0, Opaque(0x7FF0000000000000));
                 }),
              0x7FF8000000000000u);  // a quiet NaN addend with infinity times zero
}

TEST(A64FastPathTest, RoundsAsFpcrSays) {
    constexpr std::uint32_t kTowardsZero = 3u << SEM_FPCR_RMODE_SHIFT;
    ExpectBinary(kTowardsZero, false, SEM_FP_DIV, 0x3F800000, 0x40400000, 0x3EAAAAAA);  // 1 / 3
    ExpectBinary(0, false, SEM_FP_DIV, 0x3F800000, 0x40400000, 0x3EAAAAAB);
    // FPCR written in the fast path moves MXCSR's mode, DAZ and FTZ with it.
    EXPECT_EQ(In(0, true,
                 [](BiwaCpu* cpu) {
                     sem_fast_set_fpcr(cpu, kTowardsZero | kFz);
                     return sem_fast_fp_binary(cpu, false, SEM_FP_DIV, Opaque(0x3F800000), Opaque(0x40400000)) |
                            (sem_fast_fp_binary(cpu, false, SEM_FP_MUL, Opaque(0x00000001), Opaque(0x71800000)) << 32);
                 }),
              0x3EAAAAAAu);
}

// `fast` in the fast path's environment and `exact` in the exact model, both on a CPU with `fpcr`,
// give `expected`.
template <class Fast, class Exact>
void ExpectBoth(std::uint32_t fpcr, Fast fast, Exact exact, std::uint64_t expected, const char* what) {
    EXPECT_EQ(In(fpcr, false, exact), expected) << what << " (exact)";
    EXPECT_EQ(In(fpcr, true, fast), expected) << what << " (fast)";
}

// sem_fp_to_int and its fast version: `x` (double, or with `dbl` false single) to an integer.
void ExpectToInt(std::uint32_t fpcr, bool dbl, std::uint64_t x, unsigned fbits, unsigned rounding, unsigned bits,
                 bool is_unsigned, std::uint64_t expected) {
    ExpectBoth(
        fpcr, [&](BiwaCpu* cpu) { return sem_fast_fp_to_int(cpu, dbl, Opaque(x), fbits, rounding, bits, is_unsigned); },
        [&](BiwaCpu* cpu) { return sem_fp_to_int(cpu, dbl, Opaque(x), fbits, rounding, bits, is_unsigned); }, expected,
        "to int");
}

TEST(A64FastPathTest, ConvertsToIntegersAsArmDoes) {
    // x86 gives INT_MIN for a NaN and for any overflow; ARM gives 0 and saturates.
    ExpectToInt(0, true, 0x7FF8000000000000, 0, SEM_ROUND_ZERO, 32, false, 0);                   // NaN
    ExpectToInt(0, true, 0x4202A05F20000000, 0, SEM_ROUND_ZERO, 32, false, 0x7FFFFFFF);          // 1e10
    ExpectToInt(0, true, 0xC1E0000000000000, 0, SEM_ROUND_ZERO, 32, false, 0x80000000);          // -2^31
    ExpectToInt(0, true, 0xC1E0000000200000, 0, SEM_ROUND_ZERO, 32, false, 0x80000000);          // -2^31 - 1
    ExpectToInt(0, true, 0xC3E0000000000000, 0, SEM_ROUND_ZERO, 64, false, 0x8000000000000000);  // -2^63
    ExpectToInt(0, true, 0x43E0000000000000, 0, SEM_ROUND_ZERO, 64, false, 0x7FFFFFFFFFFFFFFF);  // 2^63
    ExpectToInt(0, true, 0xBFF0000000000000, 0, SEM_ROUND_ZERO, 32, true, 0);                    // -1, unsigned
    ExpectToInt(0, true, 0xBFE6666666666666, 0, SEM_ROUND_ZERO, 32, true, 0);                    // -0.7, unsigned
    ExpectToInt(0, true, 0x41EFFFFFFFE00000, 0, SEM_ROUND_ZERO, 32, true, 0xFFFFFFFF);           // 2^32 - 1
    ExpectToInt(0, true, 0x41F0000000000000, 0, SEM_ROUND_ZERO, 32, true, 0xFFFFFFFF);           // 2^32
    ExpectToInt(0, true, 0x43E0000000000000, 0, SEM_ROUND_ZERO, 64, true, 0x8000000000000000);   // 2^63, unsigned
    // The rounding modes: ties to even (FCVTNS), ties away (FCVTAS), towards minus infinity.
    ExpectToInt(0, true, 0x4004000000000000, 0, SEM_ROUND_NEAREST, 32, false, 2);  // 2.5
    ExpectToInt(0, true, 0x4004000000000000, 0, SEM_ROUND_AWAY, 32, false, 3);
    ExpectToInt(0, true, 0xBFE0000000000000, 0, SEM_ROUND_DOWN, 32, false, 0xFFFFFFFF);  // -0.5: -1
    ExpectToInt(0, false, 0x3FC00000, 4, SEM_ROUND_ZERO, 32, false, 24);                 // 1.5, 4 fraction bits
    // A denormal reads as zero with FZ (DAZ in the fast path): FCVTPS gives 0, not 1.
    ExpectToInt(kFz, true, 1, 0, SEM_ROUND_UP, 32, false, 0);
    ExpectToInt(0, true, 1, 0, SEM_ROUND_UP, 32, false, 1);
}

// sem_fp_round_int and its fast version.
void ExpectRound(std::uint32_t fpcr, std::uint64_t x, unsigned rounding, bool exact, std::uint64_t expected) {
    ExpectBoth(
        fpcr, [&](BiwaCpu* cpu) { return sem_fast_fp_round_int(cpu, true, Opaque(x), rounding, exact); },
        [&](BiwaCpu* cpu) { return sem_fp_round_int(cpu, true, Opaque(x), rounding, exact); }, expected, "round");
}

TEST(A64FastPathTest, RoundsToIntegralAsArmDoes) {
    constexpr std::uint32_t kUpwards = 1u << SEM_FPCR_RMODE_SHIFT;
    ExpectRound(0, 0x4004000000000000, SEM_ROUND_NEAREST, false, 0x4000000000000000);   // FRINTN 2.5: 2
    ExpectRound(0, 0x4004000000000000, SEM_ROUND_AWAY, false, 0x4008000000000000);      // FRINTA 2.5: 3
    ExpectRound(0, 0xBFE0000000000000, SEM_ROUND_UP, false, 0x8000000000000000);        // FRINTP -0.5: -0
    ExpectRound(0, 0xBFF8000000000000, SEM_ROUND_ZERO, false, 0xBFF0000000000000);      // FRINTZ -1.5: -1
    ExpectRound(kUpwards, 0x3FF8000000000000, SEM_ROUND_UP, true, 0x4000000000000000);  // FRINTX 1.5, FPCR upwards
    ExpectRound(kFz, 1, SEM_ROUND_UP, false, 0);                                        // FRINTP of a denormal
    ExpectRound(0, 1, SEM_ROUND_UP, false, 0x3FF0000000000000);
    ExpectRound(kDn, 0x7FF0000000000001, SEM_ROUND_NEAREST, false, 0x7FF8000000000000);  // a NaN
}

TEST(A64FastPathTest, ConvertsBetweenPrecisionsAsArmDoes) {
    const auto narrow = [](std::uint32_t fpcr, std::uint64_t x, std::uint64_t expected) {
        ExpectBoth(
            fpcr, [&](BiwaCpu* cpu) { return sem_fast_fp_convert(cpu, true, Opaque(x)); },
            [&](BiwaCpu* cpu) { return sem_fp_convert(cpu, true, Opaque(x)); }, expected, "narrow");
    };
    // (1 - 2^-30) * 2^-126 rounds to the smallest single normal; ARM flushes it with FZ.
    narrow(kFz, 0x380FFFFFF8000000, 0);
    narrow(0, 0x380FFFFFF8000000, 0x00800000);
    narrow(0, 0x3FF0000000000001, 0x3F800000);  // 1 + 2^-52 rounds to 1
    narrow(0, 0x7FF9000000000000, 0x7FC80000);  // a NaN keeps the top of its payload
    const auto widen = [](std::uint32_t fpcr, std::uint64_t x, std::uint64_t expected) {
        ExpectBoth(
            fpcr, [&](BiwaCpu* cpu) { return sem_fast_fp_convert(cpu, false, Opaque(x)); },
            [&](BiwaCpu* cpu) { return sem_fp_convert(cpu, false, Opaque(x)); }, expected, "widen");
    };
    widen(0, 0x00000001, 0x36A0000000000000);  // 2^-149, exactly
    widen(kFz, 0x00000001, 0);
}

TEST(A64FastPathTest, ConvertsIntegersAsArmDoes) {
    constexpr std::uint32_t kTowardsZero = 3u << SEM_FPCR_RMODE_SHIFT;
    const auto convert = [](std::uint32_t fpcr, bool dbl, std::uint64_t value, unsigned bits, bool is_unsigned,
                            unsigned fbits, std::uint64_t expected) {
        ExpectBoth(
            fpcr, [&](BiwaCpu*) { return sem_fast_int_to_fp(dbl, Opaque(value), bits, is_unsigned, fbits); },
            [&](BiwaCpu*) { return sem_int_to_fp(dbl, Opaque(value), bits, is_unsigned, fbits); }, expected, "int");
    };
    convert(0, true, ~std::uint64_t{0}, 64, true, 0, 0x43F0000000000000);             // 2^64 - 1 rounds to 2^64
    convert(kTowardsZero, true, ~std::uint64_t{0}, 64, true, 0, 0x43EFFFFFFFFFFFFF);  // or down
    convert(0, false, 0xFFFFFFFF, 32, false, 0, 0xBF800000);                          // -1 as a W register
    convert(0, true, 24, 64, false, 4, 0x3FF8000000000000);                           // 24 / 2^4 = 1.5
    constexpr std::uint32_t kDownwards = 2u << SEM_FPCR_RMODE_SHIFT;
    convert(kDownwards, true, 0, 64, true, 0, 0);  // +0, not the -0 of a subtraction rounding down
}

// Four single lanes (lane 0 first) or two double ones as a vector register.
SemVec Lanes(std::uint64_t low, std::uint64_t high) {
    SemVec v{};
    for (unsigned i = 0; i < 8; ++i) {
        v.b[i] = static_cast<std::uint8_t>(Opaque(low) >> (8 * i));
        v.b[8 + i] = static_cast<std::uint8_t>(Opaque(high) >> (8 * i));
    }
    return v;
}
std::uint64_t Low(const SemVec& v) { return sem_lane(&v, 0, 8); }
std::uint64_t High(const SemVec& v) { return sem_lane(&v, 1, 8); }

// sem_simd_fp3 and its fast version give the same register; returns whether the fast path took it.
bool Fp3(std::uint32_t fpcr, unsigned op, bool q, bool pairwise, bool dbl, SemVec a, SemVec b, SemVec acc = {}) {
    SemVec exact{};
    SemVec fast{};
    bool taken = false;
    In(fpcr, false, [&](BiwaCpu* cpu) {
        exact = sem_simd_fp3(cpu, op, q, false, pairwise, dbl, a, b, acc);
        return std::uint64_t{0};
    });
    In(fpcr, true, [&](BiwaCpu* cpu) {
        SemVec out{};
        taken = sem_fast_try_simd_fp3(cpu, op, q, false, pairwise, dbl, a, b, acc, &out);
        fast = sem_fast_simd_fp3(cpu, op, q, false, pairwise, dbl, a, b, acc);
        return std::uint64_t{0};
    });
    EXPECT_EQ(Low(fast), Low(exact)) << op;
    EXPECT_EQ(High(fast), High(exact)) << op;
    return taken;
}

TEST(A64FastPathTest, ComputesSimdLanesAsArmDoes) {
    // fdiv v0.2s: the upper lanes are outside the form, even when they hold 0 / 0.
    EXPECT_EQ(kFastPath,
              Fp3(0, SEM_VF_DIV, false, false, false, Lanes(0x4000000040400000, 0), Lanes(0x3F80000040000000, 0)));
    // A NaN in an active lane goes to the exact core.
    EXPECT_FALSE(Fp3(0, SEM_VF_ADD, true, false, false, Lanes(0x3F80000000000000, 0x7F800001), Lanes(0, 0)));
    // FMAX in both orders: a signalling NaN, and zeros of both signs, differ.
    EXPECT_FALSE(Fp3(0, SEM_VF_MAX, true, false, false, Lanes(0x40A000007F800001, 0), Lanes(0x7F80000140A00000, 0)));
    EXPECT_FALSE(Fp3(0, SEM_VF_MIN, true, false, false, Lanes(0x80000000, 0), Lanes(0, 0)));
    EXPECT_EQ(kFastPath,
              Fp3(0, SEM_VF_MAX, true, false, false, Lanes(0x3F800000C0000000, 0), Lanes(0x4000000040000000, 0)));
    // With FZ a denormal operand is a zero: FMAX(+denormal, -1) is +0, not the denormal.
    EXPECT_EQ(kFastPath, Fp3(SEM_FPCR_FZ, SEM_VF_MAX, true, false, false, Lanes(1, 0), Lanes(0xBF800000, 0)));
    // FADDP v0.2s: a0 + a1, b0 + b1; fmla v0.2d.
    EXPECT_EQ(kFastPath,
              Fp3(0, SEM_VF_ADD, false, true, false, Lanes(0x400000003F800000, 0), Lanes(0x4080000040400000, 0)));
    EXPECT_EQ(kFastPath, Fp3(0, SEM_VF_MLA, true, false, true, Lanes(0x3FF8000000000000, 0x4000000000000000),
                             Lanes(0x4000000000000000, 0x4000000000000000), Lanes(0x3FF0000000000000, 0)));
    // With FZ a denormal compares equal to zero (operands flushed: Clang may test the bits instead).
    EXPECT_EQ(kFastPath, Fp3(kFz, SEM_VF_CMEQ, true, false, true, Lanes(1, 0x8000000000000001), Lanes(0, 0)));
    // Compares: a NaN is false, no exact core needed.
    EXPECT_EQ(kFastPath,
              Fp3(0, SEM_VF_CMGE, true, false, false, Lanes(0x7FC000003F800000, 0), Lanes(0x3F8000003F800000, 0)));
}

// sem_simd_fp1 and its fast version give the same register; returns whether the fast path took it.
bool Fp1(std::uint32_t fpcr, unsigned op, bool q, bool dbl, SemVec a, unsigned rounding, unsigned fbits) {
    SemVec exact{};
    SemVec fast{};
    bool taken = false;
    In(fpcr, false, [&](BiwaCpu* cpu) {
        exact = sem_simd_fp1(cpu, op, q, false, dbl, a, rounding, false, fbits, false);
        return std::uint64_t{0};
    });
    In(fpcr, true, [&](BiwaCpu* cpu) {
        SemVec out{};
        taken = sem_fast_try_simd_fp1(cpu, op, q, false, dbl, a, rounding, false, fbits, false, &out);
        fast = sem_fast_simd_fp1(cpu, op, q, false, dbl, a, rounding, false, fbits, false);
        return std::uint64_t{0};
    });
    EXPECT_EQ(Low(fast), Low(exact)) << op;
    EXPECT_EQ(High(fast), High(exact)) << op;
    return taken;
}

TEST(A64FastPathTest, ConvertsSimdLanesAsArmDoes) {
    // fcvtzs v0.4s: in range (up to the largest single below 2^31), then a NaN and 2^31 (INT32_MIN
    // from x86); fixed-point.
    EXPECT_EQ(kFastPath,
              Fp1(0, SEM_VF1_TO_INT, true, false, Lanes(0xC0200000BFC00000, 0x4EFFFFFF4E800000), SEM_ROUND_ZERO, 0));
    EXPECT_FALSE(Fp1(0, SEM_VF1_TO_INT, true, false, Lanes(0x7FC00000, 0), SEM_ROUND_ZERO, 0));
    EXPECT_FALSE(Fp1(0, SEM_VF1_TO_INT, true, false, Lanes(0, 0x4F000000), SEM_ROUND_ZERO, 0));
    EXPECT_EQ(kFastPath, Fp1(0, SEM_VF1_TO_INT, false, false, Lanes(0x3FC00000, 0), SEM_ROUND_ZERO, 4));
    // fcmeq v0.2d, v1.2d, #0 with FZ: denormals are zero.
    EXPECT_EQ(kFastPath, Fp1(kFz, SEM_VF1_CMEQ0, true, true, Lanes(1, 0x8000000000000001), 0, 0));
    EXPECT_EQ(kFastPath, Fp1(0, SEM_VF1_CMEQ0, true, true, Lanes(1, 0x8000000000000000), 0, 0));
    // frintn v0.2d; frinta has no fast path; scvtf v0.4s, #4.
    EXPECT_EQ(kFastPath,
              Fp1(0, SEM_VF1_ROUND, true, true, Lanes(0x4004000000000000, 0xBFE0000000000000), SEM_ROUND_NEAREST, 0));
    EXPECT_FALSE(Fp1(0, SEM_VF1_ROUND, true, true, Lanes(0x4004000000000000, 0), SEM_ROUND_AWAY, 0));
    EXPECT_EQ(kFastPath,
              Fp1(0, SEM_VF1_FROM_INT, true, false, Lanes(0xFFFFFFFF00000018, 0x7FFFFFFF), SEM_ROUND_NEAREST, 4));
    // fcvtn2 v0.4s, v1.2d keeps the low half; with FZ a lane tiny before rounding goes to the exact core.
    const SemVec old = Lanes(0x1122334455667788, 0x99AABBCCDDEEFF00);
    const SemVec wide = Lanes(0x3FF0000000000000, 0x380FFFFFF8000000);
    for (const std::uint32_t fpcr : {0u, std::uint32_t{SEM_FPCR_FZ}}) {
        const auto narrow = [&](bool fast) {
            return In(fpcr, fast, [&](BiwaCpu* cpu) {
                const SemVec r = fast ? sem_fast_simd_fcvtn(cpu, true, false, true, false, wide, old)
                                      : sem_simd_fcvtn(cpu, true, false, true, false, wide, old);
                return Low(r) == Low(old) ? High(r) : 0xBAD;
            });
        };
        EXPECT_EQ(narrow(true), narrow(false)) << fpcr;
    }
}

}  // namespace
