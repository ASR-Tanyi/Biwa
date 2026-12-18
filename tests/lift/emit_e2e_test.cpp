// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The emitter end to end: the test program (emit_program.h), emitted as C strict and with the FP
// fast path, each with the registers in `c` (phase 1, strict_state) and in locals (phase 2), and
// built with the flags of lifted code (emitted_*.c), runs at its fixed address with a small runtime
// (dispatch through the function table, the interpreter where it has no function, a hook, a
// takeover, SVCs and traps), and must leave the CPU as the interpreter alone does: in phase 2 but
// for the flags, which calls and returns leave undefined (AAPCS64) and phase 2 does not write back
// there.

#include <gtest/gtest.h>
#include <sys/mman.h>

#include <algorithm>
#include <cfenv>
#include <csetjmp>
#include <cstdint>
#include <cstring>
#include <format>
#include <span>
#include <string>

#include "biwa/a64/a64_fast.h"
#include "biwa/a64/interpreter.h"
#include "biwa/a64/lifted.h"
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
}

namespace {

using biwa::a64::StepResult;
using biwa::test::kProgramBase;

constexpr std::uint64_t kStop = 0x7FFF0000;  // where the first function returns to: no code

// What happened during a run, besides the CPU state.
struct Counts {
    unsigned hooks = 0;
    unsigned takeovers = 0;
    unsigned supervisor_calls = 0;
    unsigned dispatched = 0;   // rt_jump or rt_call to a function of the table
    unsigned interpreted = 0;  // ... to code the table has no function for
};

// The runtime's state during a lifted run.
std::span<const BiwaLiftedFunction> g_functions;
bool g_fast = false;
bool g_lifted = false;
Counts g_counts;
std::jmp_buf g_trapped;
unsigned g_trap = 0;

void HookEffect(BiwaCpu& cpu) {
    ++g_counts.hooks;
    cpu.x[0] *= 2;
}
void TakeoverEffect(BiwaCpu& cpu) {
    ++g_counts.takeovers;
    cpu.x[0] += 7;
}
void SupervisorCallEffect(BiwaCpu& cpu, std::uint32_t imm) {
    ++g_counts.supervisor_calls;
    cpu.x[0] += std::uint64_t{imm} * 100;
}

unsigned TrapKind(StepResult result) {
    switch (result) {
        case StepResult::kBreakpoint:
            return BIWA_TRAP_BREAKPOINT;
        case StepResult::kAlignmentFault:
            return BIWA_TRAP_ALIGNMENT;
        default:
            return BIWA_TRAP_UNDEFINED;
    }
}

// The interpreter from cpu.pc until pc is `stop`, with the hook and the takeover as the emitted code
// has them; the trap's kind if one stops it (in a lifted run, it unwinds to the run instead).
unsigned Interpret(BiwaCpu& cpu, std::uint64_t stop) {
    while (cpu.pc != stop) {
        if (cpu.pc == kProgramBase + biwa::test::kTaken) {
            TakeoverEffect(cpu);
            cpu.pc = cpu.x[30];
            continue;
        }
        if (cpu.pc == kProgramBase + biwa::test::kHook) {
            HookEffect(cpu);
        }
        const auto word = static_cast<std::uint32_t>(sem_read(cpu.pc, 4));
        const StepResult result = biwa::a64::Step(cpu, word);
        if (result == StepResult::kSupervisorCall) {
            SupervisorCallEffect(cpu, (word >> 5) & 0xFFFF);
        } else if (result != StepResult::kOk) {
            if (g_lifted) {
                g_trap = TrapKind(result);
                std::longjmp(g_trapped, 1);
            }
            return TrapKind(result);
        }
    }
    return 0;
}

}  // namespace

