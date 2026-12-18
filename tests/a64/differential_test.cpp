// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Lifted code against the interpreter (docs/design/09-testing-and-debugging.md): every lowered form,
// written as C by CallWriter and built with the flags of lifted code (lowered_cases.c), runs from
// the same random states as the interpreter's Step; registers, flags, FP control registers, the
// exclusive monitor, memory and the outcome must match.

#include <gtest/gtest.h>
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <cfenv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "a64/cpu_state.h"
#include "a64/lowered_cases.h"
#include "biwa/a64/a64_fast.h"
#include "biwa/a64/a64_sem.h"
#include "biwa/a64/decoder.h"
#include "biwa/a64/interpreter.h"

namespace {

using biwa::a64::Op;
using biwa::a64::StepResult;

constexpr int kStatesPerCase = 6;
// Bases sit within kBaseRange of the middle of the memory and index registers below kIndexLimit,
// so every store lands within kWindow of the middle: the farthest is a Q register at the largest
// scaled offset, 4095 * 16 past a base (a scaled index reaches 0x3FF << 4 at most).
constexpr std::uint64_t kBaseRange = 0x4000;
constexpr std::uint64_t kIndexLimit = 0x400;
constexpr std::uint64_t kWindow = 0x18000;
static_assert(kBaseRange + std::uint64_t{4095} * 16 + 16 <= kWindow && (kIndexLimit << 4) + kBaseRange <= kWindow);
static_assert(BIWA_CASE_MEMORY_SIZE / 2 >= kWindow);

// The memory the cases expect, at its fixed address, filled with random bytes.
class GuestMemory {
   public:
    GuestMemory() {
        void* p = mmap(reinterpret_cast<void*>(BIWA_CASE_MEMORY), BIWA_CASE_MEMORY_SIZE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == reinterpret_cast<void*>(BIWA_CASE_MEMORY)) {
            data_ = static_cast<std::uint8_t*>(p);
            std::mt19937_64 rng(std::hash<std::string_view>{}("GuestMemory"));
            for (std::size_t i = 0; i < BIWA_CASE_MEMORY_SIZE; i += 8) {
                const std::uint64_t value = rng();
                std::memcpy(data_ + i, &value, 8);
            }
        } else if (p != MAP_FAILED) {
            munmap(p, BIWA_CASE_MEMORY_SIZE);
        }
    }
    ~GuestMemory() {
        if (data_ != nullptr) {
            munmap(data_, BIWA_CASE_MEMORY_SIZE);
        }
    }
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    [[nodiscard]] bool Mapped() const { return data_ != nullptr; }
    static std::uint64_t Middle() { return BIWA_CASE_MEMORY + BIWA_CASE_MEMORY_SIZE / 2; }
    // The bytes stores may change.
    [[nodiscard]] std::span<std::uint8_t> Window() const {
        return {data_ + BIWA_CASE_MEMORY_SIZE / 2 - kWindow, 2 * kWindow};
    }
    [[nodiscard]] std::span<std::uint8_t> All() const { return {data_, BIWA_CASE_MEMORY_SIZE}; }

