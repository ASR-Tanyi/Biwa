// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The runtime's dispatch with real lifted code: the emitter's test program (lift/emit_program.h),
// emitted strict and with the FP fast path, runs through biwa::rt and must leave the CPU as the
// runtime's interpreter alone does (with the takeover and the hook in both).

#include <gtest/gtest.h>
#include <immintrin.h>
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <span>
#include <string>

#include "biwa/a64/a64_sem.h"
#include "biwa/rt/dispatch.h"
#include "lift/emit_program.h"

extern "C" {
extern const BiwaLiftedFunction strict_functions[];
extern const unsigned strict_functions_count;
extern const BiwaLiftedFunction fast_functions[];
extern const unsigned fast_functions_count;
extern const BiwaLiftedFunction locals_strict_functions[];
extern const unsigned locals_strict_functions_count;
extern const BiwaLiftedFunction locals_fast_functions[];
extern const unsigned locals_fast_functions_count;

// MXCSR as the hook and the takeover last saw it.
unsigned g_hook_csr = 0;
unsigned g_takeover_csr = 0;

void test_hook(BiwaCpu* BIWA_RESTRICT c) {
    g_hook_csr = _mm_getcsr();
    c->x[0] *= 2;
}
void test_takeover(BiwaCpu* BIWA_RESTRICT c, uint64_t /*ret*/) {
    g_takeover_csr = _mm_getcsr();
    c->x[0] += 7;
}
}

namespace {

using biwa::rt::GuestStop;
using biwa::test::kProgramBase;

constexpr std::uint64_t kStop = 0x7FFF0000;

// The program at its address (or anywhere, with BIWA_GUEST_OFFSET).
class ProgramMemory {
   public:
    ProgramMemory() {
#ifdef BIWA_GUEST_OFFSET
        void* const at = nullptr;
        const int fixed = 0;
#else
        void* const at = reinterpret_cast<void*>(kProgramBase);  // NOLINT(performance-no-int-to-ptr): its address
        const int fixed = MAP_FIXED_NOREPLACE;
#endif
        void* p =
            mmap(at, biwa::test::kProgramSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | fixed, -1, 0);
        if (p != MAP_FAILED && (at == nullptr || p == at)) {
            data_ = p;
            const biwa::lift::Module module = biwa::test::Program();
            std::memcpy(data_, module.image.data(), module.image.size());
#ifdef BIWA_GUEST_OFFSET
            biwa_guest_offset = reinterpret_cast<std::uintptr_t>(p) - kProgramBase;
#endif
        } else if (p != MAP_FAILED) {
            munmap(p, biwa::test::kProgramSize);
        }
    }
    ~ProgramMemory() {
        if (data_ != nullptr) {
            munmap(data_, biwa::test::kProgramSize);
#ifdef BIWA_GUEST_OFFSET
            biwa_guest_offset = 0;
#endif
        }
    }
    ProgramMemory(const ProgramMemory&) = delete;
    ProgramMemory& operator=(const ProgramMemory&) = delete;
    ProgramMemory(ProgramMemory&&) = delete;
    ProgramMemory& operator=(ProgramMemory&&) = delete;

    [[nodiscard]] bool Mapped() const { return data_ != nullptr; }

   private:
    void* data_ = nullptr;
};

struct Outcome {
    BiwaCpu cpu{};
    std::optional<GuestStop> stop;
    biwa::rt::Stats stats;
};

const std::array<BiwaLiftedFunction, 1> kTakeoverOnly = {{{kProgramBase + biwa::test::kTaken, test_takeover}}};
const std::array<BiwaHookEntry, 1> kHooks = {{{kProgramBase + biwa::test::kHook, test_hook}}};

Outcome RunWith(std::span<const BiwaLiftedFunction> functions, bool strict, std::uint64_t entry, std::uint64_t x0) {
    biwa::rt::SetCode({.functions = functions, .hooks = kHooks, .strict_fp = strict});
    biwa::rt::ResetThreadStats();
    Outcome run;
    run.cpu.x[0] = x0;
    run.cpu.x[30] = kStop;
    run.cpu.sp = kProgramBase + biwa::test::kProgramSize;  // a stack at the top of the program's data
    run.cpu.pc = kProgramBase + entry;
    try {
        biwa::rt::Run(run.cpu, kStop);
    } catch (const GuestStop& stop) {
        run.stop = stop;
    }
    run.stats = biwa::rt::ThreadStats();
    biwa::rt::SetCode({});
    return run;
}

// The flags only with `flags` (phase 2 leaves them undefined after calls and returns, as AAPCS64
// does).
std::string Differences(const Outcome& reference, const Outcome& lifted, bool fast, bool flags) {
    std::string out;
    const auto field = [&](std::string_view name, std::uint64_t a, std::uint64_t b) {
        if (a != b) {
            out += std::format("{}: {:#x} != {:#x}\n", name, a, b);
        }
    };
    for (unsigned i = 0; i < 31; ++i) {
        field(std::format("x{}", i), reference.cpu.x[i], lifted.cpu.x[i]);
    }
    field("sp", reference.cpu.sp, lifted.cpu.sp);
    if (flags) {
        field("nzcv", reference.cpu.nzcv, lifted.cpu.nzcv);
    }
    field("fpcr", reference.cpu.fpcr, lifted.cpu.fpcr);
    const std::uint32_t ieee = fast ? ~std::uint32_t{0x9F} : ~std::uint32_t{0};  // the fast path's are best effort
    field("fpsr", reference.cpu.fpsr & ieee, lifted.cpu.fpsr & ieee);
    for (unsigned i = 0; i < 32; ++i) {
        if (std::memcmp(reference.cpu.v[i], lifted.cpu.v[i], 16) != 0) {
            out += std::format("v{} differs\n", i);
        }
    }
    field("stopped", reference.stop.has_value() ? 1 : 0, lifted.stop.has_value() ? 1 : 0);
    if (reference.stop && lifted.stop) {
        field("stop kind", static_cast<std::uint64_t>(reference.stop->kind),
              static_cast<std::uint64_t>(lifted.stop->kind));
        field("stop detail", reference.stop->detail, lifted.stop->detail);
        field("stop pc", reference.stop->pc, lifted.stop->pc);
    }
    return out;
}

class RuntimeLiftedTest : public testing::Test {
   protected:
    void SetUp() override {
        ASSERT_TRUE(memory_.Mapped()) << "cannot map the program";
        biwa::rt::SetSupervisorCall([](BiwaCpu& c, std::uint32_t imm) { c.x[0] += std::uint64_t{imm} * 100; });
    }
    void TearDown() override { biwa::rt::SetSupervisorCall(nullptr); }