extern "C" {

void rt_jump(BiwaCpu* BIWA_RESTRICT c, uint64_t ret) {
    const auto found = std::ranges::lower_bound(g_functions, c->pc, {}, &BiwaLiftedFunction::address);
    if (found != g_functions.end() && found->address == c->pc) {
        ++g_counts.dispatched;
        found->function(c, ret);
        return;
    }
    ++g_counts.interpreted;  // the interpreter runs in the exact model
    sem_fp_fold(c);
    sem_fp_enter(c);
    Interpret(*c, ret);
    sem_fp_fold(c);
    if (g_fast) {
        sem_fast_fp_enter(c);
    }
}

void rt_call(BiwaCpu* BIWA_RESTRICT c, uint64_t target, uint64_t ret) {
    c->pc = target;
    rt_jump(c, ret);
}

void rt_svc(BiwaCpu* BIWA_RESTRICT c, uint32_t imm) { SupervisorCallEffect(*c, imm); }

void rt_trap(BiwaCpu* BIWA_RESTRICT /*c*/, unsigned kind) {
    g_trap = kind;
    std::longjmp(g_trapped, 1);
}

uint64_t rt_counter(void) { return 0; }

uint32_t rt_host_enter(BiwaCpu* BIWA_RESTRICT c) {
    sem_fp_fold(c);
    const uint32_t guest = _mm_getcsr();
    _mm_setcsr(0x1F80);
    return guest;
}

void rt_host_leave(BiwaCpu* BIWA_RESTRICT /*c*/, uint32_t guest) { _mm_setcsr(guest); }

void test_hook(BiwaCpu* BIWA_RESTRICT c) { HookEffect(*c); }

void test_takeover(BiwaCpu* BIWA_RESTRICT c, uint64_t /*ret*/) { TakeoverEffect(*c); }

}  // extern "C"

namespace {

// The program at its address, with its GOT slots and table as rtld and the build left them. With
// BIWA_GUEST_OFFSET it lies wherever the system puts it, and guest accesses add the difference.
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
            data_ = static_cast<std::uint8_t*>(p);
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

    [[nodiscard]] bool Mapped() const { return data_ != nullptr; }
    [[nodiscard]] std::uint8_t* At(std::uint64_t offset) const { return data_ + offset; }

   private:
    std::uint8_t* data_ = nullptr;
};

struct Outcome {
    BiwaCpu cpu{};
    unsigned trap = 0;
    Counts counts{};
};

BiwaCpu Start(std::uint64_t entry, std::uint64_t x0) {
    BiwaCpu cpu{};
    cpu.x[0] = x0;
    cpu.x[30] = kStop;
    cpu.sp = kProgramBase + biwa::test::kProgramSize;  // a stack at the top of the program's data
    cpu.pc = kProgramBase + entry;
    return cpu;
}

Outcome Reference(std::uint64_t entry, std::uint64_t x0) {
    Outcome run{.cpu = Start(entry, x0)};
    g_lifted = false;
    g_counts = {};
    std::fenv_t host{};
    std::fegetenv(&host);
    sem_fp_enter(&run.cpu);
    run.trap = Interpret(run.cpu, kStop);
    sem_fp_fold(&run.cpu);
    std::fesetenv(&host);
    run.counts = g_counts;
    return run;
}

// How the program was emitted.
struct Variant {
    bool fast;
    bool locals;
};

std::span<const BiwaLiftedFunction> FunctionsOf(Variant variant) {
    if (variant.locals) {
        return variant.fast ? std::span(locals_fast_functions, locals_fast_functions_count)
                            : std::span(locals_strict_functions, locals_strict_functions_count);
    }
    return variant.fast ? std::span(fast_functions, fast_functions_count)
                        : std::span(strict_functions, strict_functions_count);
}

Outcome Lifted(Variant variant, std::uint64_t entry, std::uint64_t x0) {
    static Outcome run;  // set across the longjmp
    const bool fast = variant.fast;
    run = Outcome{.cpu = Start(entry, x0)};
    g_functions = FunctionsOf(variant);
    g_fast = fast;
    g_lifted = true;
    g_counts = {};
    g_trap = 0;
    std::fenv_t host{};
    std::fegetenv(&host);
    if (fast) {
        sem_fast_fp_enter(&run.cpu);
    } else {
        sem_fp_enter(&run.cpu);
    }
    if (setjmp(g_trapped) == 0) {
        const auto function = std::ranges::find(g_functions, run.cpu.pc, &BiwaLiftedFunction::address);
        EXPECT_NE(function, g_functions.end());
        if (function != g_functions.end()) {
            function->function(&run.cpu, kStop);
        }
    }
    run.trap = g_trap;
    sem_fp_fold(&run.cpu);
    std::fesetenv(&host);
    g_lifted = false;
    run.counts = g_counts;
    return run;
}

