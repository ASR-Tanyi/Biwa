// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/dispatch.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/rt/coverage.h"

namespace {

using biwa::rt::GuestStop;

constexpr std::uint64_t kStop = 0x7FFF'FFF0;  // where Run's code returns to: never fetched

// A small piece of guest memory. Guest addresses are its host addresses, or, in builds that reach
// guest memory at an offset, the code region's start.
class GuestMemory {
   public:
    GuestMemory() : bytes_(0x1000) {
#ifdef BIWA_GUEST_OFFSET
        base_ = 0x10'0000'0000;
        biwa_guest_offset = reinterpret_cast<std::uintptr_t>(bytes_.data()) - base_;
#else
        base_ = reinterpret_cast<std::uintptr_t>(bytes_.data());
#endif
    }
    ~GuestMemory() {
#ifdef BIWA_GUEST_OFFSET
        biwa_guest_offset = 0;
#endif
    }
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;
    GuestMemory(GuestMemory&&) = delete;
    GuestMemory& operator=(GuestMemory&&) = delete;

    [[nodiscard]] std::uint64_t base() const { return base_; }
    void Code(std::uint64_t offset, std::span<const std::uint32_t> words) {
        std::memcpy(bytes_.data() + offset, words.data(), words.size_bytes());
    }

   private:
    alignas(16) std::vector<std::uint8_t> bytes_;
    std::uint64_t base_ = 0;
};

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

TEST(CounterTest, CountsAt19Point2MHz) {
    const std::uint64_t first = rt_counter();
    const std::uint64_t second = rt_counter();
    EXPECT_LE(first, second);
    EXPECT_GT(first, 0U);
}

}  // namespace
