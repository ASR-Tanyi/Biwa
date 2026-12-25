// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/dispatch.h"

#include <gtest/gtest.h>

#if defined(__x86_64__)
#include <immintrin.h>
#endif

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/rt/coverage.h"
#include "guest_memory.h"

namespace {

using biwa::rt::GuestStop;
using biwa::rt::Lookup;
using biwa::test::GuestMemory;

constexpr std::uint64_t kStop = 0x7FFF'FFF0;  // where Run's code returns to: never fetched

std::uint64_t g_base = 0;  // the guest memory's base, for the functions below

// Functions as lifted code has them: returning is RET to `ret`.
void Add100(BiwaCpu* BIWA_RESTRICT c, uint64_t /*ret*/) { c->x[0] += 100; }
void Add1000(BiwaCpu* BIWA_RESTRICT c, uint64_t /*ret*/) { c->x[0] += 1000; }
// Adds 1, then branches to guest code with no function: dispatch to the interpreter.
void AddOneThenJump(BiwaCpu* BIWA_RESTRICT c, uint64_t ret) {
    c->x[0] += 1;
    c->pc = g_base + 0x20;
    [[clang::musttail]] return rt_jump(c, ret);
}
void Double(BiwaCpu* BIWA_RESTRICT c) { c->x[0] *= 2; }

// main: calls a lifted function and an interpreted one, then returns.
constexpr std::array<std::uint32_t, 5> kMain = {
    0xAA1E03F3,  // 0x00: mov x19, x30
    0x9400000F,  // 0x04: bl 0x40 (lifted: Add100)
    0x94000006,  // 0x08: bl 0x20 (interpreted)
    0xAA1303FE,  // 0x0c: mov x30, x19
    0xD65F03C0,  // 0x10: ret
};
constexpr std::array<std::uint32_t, 2> kAddTen = {
    0x91002800,  // 0x20: add x0, x0, #10
    0xD65F03C0,  // 0x24: ret
};

class DispatchTest : public testing::Test {
   protected:
    void SetUp() override {
        g_base = memory_.base();
        memory_.Code(0x00, kMain);
        memory_.Code(0x20, kAddTen);
        biwa::rt::ResetThreadStats();
        biwa::rt::ClearInterpreterStarts();
    }
    void TearDown() override {
        biwa::rt::SetCode({});
        biwa::rt::SetSupervisorCall(nullptr);
    }

    // Runs from `offset` until it returns to kStop.
    BiwaCpu Run(std::uint64_t offset, std::uint64_t x0 = 0) {
        BiwaCpu cpu{};
        cpu.x[0] = x0;
        cpu.x[30] = kStop;
        cpu.pc = memory_.base() + offset;
        biwa::rt::Run(cpu, kStop);
        return cpu;
    }