// The differences between two runs; pc only matters at a trap (lifted code keeps it at branches),
// the flags not in phase 2.
std::string Differences(const Outcome& reference, const Outcome& lifted, Variant variant) {
    const bool fast = variant.fast;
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
    if (!variant.locals) {
        field("nzcv", reference.cpu.nzcv, lifted.cpu.nzcv);
    }
    field("fpcr", reference.cpu.fpcr, lifted.cpu.fpcr);
    // The fast path's IEEE flags are best effort.
    const std::uint32_t flags = fast ? ~std::uint32_t{0x9F} : ~std::uint32_t{0};
    field("fpsr", reference.cpu.fpsr & flags, lifted.cpu.fpsr & flags);
    for (unsigned i = 0; i < 32; ++i) {
        if (std::memcmp(reference.cpu.v[i], lifted.cpu.v[i], 16) != 0) {
            out += std::format("v{} differs\n", i);
        }
    }
    field("trap", reference.trap, lifted.trap);
    if (reference.trap != 0) {
        field("pc", reference.cpu.pc, lifted.cpu.pc);
    }
    field("hooks", reference.counts.hooks, lifted.counts.hooks);
    field("takeovers", reference.counts.takeovers, lifted.counts.takeovers);
    field("supervisor calls", reference.counts.supervisor_calls, lifted.counts.supervisor_calls);
    return out;
}

// Runs `entry` from x0 lifted (strict and fast, phase 1 and 2) and in the interpreter; returns the
// fast run of phase 2, which games use.
Outcome Compare(std::uint64_t entry, std::uint64_t x0) {
    const Outcome reference = Reference(entry, x0);
    Outcome fast;
    for (const bool locals : {false, true}) {
        for (const bool is_fast : {false, true}) {
            const Variant variant{.fast = is_fast, .locals = locals};
            const Outcome lifted = Lifted(variant, entry, x0);
            EXPECT_EQ(Differences(reference, lifted, variant), "")
                << std::format("entry {:#x}, x0 {}, {}, {}", entry, x0, is_fast ? "fast" : "strict",
                               locals ? "registers in locals" : "strict_state");
            if (is_fast && locals) {
                fast = lifted;
            }
        }
    }
    return fast;
}

class EmitEndToEndTest : public testing::Test {
   protected:
    void SetUp() override { ASSERT_TRUE(memory_.Mapped()) << "cannot map the program at its address"; }
    ProgramMemory memory_;
};

// main calls, tail-calls and returns every way the emitter writes: BL, a jump table, RET to an
// address that is no function (dispatch to the interpreter), the takeover, the hook, MSR FPCR in
// the middle of a block, SVC, code after a BL at the end of its FDE (dispatch to the next function)
// and a musttail tail call.
TEST_F(EmitEndToEndTest, RunsMainAsTheInterpreterDoes) {
    for (const std::uint64_t x0 : {0u, 1u, 2u, 3u, 5u}) {
        const Outcome run = Compare(biwa::test::kMain, x0);
        EXPECT_EQ(run.counts.hooks, 1u);
        EXPECT_EQ(run.counts.takeovers, 1u);
        EXPECT_GE(run.counts.interpreted, 1u);  // jumper's RET to a label
        EXPECT_GE(run.counts.dispatched, 1u);   // out_of_range on to after
    }
}

// The jump table's switch; an entry changed after the analysis goes to its default: dispatch.
TEST_F(EmitEndToEndTest, SwitchesOverAJumpTable) {
    for (const std::uint64_t x0 : {0u, 1u, 2u, 3u, 4u, 9u}) {
        EXPECT_EQ(Compare(biwa::test::kTable, x0).counts.interpreted, 0u);
    }
    std::uint8_t& entry = *memory_.At(biwa::test::kTableBytes + 2);
    entry = 8;  // 0x224 + 8 * 4: the code for indices above 3, no target of the table
    const Outcome run = Compare(biwa::test::kTable, 2);
    EXPECT_EQ(run.cpu.x[0], 0u);
    EXPECT_EQ(run.counts.interpreted, 1u);
    entry = 4;
}

