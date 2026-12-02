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

}  // namespace