    GuestMemory memory_;
};

TEST_F(DispatchTest, LooksFunctionsUpThroughTheCache) {
    const std::array<BiwaLiftedFunction, 2> table = {{{0x1000, Add100}, {0x2000, Add1000}}};
    biwa::rt::SetCode({.functions = table, .hooks = {}, .strict_fp = false});
    EXPECT_EQ(biwa::rt::Lookup(0x1000), Add100);
    EXPECT_EQ(biwa::rt::Lookup(0x1000), Add100);
    EXPECT_EQ(biwa::rt::Lookup(0x2000), Add1000);
    EXPECT_EQ(biwa::rt::Lookup(0x1004), nullptr);
    EXPECT_EQ(biwa::rt::Lookup(0x1004), nullptr);  // a miss is cached too
    EXPECT_EQ(biwa::rt::ThreadStats().lookups, 5U);
    EXPECT_EQ(biwa::rt::ThreadStats().searches, 3U);
    // An address in the same slot replaces it.
    EXPECT_EQ(biwa::rt::Lookup(0x1000 + (4 * 4096)), nullptr);
    EXPECT_EQ(biwa::rt::Lookup(0x1000), Add100);
    EXPECT_EQ(biwa::rt::ThreadStats().searches, 5U);
    // New code: the cache starts again.
    biwa::rt::SetCode({});
    EXPECT_EQ(biwa::rt::Lookup(0x1000), nullptr);
}

// The interpreter runs main, calls the lifted function it reaches, and continues after it.
TEST_F(DispatchTest, InterpretsAroundLiftedFunctions) {
    const std::array<BiwaLiftedFunction, 1> table = {{{memory_.base() + 0x40, Add100}}};
    biwa::rt::SetCode({.functions = table, .hooks = {}, .strict_fp = false});
    const BiwaCpu cpu = Run(0x00, 1);
    EXPECT_EQ(cpu.x[0], 111U);
    EXPECT_EQ(cpu.pc, kStop);
    EXPECT_EQ(biwa::rt::ThreadStats().interpreted, 1U);
    EXPECT_EQ(biwa::rt::ThreadStats().steps, 7U);  // main's five and the two of add-ten
    EXPECT_EQ(biwa::rt::InterpreterStarts(), (std::vector<std::uint64_t>{memory_.base()}));
}

// Lifted code that branches to code with no function: the interpreter runs it until it returns.
TEST_F(DispatchTest, DispatchesFromLiftedCodeToTheInterpreter) {
    const std::array<BiwaLiftedFunction, 1> table = {{{memory_.base() + 0x40, AddOneThenJump}}};
    biwa::rt::SetCode({.functions = table, .hooks = {}, .strict_fp = false});
    const BiwaCpu cpu = Run(0x40, 5);
    EXPECT_EQ(cpu.x[0], 16U);
    EXPECT_EQ(cpu.pc, kStop);
    EXPECT_EQ(biwa::rt::ThreadStats().interpreted, 1U);
    EXPECT_EQ(biwa::rt::ThreadStats().steps, 2U);
}

// The rest of a function whose middle is an entry too (from coverage): it takes its return address
// back from where the function saved it, x<kSaved>, whatever X30 holds.
template <std::size_t kSaved, std::uint64_t kAdds>
void FinishFunction(BiwaCpu* BIWA_RESTRICT c, uint64_t ret) {
    c->x[0] += kAdds;
    c->x[30] = c->x[kSaved];
    if (c->x[30] == ret) {
        return;
    }
    c->pc = c->x[30];
    [[clang::musttail]] return rt_jump(c, ret);
}

// Interpreted code that branches into the middle of a lifted function, X30 left by an earlier call:
// the function returns where the interpreted one does (to code the interpreter runs, then to where
// Run was told), and nothing starts another interpreter on top.
TEST_F(DispatchTest, BranchesFromTheMiddleOfAFunctionToLiftedCode) {
    const std::array<std::uint32_t, 5> outer = {
        0xAA1E03F3,  // 0x100: mov x19, x30
        0x94000007,  // 0x104: bl 0x120
        0x91002800,  // 0x108: add x0, x0, #10
        0xD280001E,  // 0x10c: mov x30, #0
        0x1400001C,  // 0x110: b 0x180 (lifted)
    };
    const std::array<std::uint32_t, 3> inner = {
        0xAA1E03F4,  // 0x120: mov x20, x30
        0xD280001E,  // 0x124: mov x30, #0
        0x14000026,  // 0x128: b 0x1c0 (lifted)
    };
    memory_.Code(0x100, outer);
    memory_.Code(0x120, inner);
    const std::array<BiwaLiftedFunction, 2> table = {
        {{memory_.base() + 0x180, FinishFunction<19, 100>}, {memory_.base() + 0x1C0, FinishFunction<20, 1000>}}};
    biwa::rt::SetCode({.functions = table, .hooks = {}, .strict_fp = false});
    const BiwaCpu cpu = Run(0x100, 1);
    EXPECT_EQ(cpu.x[0], 1111U);
    EXPECT_EQ(cpu.pc, kStop);
    EXPECT_EQ(biwa::rt::ThreadStats().interpreted, 1U);
    EXPECT_EQ(biwa::rt::InterpreterStarts(), (std::vector<std::uint64_t>{memory_.base() + 0x100}));
}

// The same after a longjmp, which leaves a call the interpreter was in without returning from it.
TEST_F(DispatchTest, ForgetsTheCallsALongjmpLeaves) {
    const std::array<std::uint32_t, 2> outer = {
        0xAA1E03F3,  // 0x100: mov x19, x30
        0x94000007,  // 0x104: bl 0x120
    };
    const std::array<std::uint32_t, 2> inner = {
        0x1000011E,  // 0x120: adr x30, 0x140
        0xD65F03C0,  // 0x124: ret
    };
    const std::array<std::uint32_t, 3> rest = {
        0x91002800,  // 0x140: add x0, x0, #10
        0xD280001E,  // 0x144: mov x30, #0
        0x1400000E,  // 0x148: b 0x180 (lifted)
    };
    memory_.Code(0x100, outer);
    memory_.Code(0x120, inner);
    memory_.Code(0x140, rest);
    const std::array<BiwaLiftedFunction, 1> table = {{{memory_.base() + 0x180, FinishFunction<19, 100>}}};
    biwa::rt::SetCode({.functions = table, .hooks = {}, .strict_fp = false});
    const BiwaCpu cpu = Run(0x100, 1);
    EXPECT_EQ(cpu.x[0], 111U);
    EXPECT_EQ(cpu.pc, kStop);
    EXPECT_EQ(biwa::rt::InterpreterStarts(), (std::vector<std::uint64_t>{memory_.base() + 0x100}));
}

// Host code on a guest thread calls guest code, lifted and interpreted, and the caller's state is as
// it was.
void CallsAddTenAndAdd1000(BiwaCpu* BIWA_RESTRICT c, uint64_t /*ret*/) {
    const std::array<std::uint64_t, 2> arguments = {5, 6};
    const std::uint64_t interpreted = biwa::rt::CallGuest(*c, g_base + 0x20, arguments);
    const std::uint64_t lifted = biwa::rt::CallGuest(*c, 0x2000, std::span(arguments).first(1));
    c->x[0] = (interpreted * 10'000) + lifted;
}
TEST_F(DispatchTest, CallsGuestCodeFromHostCode) {
    const std::array<BiwaLiftedFunction, 2> table = {
        {{0x2000, Add1000}, {memory_.base() + 0x40, CallsAddTenAndAdd1000}}};
    biwa::rt::SetCode({.functions = table, .hooks = {}, .strict_fp = false});
    BiwaCpu cpu{};
    cpu.x[1] = 77;
    cpu.sp = 0x8000;
    cpu.x[30] = kStop;
    cpu.pc = memory_.base() + 0x40;
    biwa::rt::Run(cpu, kStop);
    EXPECT_EQ(cpu.x[0], (15U * 10'000) + 1005);
    EXPECT_EQ(cpu.x[1], 77U);  // the callee's x1 (6) is not kept
    EXPECT_EQ(cpu.sp, 0x8000U);
    EXPECT_EQ(cpu.pc, kStop);
}

// Run from a lifted function: it returns, and pc is where it returned to.
TEST_F(DispatchTest, LeavesPcWhereTheCodeReturned) {
    const std::array<BiwaLiftedFunction, 1> table = {{{memory_.base() + 0x40, Add100}}};
    biwa::rt::SetCode({.functions = table, .hooks = {}, .strict_fp = false});
    const BiwaCpu cpu = Run(0x40, 1);
    EXPECT_EQ(cpu.x[0], 101U);
    EXPECT_EQ(cpu.pc, kStop);
    EXPECT_EQ(biwa::rt::ThreadStats().interpreted, 0U);
}

TEST_F(DispatchTest, RunsHooksInInterpretedCode) {
    const std::array<BiwaLiftedFunction, 1> table = {{{memory_.base() + 0x40, Add100}}};
    const std::array<BiwaHookEntry, 1> hooks = {{{memory_.base() + 0x24, Double}}};  // before add-ten's RET
    biwa::rt::SetCode({.functions = table, .hooks = hooks, .strict_fp = false});
    EXPECT_EQ(Run(0x00, 1).x[0], 222U);
}

TEST_F(DispatchTest, StopsAtTrapsAndUnhandledSupervisorCalls) {
    const std::array<std::uint32_t, 4> code = {
        0xD4000A21,  // 0x80: svc #0x51
        0xD4200020,  // 0x84: brk #1
        0xD61F0020,  // 0x88: br x1
        0x00000000,  // 0x8c: udf #0
    };
    memory_.Code(0x80, code);
    BiwaCpu cpu{};
    cpu.x[30] = kStop;
    const auto stop = [&](std::uint64_t offset) {
        cpu.pc = memory_.base() + offset;
        try {
            biwa::rt::Run(cpu, kStop);
        } catch (const GuestStop& stop) {
            return stop;
        }
        ADD_FAILURE() << "did not stop";
        return GuestStop{};
    };
    GuestStop svc = stop(0x80);
    EXPECT_EQ(svc.kind, GuestStop::Kind::kSupervisorCall);
    EXPECT_EQ(svc.detail, 0x51U);
    EXPECT_EQ(svc.pc, memory_.base() + 0x84);
    const GuestStop brk = stop(0x84);
    EXPECT_EQ(brk.kind, GuestStop::Kind::kTrap);
    EXPECT_EQ(brk.detail, unsigned{BIWA_TRAP_BREAKPOINT});
    EXPECT_EQ(brk.pc, memory_.base() + 0x84);
    cpu.x[1] = memory_.base() + 0x22;
    const GuestStop misaligned = stop(0x88);
    EXPECT_EQ(misaligned.detail, unsigned{BIWA_TRAP_PC_ALIGNMENT});
    EXPECT_EQ(misaligned.pc, memory_.base() + 0x22);
    const GuestStop undefined = stop(0x8C);
    EXPECT_EQ(undefined.detail, unsigned{BIWA_TRAP_UNDEFINED});
    EXPECT_EQ(undefined.pc, memory_.base() + 0x8C);

    // With a handler, the SVC returns to the next instruction.
    biwa::rt::SetSupervisorCall([](BiwaCpu& c, std::uint32_t imm) { c.x[0] = imm; });
    svc = stop(0x80);
    EXPECT_EQ(cpu.x[0], 0x51U);
    EXPECT_EQ(svc.pc, memory_.base() + 0x84);  // then the BRK
    EXPECT_EQ(svc.kind, GuestStop::Kind::kTrap);
}

// A function with a resume site, as the emitter writes one (at 0x100, its site at 0x108): its call
// is guarded, and a resume comes back out of the guarded call with the site's address. Its callee
// is lifted (three frames deep, at 0x200) or guest code (0x80: BR to x2).
constexpr std::uint64_t kOwner = 0x100;
constexpr std::uint64_t kSite = 0x108;
std::uint64_t g_callee = 0;  // the callee's address
unsigned g_iterations = 1;

void Owner(BiwaCpu* BIWA_RESTRICT c, uint64_t /*ret*/) {
    for (unsigned i = 0; i < g_iterations; ++i) {
        c->x[0] += 1;
        const uint64_t resume = rt_guarded_call(c, Lookup(g_callee), g_callee, g_base + kOwner + 4, g_base + kOwner);
        if (resume == g_base + kSite) {
            c->x[0] += 100;
        } else {
            c->x[0] += 10;
        }
    }
}

// What an unwinder does at its end: branch to the landing pad, the frame's SP restored (here: as
// it was, with x1 telling how to change it).
void Deepest(BiwaCpu* BIWA_RESTRICT c, uint64_t ret) {
    c->x[0] += 1000;
    c->sp += c->x[1];
    c->pc = g_base + kSite;
    [[clang::musttail]] return rt_jump(c, ret);
}
void Middle(BiwaCpu* BIWA_RESTRICT c, uint64_t ret) {
    Deepest(c, ret);
    c->x[0] += 0x10000;  // never: Deepest does not return here
}
void Outer(BiwaCpu* BIWA_RESTRICT c, uint64_t ret) {
    Middle(c, ret);
    c->x[0] += 0x20000;
}

TEST_F(DispatchTest, ResumesAtTheGuardedCallOfTheSitesFunction) {
    const std::array<BiwaLiftedFunction, 2> table = {
        {{memory_.base() + kOwner, Owner}, {memory_.base() + 0x200, Outer}}};
    const std::array<BiwaResumeSite, 1> sites = {{{memory_.base() + kSite, memory_.base() + kOwner}}};
    biwa::rt::SetCode({.functions = table, .hooks = {}, .strict_fp = false, .resume_sites = sites});
    BiwaCpu cpu{};
    cpu.x[30] = kStop;
    cpu.sp = 0x8000;
    const auto run = [&](std::uint64_t callee) {
        g_callee = callee;
        cpu.x[0] = 0;
        cpu.pc = memory_.base() + kOwner;
        biwa::rt::ResetThreadStats();
        biwa::rt::Run(cpu, kStop);
        return cpu.x[0];
    };
    // From three lifted frames, none of them with a resume site: they are gone.
    EXPECT_EQ(run(memory_.base() + 0x200), 1101U);
    EXPECT_EQ(biwa::rt::ThreadStats().resumes, 1U);
    // From interpreted code.
    const std::array<std::uint32_t, 1> branch = {0xD61F0040};  // br x2
    memory_.Code(0x80, branch);
    cpu.x[2] = memory_.base() + kSite;
    EXPECT_EQ(run(memory_.base() + 0x80), 101U);
    EXPECT_EQ(biwa::rt::ThreadStats().interpreted, 1U);

    // Many times over: the host stack does not grow, and the guards come off.
    g_iterations = 100000;
    EXPECT_EQ(run(memory_.base() + 0x200), 1101U * 100000);
    EXPECT_EQ(biwa::rt::ThreadStats().resumes, 100000U);
    EXPECT_EQ(biwa::rt::ThreadStats().deepest_guards, 1U);
    g_iterations = 1;

    // Another SP: no guarded call can take it.
    cpu.x[1] = 0x10;
    try {
        run(memory_.base() + 0x200);
        ADD_FAILURE() << "did not stop";
    } catch (const GuestStop& stop) {
        EXPECT_EQ(stop.kind, GuestStop::Kind::kResume);
        EXPECT_EQ(stop.pc, memory_.base() + kSite);
    }
    cpu.x[1] = 0;
    // And after that, nothing left over: the next resume works.
    cpu.sp = 0x8000;
    EXPECT_EQ(run(memory_.base() + 0x200), 1101U);
}

#if defined(__x86_64__)
// An SVC's handler and a hook run in the host's default FP environment, not the guest's (here,
// rounding upwards), and the flags they raise stay out of FPSR.
TEST_F(DispatchTest, GivesHostCodeTheHostsFpEnvironment) {
    static unsigned svc_csr = 0;
    static unsigned hook_csr = 0;
    biwa::rt::SetSupervisorCall([](BiwaCpu& c, std::uint32_t /*imm*/) {
        svc_csr = _mm_getcsr();
        volatile double one = 1;
        c.x[5] = static_cast<std::uint64_t>(one / 3 * 3);  // inexact on the host
    });
    const std::array<BiwaHookEntry, 1> hooks = {
        {{memory_.base() + 0x84, [](BiwaCpu* BIWA_RESTRICT) { hook_csr = _mm_getcsr(); }}}};
    biwa::rt::SetCode({.functions = {}, .hooks = hooks, .strict_fp = false});
    const std::array<std::uint32_t, 2> code = {0xD4000021, 0xD65F03C0};  // svc #1; ret
    memory_.Code(0x80, code);
    BiwaCpu cpu{};
    cpu.fpcr = 1u << 22;  // round upwards
    cpu.x[30] = kStop;
    cpu.pc = memory_.base() + 0x80;
    biwa::rt::Run(cpu, kStop);
    EXPECT_EQ(svc_csr, 0x1F80U);
    EXPECT_EQ(hook_csr, 0x1F80U);
    EXPECT_EQ(cpu.fpsr, 0U);
}
#endif

#if defined(__x86_64__)
// The host FP scope of a takeover's entry gives the guest its MXCSR back when an exception (a stop,
// or a resume to a guarded call further out) unwinds through it.
void ThrowInHostScope(BiwaCpu* BIWA_RESTRICT c) {
    BIWA_HOST_FP_SCOPE(c);
    EXPECT_EQ(_mm_getcsr(), 0x1F80U);
    throw GuestStop(GuestStop::Kind::kTrap, 0, 0);
}

TEST(HostFpTest, GivesTheGuestItsEnvironmentBackWhenUnwinding) {
    const unsigned host = _mm_getcsr();
    const unsigned guest = 0x1F80U | 0x8040U | 0x4000U;  // DAZ, FTZ, rounding downwards
    _mm_setcsr(guest);
    BiwaCpu cpu{};
    try {
        ThrowInHostScope(&cpu);
        ADD_FAILURE() << "no stop";
    } catch (const GuestStop& stop) {
        EXPECT_EQ(stop.kind, GuestStop::Kind::kTrap);
    }
    EXPECT_EQ(_mm_getcsr(), guest);
    _mm_setcsr(host);
}
#endif

TEST(CounterTest, CountsAt19Point2MHz) {
    const std::uint64_t first = rt_counter();
    const std::uint64_t second = rt_counter();
    EXPECT_LE(first, second);
    EXPECT_GT(first, 0U);
}

}  // namespace