// A table bounded by the index's AND alone: every value of w0 & 3 runs lifted, as on the
// interpreter.
TEST_F(EmitEndToEndTest, SwitchesOverATableBoundedByAMask) {
    for (const std::uint64_t x0 : {0u, 1u, 2u, 3u, 4u, 7u, 0xFFFFFFFEu}) {
        const Outcome run = Compare(biwa::test::kMaskedTable, x0);
        EXPECT_EQ(run.cpu.x[0], 1 + (x0 & 3));
        EXPECT_EQ(run.counts.interpreted, 0u);
    }
}

// An entry from coverage inside other code, which branches back to the code before it: lifted,
// it runs from itself, as the interpreter does.
TEST_F(EmitEndToEndTest, RunsAnEntryInsideOtherCodeFromItself) {
    for (const std::uint64_t x0 : {0u, 5u}) {
        const Outcome run = Compare(biwa::test::kFromCoverage, x0);
        EXPECT_EQ(run.cpu.x[0], x0 + 12);
        EXPECT_EQ(run.counts.interpreted, 0u);
    }
}

// A tail call to a takeover, imports through PLT stubs (resolved: a tail call; not, or bound to
// something the slot does not hold: dispatch through the GOT slot), BLR.
TEST_F(EmitEndToEndTest, CallsTakeoversImportsAndPointers) {
    EXPECT_EQ(Compare(biwa::test::kTailTaken, 5).counts.takeovers, 1u);
    const Outcome imports = Compare(biwa::test::kCallsImports, 3);
    EXPECT_EQ(imports.cpu.x[0], 15u);  // 3 * 3, + 3, + 3
    EXPECT_EQ(imports.counts.dispatched, 2u);
    const Outcome indirect = Compare(biwa::test::kCallsIndirect, 4);
    EXPECT_EQ(indirect.cpu.x[0], 16u);
    EXPECT_EQ(indirect.counts.dispatched, 1u);
}

// BRK and a word that is no instruction stop with pc at them.
TEST_F(EmitEndToEndTest, TrapsAtTheInstruction) {
    const Outcome breaks = Compare(biwa::test::kBreaks, 1);
    EXPECT_EQ(breaks.trap, unsigned{BIWA_TRAP_BREAKPOINT});
    EXPECT_EQ(breaks.cpu.pc, kProgramBase + biwa::test::kBreaks + 4);
    const Outcome undefined = Compare(biwa::test::kUndefined, 1);
    EXPECT_EQ(undefined.trap, unsigned{BIWA_TRAP_UNDEFINED});
    EXPECT_EQ(undefined.cpu.x[0], 2u);
}

// MSR FPCR in the middle of a block takes effect for the FDIV after it, in both models: 1 / 3
// rounded upwards, which differs from round to nearest.
TEST_F(EmitEndToEndTest, ChangesTheRoundingModeMidBlock) {
    const Outcome run = Compare(biwa::test::kFpcr, 1);
    volatile double one = 1;
    std::fesetround(FE_UPWARD);
    const double upwards = one / 3;
    std::fesetround(FE_TONEAREST);
    const double nearest = one / 3;
    EXPECT_EQ(run.cpu.x[0], std::bit_cast<std::uint64_t>(upwards));
    EXPECT_NE(run.cpu.x[0], std::bit_cast<std::uint64_t>(nearest));
    EXPECT_EQ(run.cpu.fpcr, 0u);
}

// Values kept in locals across calls in a loop: x19 and x20 live through each BL, written back
// before it and read again after it, the stack frame saved and restored through guest memory.
TEST_F(EmitEndToEndTest, KeepsRegistersAcrossCallsInALoop) {
    for (const std::uint64_t x0 : {0u, 1u, 4u, 10u}) {
        const Outcome run = Compare(biwa::test::kSumOfSquares, x0);
        EXPECT_EQ(run.cpu.x[0], x0 * (x0 + 1) * (2 * x0 + 1) / 6);
        EXPECT_EQ(run.cpu.sp, kProgramBase + biwa::test::kProgramSize);
    }
}

// Flags set before a BR to code with no function: written back for the interpreter, which reads
// them.
TEST_F(EmitEndToEndTest, WritesTheFlagsBackForDispatch) {
    for (const std::uint64_t x0 : {4u, 5u}) {
        const Outcome run = Compare(biwa::test::kFlagsAcrossBr, x0);
        EXPECT_EQ(run.cpu.x[0], x0 == 5 ? 1u : 0u);
        EXPECT_EQ(run.counts.interpreted, 1u);
    }
}

}  // namespace