    // Runs `entry` lifted (strict and fast, registers in `c` and in locals) and on the
    // interpreter; returns the fast run with registers in locals.
    static Outcome Compare(std::uint64_t entry, std::uint64_t x0) {
        const Outcome reference = RunWith(kTakeoverOnly, true, entry, x0);
        Outcome fast;
        for (const bool locals : {false, true}) {
            for (const bool is_fast : {false, true}) {
                const std::span<const BiwaLiftedFunction> functions =
                    locals ? (is_fast ? std::span(locals_fast_functions, locals_fast_functions_count)
                                      : std::span(locals_strict_functions, locals_strict_functions_count))
                           : (is_fast ? std::span(fast_functions, fast_functions_count)
                                      : std::span(strict_functions, strict_functions_count));
                const Outcome lifted = RunWith(functions, !is_fast, entry, x0);
                EXPECT_EQ(Differences(reference, lifted, is_fast, !locals), "")
                    << std::format("entry {:#x}, x0 {}, {}, {}", entry, x0, is_fast ? "fast" : "strict",
                                   locals ? "registers in locals" : "strict_state");
                if (is_fast && locals) {
                    fast = lifted;
                }
            }
        }
        return fast;
    }

    ProgramMemory memory_;
};

TEST_F(RuntimeLiftedTest, RunsTheProgramAsTheInterpreterDoes) {
    for (const std::uint64_t entry :
         {biwa::test::kMain, biwa::test::kTable, biwa::test::kCallsImports, biwa::test::kCallsIndirect,
          biwa::test::kTailTaken, biwa::test::kFpcr, biwa::test::kSumOfSquares, biwa::test::kFlagsAcrossBr}) {
        for (const std::uint64_t x0 : {0u, 1u, 3u, 5u}) {
            Compare(entry, x0);
        }
    }
    // main's RET to a label that is no function starts the interpreter; the rest is lifted.
    const Outcome main = Compare(biwa::test::kMain, 1);
    EXPECT_GE(main.stats.interpreted, 1U);
    EXPECT_LT(main.stats.steps, 10U);
}

TEST_F(RuntimeLiftedTest, StopsWhereTheInterpreterStops) {
    const Outcome breaks = Compare(biwa::test::kBreaks, 1);
    ASSERT_TRUE(breaks.stop.has_value());
    EXPECT_EQ(breaks.stop.value_or(GuestStop{}).detail, unsigned{BIWA_TRAP_BREAKPOINT});
    const Outcome undefined = Compare(biwa::test::kUndefined, 1);
    EXPECT_EQ(undefined.stop.value_or(GuestStop{}).detail, unsigned{BIWA_TRAP_UNDEFINED});
}

// Lifted code calls the port's takeover and hook in the host's default FP environment, whatever
// FPCR says (here: flush to zero and rounding upwards, which the fast path puts into MXCSR).
TEST_F(RuntimeLiftedTest, CallsPortCodeInTheHostsFpEnvironment) {
    biwa::rt::SetCode({.functions = std::span(fast_functions, fast_functions_count),
                       .hooks = kHooks,
                       .strict_fp = false,
                       .resume_sites = {}});
    for (const std::uint64_t entry : {biwa::test::kTailTaken, biwa::test::kHooked}) {
        BiwaCpu cpu{};
        cpu.fpcr = SEM_FPCR_FZ | (1u << SEM_FPCR_RMODE_SHIFT);
        cpu.x[30] = kStop;
        cpu.pc = kProgramBase + entry;
        g_hook_csr = 0;
        g_takeover_csr = 0;
        biwa::rt::Run(cpu, kStop);
        EXPECT_EQ(entry == biwa::test::kTailTaken ? g_takeover_csr : g_hook_csr, 0x1F80U) << std::hex << entry;
    }
    biwa::rt::SetCode({});
}

}  // namespace