   private:
    std::uint8_t* data_ = nullptr;
};

bool HasField(Op op, char letter) { return biwa::a64::Info(op).pattern.contains(letter); }

// The outcome as the case functions report it.
int Outcome(StepResult result) {
    switch (result) {
        case StepResult::kOk:
            return BIWA_CASE_OK;
        case StepResult::kAlignmentFault:
            return BIWA_CASE_ALIGNMENT_FAULT;
        case StepResult::kSupervisorCall:
            return BIWA_CASE_SUPERVISOR_CALL;
        case StepResult::kBreakpoint:
            return BIWA_CASE_BREAKPOINT;
        default:
            return -1;
    }
}

// Whether `op` adds Xm to its base address (so Xm must be a small index, not an address).
bool IndexesWithRm(Op op) {
    return op == Op::STRx_reg || op == Op::LDRx_reg || op == Op::STR_reg_fpsimd || op == Op::LDR_reg_fpsimd;
}

// A random state for `word`: the base register near the middle of the memory (aligned to 16 every
// other time, for exclusives), an index register small, and the exclusive monitor sometimes on the
// address with the value memory holds. nullopt when Rm would index from an address.
std::optional<BiwaCpu> StateFor(Op op, std::uint32_t word, std::uint64_t pc, std::mt19937_64& rng) {
    biwa::test::CpuState state = biwa::test::RandomState(rng);
    state.pc = pc;
    const std::uint64_t base = GuestMemory::Middle() - kBaseRange + rng() % (2 * kBaseRange);
    const std::uint64_t address = rng() % 2 == 0 ? base & ~std::uint64_t{15} : base;
    state.sp = address & ~std::uint64_t{15};
    const char address_letter = op == Op::DC_ZVA ? 't' : 'n';
    std::uint32_t n = 31;
    if (HasField(op, address_letter)) {
        n = biwa::a64::Field(op, word, address_letter);
        if (n != 31) {
            state.x[n] = address;
        }
    }
    if (IndexesWithRm(op)) {
        const std::uint32_t m = biwa::a64::Field(op, word, 'm');
        if (m == n && m != 31) {
            return std::nullopt;
        }
        if (m != 31) {
            state.x[m] = rng() % kIndexLimit;  // small either way: zero- or sign-extended, W or X
        }
    }
    BiwaCpu cpu = biwa::test::ToBiwa(state);
    if (rng() % 2 == 0) {
        const std::uint64_t at = n == 31 ? state.sp : state.x[n];
        cpu.excl.valid = 1;
        cpu.excl.addr = at;
        cpu.excl.size = static_cast<std::uint8_t>(1u << (rng() % 5));
        cpu.excl.lo = sem_read(at, 8);
        cpu.excl.hi = sem_read(at + 8, 8);
    }
    return cpu;
}

// The differences between two runs, one per line; empty when they agree.
std::string Differences(const BiwaCpu& interpreted, const BiwaCpu& lifted) {
    std::string out = biwa::test::Diff(biwa::test::FromBiwa(interpreted), biwa::test::FromBiwa(lifted));
    const auto field = [&](const char* name, std::uint64_t a, std::uint64_t b) {
        if (a != b) {
            out += std::format("{}: {:#x} != {:#x}\n", name, a, b);
        }
    };
    field("monitor valid", interpreted.excl.valid, lifted.excl.valid);
    if (interpreted.excl.valid != 0 && lifted.excl.valid != 0) {
        field("monitor address", interpreted.excl.addr, lifted.excl.addr);
        field("monitor size", interpreted.excl.size, lifted.excl.size);
        field("monitor low", interpreted.excl.lo, lifted.excl.lo);
        field("monitor high", interpreted.excl.hi, lifted.excl.hi);
    }
    return out;
}

// One run with the host's FP environment as guest code sees it (the exact model, or with `fast` the
// fast path's, DAZ and FTZ following FPCR.FZ), and the host's own restored after.
template <class Run>
auto Guarded(BiwaCpu& cpu, Run run, bool fast = false) {
    std::fenv_t host{};
    std::fegetenv(&host);
    if (fast) {
        sem_fast_fp_enter(&cpu);
    } else {
        sem_fp_enter(&cpu);
    }
    const auto result = run();
    sem_fp_fold(&cpu);
    std::fesetenv(&host);
    return result;
}

// Runs each case from random states in the interpreter and lifted; state, memory and outcome must
// match.
void CheckCases(std::span<const BiwaLoweredCase> cases, std::string_view seed) {
    const GuestMemory memory;
    ASSERT_TRUE(memory.Mapped()) << std::format("cannot map the cases' memory at {:#x}", BIWA_CASE_MEMORY);
    std::mt19937_64 rng(std::hash<std::string_view>{}(seed));
    const std::span<std::uint8_t> window = memory.Window();
    const std::vector<std::uint8_t> initial(memory.All().begin(), memory.All().end());
    std::vector<std::uint8_t> before(window.size());
    std::vector<std::uint8_t> interpreted_memory(window.size());
    std::size_t runs = 0;
    std::size_t failures = 0;
    for (std::size_t i = 0; i < cases.size() && failures < 20; ++i) {
        const BiwaLoweredCase& lowered = cases[i];
        const Op op = biwa::a64::Decode(lowered.word).value_or(Op::NOP);
        ASSERT_EQ(biwa::a64::Decode(lowered.word), op);
        for (int k = 0; k < kStatesPerCase; ++k) {
            const std::optional<BiwaCpu> start = StateFor(op, lowered.word, lowered.pc, rng);
            if (!start) {
                continue;
            }
            std::ranges::copy(window, before.begin());
            BiwaCpu interpreted = *start;
            const int interpreted_outcome =
                Outcome(Guarded(interpreted, [&] { return biwa::a64::Step(interpreted, lowered.word); }));
            std::ranges::copy(window, interpreted_memory.begin());
            std::ranges::copy(before, window.begin());
            BiwaCpu lifted = *start;
            const int lifted_outcome = Guarded(lifted, [&] { return lowered.run(&lifted); });
            ++runs;
            const std::string differences = Differences(interpreted, lifted);
            const bool same_memory = std::ranges::equal(window, interpreted_memory);
            if (interpreted_outcome != lifted_outcome || !differences.empty() || !same_memory) {
                ++failures;
                ADD_FAILURE() << std::format("{} {:08x} at {:#x}: outcome {} / {}{}\n{}", biwa::a64::Info(op).id,
                                             lowered.word, lowered.pc, interpreted_outcome, lifted_outcome,
                                             same_memory ? "" : ", memory differs", differences);
            }
        }
    }
    EXPECT_GT(runs, cases.size() * 4);
    // No store left the window, where it would have escaped both the restore and the comparison.
    const std::size_t low = BIWA_CASE_MEMORY_SIZE / 2 - kWindow;
    const std::size_t high = BIWA_CASE_MEMORY_SIZE / 2 + kWindow;
    EXPECT_TRUE(std::equal(initial.begin(), initial.begin() + static_cast<std::ptrdiff_t>(low), memory.All().begin()));
    EXPECT_TRUE(std::equal(initial.begin() + static_cast<std::ptrdiff_t>(high), initial.end(),
                           memory.All().begin() + static_cast<std::ptrdiff_t>(high)));
}

TEST(A64DifferentialTest, LiftedCodeMatchesTheInterpreter) {
    ASSERT_GT(biwa_lowered_case_count, 1000u);
    CheckCases({biwa_lowered_cases, biwa_lowered_case_count}, "LiftedCodeMatchesTheInterpreter");
}

// Every form again with its registers in C locals (phase 2): read from the CPU state first,
// written back at the end, at branches, traps and SVCs.
TEST(A64DifferentialTest, LiftedCodeWithRegistersInLocalsMatchesTheInterpreter) {
    ASSERT_EQ(biwa_lowered_local_case_count + biwa_lowered_local_case_count_2, biwa_lowered_case_count);
    CheckCases({biwa_lowered_local_cases, biwa_lowered_local_case_count},
               "LiftedCodeWithRegistersInLocalsMatchesTheInterpreter");
    CheckCases({biwa_lowered_local_cases_2, biwa_lowered_local_case_count_2},
               "LiftedCodeWithRegistersInLocalsMatchesTheInterpreter, second half");
}

// FPSR in the fast path: its cumulative IEEE flags (IOC, DZC, OFC, UFC, IXC, IDC) are best effort,
// so they are taken from the interpreter's; QC and the rest must match.
std::uint32_t BestEffortFlagsAsInterpreted(std::uint32_t lifted, std::uint32_t interpreted) {
    constexpr std::uint32_t kIeeeFlags =
        SEM_FPSR_IOC | SEM_FPSR_DZC | SEM_FPSR_OFC | SEM_FPSR_UFC | SEM_FPSR_IXC | SEM_FPSR_IDC;
    static_assert(kIeeeFlags == 0x9F);
    return (lifted & ~kIeeeFlags) | (interpreted & kIeeeFlags);
}

// Runs each sequence from random states, instruction by instruction in the interpreter and as one
// block lifted; with the fast path, FPSR's IEEE flags are left out of the comparison.
void CheckSequences(std::span<const BiwaLoweredSequence> sequences, bool fast, std::string_view seed) {
    std::mt19937_64 rng(std::hash<std::string_view>{}(seed));
    std::size_t failures = 0;
    for (std::size_t i = 0; i < sequences.size() && failures < 20; ++i) {
        const BiwaLoweredSequence& sequence = sequences[i];
        for (int k = 0; k < kStatesPerCase; ++k) {
            biwa::test::CpuState state = biwa::test::RandomState(rng);
            state.pc = sequence.pc;
            const BiwaCpu start = biwa::test::ToBiwa(state);
            BiwaCpu interpreted = start;
            const int interpreted_outcome = Guarded(interpreted, [&] {
                for (const std::uint32_t word : sequence.words) {
                    const StepResult result = biwa::a64::Step(interpreted, word);
                    if (result != StepResult::kOk) {
                        return Outcome(result);
                    }
                }
                return int{BIWA_CASE_OK};
            });
            BiwaCpu lifted = start;
            const int lifted_outcome = Guarded(lifted, [&] { return sequence.run(&lifted); }, fast);
            if (fast) {
                lifted.fpsr = BestEffortFlagsAsInterpreted(lifted.fpsr, interpreted.fpsr);
            }
            const std::string differences = Differences(interpreted, lifted);
            if (interpreted_outcome != lifted_outcome || !differences.empty()) {
                ++failures;
                std::string words;
                for (const std::uint32_t word : sequence.words) {
                    words += std::format(" {:08x}", word);
                }
                ADD_FAILURE() << std::format("sequence {} ({}): outcome {} / {}\n{}", i, words, interpreted_outcome,
                                             lifted_outcome, differences);
            }
        }
    }
}

// Sequences of register-only instructions written as one block: the FP environment carried from
// one to the next (MSR FPCR in the middle of FP code, MRS FPSR after it), flags and values feeding
// later instructions.
TEST(A64DifferentialTest, LiftedSequencesMatchTheInterpreter) {
    ASSERT_GT(biwa_lowered_sequence_count, 100u);
    CheckSequences({biwa_lowered_sequences, biwa_lowered_sequence_count}, false, "LiftedSequencesMatchTheInterpreter");
}

// The FP fast path (a64_fast.h) gives the interpreter's values for every FPCR: NaNs, and with FZ
// the results that may have been tiny before rounding, go to the exact cores. FPSR's IEEE flags are
// best effort there; QC is exact.
TEST(A64DifferentialTest, FastPathValuesMatchTheInterpreter) {
    ASSERT_GT(biwa_lowered_fast_case_count, 500u);
    std::mt19937_64 rng(std::hash<std::string>{}("FastPathValuesMatchTheInterpreter"));
    std::size_t failures = 0;
    for (unsigned i = 0; i < biwa_lowered_fast_case_count && failures < 20; ++i) {
        const BiwaLoweredCase& lowered = biwa_lowered_fast_cases[i];
        for (int k = 0; k < kStatesPerCase; ++k) {
            biwa::test::CpuState state = biwa::test::RandomState(rng);
            state.pc = lowered.pc;
            const BiwaCpu start = biwa::test::ToBiwa(state);
            BiwaCpu interpreted = start;
            const int interpreted_outcome =
                Outcome(Guarded(interpreted, [&] { return biwa::a64::Step(interpreted, lowered.word); }));
            BiwaCpu lifted = start;
            const int lifted_outcome = Guarded(lifted, [&] { return lowered.run(&lifted); }, true);
            lifted.fpsr = BestEffortFlagsAsInterpreted(lifted.fpsr, interpreted.fpsr);
            const std::string differences = Differences(interpreted, lifted);
            if (interpreted_outcome != lifted_outcome || !differences.empty()) {
                ++failures;
                const Op op = biwa::a64::Decode(lowered.word).value_or(Op::NOP);
                ADD_FAILURE() << std::format("{} {:08x}: outcome {} / {}\n{}", biwa::a64::Info(op).id, lowered.word,
                                             interpreted_outcome, lifted_outcome, differences);
            }
        }
    }
}

TEST(A64DifferentialTest, FastPathSequencesMatchTheInterpreter) {
    ASSERT_GT(biwa_lowered_fast_sequence_count, 100u);
    CheckSequences({biwa_lowered_fast_sequences, biwa_lowered_fast_sequence_count}, true,
                   "FastPathSequencesMatchTheInterpreter");
}

// The sequences with their registers in locals, written back and read again around MSR FPCR: values
// and flags carried in locals from one instruction to the next, the FP environment changing between.
TEST(A64DifferentialTest, SequencesWithRegistersInLocalsMatchTheInterpreter) {
    ASSERT_EQ(biwa_lowered_local_sequence_count, biwa_lowered_sequence_count);
    CheckSequences({biwa_lowered_local_sequences, biwa_lowered_local_sequence_count}, false,
                   "SequencesWithRegistersInLocalsMatchTheInterpreter");
    // From the fast sequences' own states: other states can meet the fast path's known limit, a
    // constant folded assuming round to nearest (an FCMGE's mask converted by UCVTF; doc 04).
    ASSERT_EQ(biwa_lowered_local_fast_sequence_count, biwa_lowered_fast_sequence_count);
    CheckSequences({biwa_lowered_local_fast_sequences, biwa_lowered_local_fast_sequence_count}, true,
                   "FastPathSequencesMatchTheInterpreter");
}

}  // namespace
