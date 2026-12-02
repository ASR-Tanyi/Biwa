// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/a64/interpreter.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <thread>
#include <vector>

#include "biwa/a64/a64_sem.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

extern "C" int biwa_test_sem_in_c(void);

namespace {

using biwa::a64::RunResult;
using biwa::a64::Step;
using biwa::a64::StepResult;
using biwa::a64::StopReason;

BiwaCpu Cpu() {
    BiwaCpu cpu{};
    cpu.pc = 0x1000;
    cpu.x[1] = 0x123456789ABCDEF0;
    cpu.x[2] = 0x0F0F0F0F0F0F0F0F;
    return cpu;
}

TEST(A64InterpreterTest, RunsDataProcessingImmediate) {
    BiwaCpu cpu = Cpu();
    ASSERT_EQ(Step(cpu, 0x92401C20), StepResult::kOk);  // and x0, x1, #0xff
    EXPECT_EQ(cpu.x[0], 0xF0u);
    EXPECT_EQ(cpu.pc, 0x1004u);
    ASSERT_EQ(Step(cpu, 0xD2824680), StepResult::kOk);  // movz x0, #0x1234
    ASSERT_EQ(Step(cpu, 0xF2A00020), StepResult::kOk);  // movk x0, #1, lsl #16
    EXPECT_EQ(cpu.x[0], 0x11234u);
    ASSERT_EQ(Step(cpu, 0xD3441C20), StepResult::kOk);  // ubfx x0, x1, #4, #4
    EXPECT_EQ(cpu.x[0], 0xFu);
    ASSERT_EQ(Step(cpu, 0x93C10840), StepResult::kOk);  // extr x0, x2, x1, #2
    EXPECT_EQ(cpu.x[0], (cpu.x[1] >> 2) | (cpu.x[2] << 62));
    cpu.x[1] = ~std::uint64_t{0};
    ASSERT_EQ(Step(cpu, 0xB1000420), StepResult::kOk);  // adds x0, x1, #1
    EXPECT_EQ(cpu.x[0], 0u);
    EXPECT_EQ(cpu.nzcv, SEM_FLAG_Z | SEM_FLAG_C);
    ASSERT_EQ(Step(cpu, 0x10000080), StepResult::kOk);  // adr x0, .+16 (at 0x1018)
    EXPECT_EQ(cpu.x[0], 0x1028u);
}

TEST(A64InterpreterTest, RunsDataProcessingRegister) {
    BiwaCpu cpu = Cpu();
    cpu.sp = 0x8000;
    cpu.x[4] = 0x80000000;
    cpu.x[5] = 0xFFFFFFFF;
    cpu.x[6] = 0xFFFFFFFF;
    cpu.x[7] = 'a';
    cpu.x[0] = 1;
    ASSERT_EQ(Step(cpu, 0x9AC30820), StepResult::kOk);  // udiv x0, x1, x3 (x3 is 0)
    EXPECT_EQ(cpu.x[0], 0u);
    ASSERT_EQ(Step(cpu, 0x1AC50C80), StepResult::kOk);  // sdiv w0, w4, w5 (INT32_MIN / -1)
    EXPECT_EQ(cpu.x[0], 0x80000000u);
    ASSERT_EQ(Step(cpu, 0x1AC740C0), StepResult::kOk);              // crc32b w0, w6, w7
    EXPECT_EQ(~static_cast<std::uint32_t>(cpu.x[0]), 0xE8B7BE43u);  // CRC-32 of "a"
    ASSERT_EQ(Step(cpu, 0x1AC750C0), StepResult::kOk);              // crc32cb w0, w6, w7
    EXPECT_EQ(~static_cast<std::uint32_t>(cpu.x[0]), 0xC1D04330u);  // CRC-32C of "a"
    ASSERT_EQ(Step(cpu, 0xAB021020), StepResult::kOk);              // adds x0, x1, x2, lsl #4
    EXPECT_EQ(cpu.x[0], 0x032547698BADCFE0u);
    EXPECT_EQ(cpu.nzcv, SEM_FLAG_C);
    ASSERT_EQ(Step(cpu, 0x8B214BE0), StepResult::kOk);  // add x0, sp, w1, uxtw #2
    EXPECT_EQ(cpu.x[0], 0x26AF3FBC0u);
    ASSERT_EQ(Step(cpu, 0xFA431825), StepResult::kOk);  // ccmp x1, #3, #0b0101, ne (C only: ne holds)
    EXPECT_EQ(cpu.nzcv, SEM_FLAG_C);                    // x1 - 3: positive, no borrow
    cpu.nzcv = SEM_FLAG_Z;
    ASSERT_EQ(Step(cpu, 0xFA431825), StepResult::kOk);  // ccmp x1, #3, #0b0101, ne (ne fails)
    EXPECT_EQ(cpu.nzcv, SEM_FLAG_Z | SEM_FLAG_V);
    ASSERT_EQ(Step(cpu, 0x9A9F17E0), StepResult::kOk);  // cset x0, eq
    EXPECT_EQ(cpu.x[0], 1u);
    ASSERT_EQ(Step(cpu, 0x5AC017E0), StepResult::kOk);  // cls w0, wzr
    EXPECT_EQ(cpu.x[0], 31u);
    ASSERT_EQ(Step(cpu, 0xDAC013E0), StepResult::kOk);  // clz x0, xzr
    EXPECT_EQ(cpu.x[0], 64u);
    ASSERT_EQ(Step(cpu, 0xDAC00C20), StepResult::kOk);  // rev x0, x1
    EXPECT_EQ(cpu.x[0], 0xF0DEBC9A78563412u);
    ASSERT_EQ(Step(cpu, 0x1AC22C20), StepResult::kOk);  // ror w0, w1, w2 (by 15)
    EXPECT_EQ(cpu.x[0], 0xBDE13579u);
    ASSERT_EQ(Step(cpu, 0x9BC27C20), StepResult::kOk);  // umulh x0, x1, x2
    EXPECT_EQ(cpu.x[0], 0x0112233445566777u);
    ASSERT_EQ(Step(cpu, 0x9B020C20), StepResult::kOk);  // madd x0, x1, x2, x3
    EXPECT_EQ(cpu.x[0], 0x8675645342312010u);
}

TEST(A64InterpreterTest, RunsLoadsAndStores) {
    // Guest addresses are host addresses: point the base register into a local buffer.
    alignas(16) std::array<std::uint8_t, 256> memory{};
    const auto at = [&](std::size_t offset) { return reinterpret_cast<std::uintptr_t>(&memory[offset]); };
    BiwaCpu cpu = Cpu();
    cpu.x[10] = at(64);
    ASSERT_EQ(Step(cpu, 0xF9000541), StepResult::kOk);  // str x1, [x10, #8]
    std::uint64_t stored = 0;
    std::memcpy(&stored, &memory[72], 8);
    EXPECT_EQ(stored, cpu.x[1]);
    ASSERT_EQ(Step(cpu, 0xB9400940), StepResult::kOk);  // ldr w0, [x10, #8]
    EXPECT_EQ(cpu.x[0], 0x9ABCDEF0u);
    ASSERT_EQ(Step(cpu, 0x39802140), StepResult::kOk);  // ldrsb x0, [x10, #8]
    EXPECT_EQ(cpu.x[0], 0xFFFFFFFFFFFFFFF0u);
    ASSERT_EQ(Step(cpu, 0x79C01140), StepResult::kOk);  // ldrsh w0, [x10, #8]
    EXPECT_EQ(cpu.x[0], 0xFFFFDEF0u);
    ASSERT_EQ(Step(cpu, 0xA9BF0941), StepResult::kOk);  // stp x1, x2, [x10, #-16]!
    EXPECT_EQ(cpu.x[10], at(48));
    ASSERT_EQ(Step(cpu, 0xA8C11143), StepResult::kOk);  // ldp x3, x4, [x10], #16
    EXPECT_EQ(cpu.x[3], cpu.x[1]);
    EXPECT_EQ(cpu.x[4], cpu.x[2]);
    EXPECT_EQ(cpu.x[10], at(64));
    ASSERT_EQ(Step(cpu, 0x697E0D40), StepResult::kOk);  // ldpsw x0, x3, [x10, #-16]
    EXPECT_EQ(cpu.x[0], 0xFFFFFFFF9ABCDEF0u);
    EXPECT_EQ(cpu.x[3], 0x12345678u);
    for (std::uint8_t i = 0; i < 16; ++i) {
        cpu.v[5][i] = static_cast<std::uint8_t>(0xA0 + i);
        cpu.v[6][i] = 0xFF;
    }
    cpu.x[11] = 2;
    ASSERT_EQ(Step(cpu, 0x3CAB7945), StepResult::kOk);  // str q5, [x10, x11, lsl #4]
    EXPECT_EQ(std::memcmp(&memory[96], cpu.v[5], 16), 0);
    cpu.x[11] = 4;
    ASSERT_EQ(Step(cpu, 0xFC6B7946), StepResult::kOk);  // ldr d6, [x10, x11, lsl #3]
    EXPECT_EQ(std::memcmp(cpu.v[6], cpu.v[5], 8), 0);
    EXPECT_EQ(cpu.v[6][8], 0);  // the rest of the register is cleared
    EXPECT_EQ(cpu.v[6][15], 0);
    ASSERT_EQ(Step(cpu, 0xB85FF140), StepResult::kOk);  // ldur w0, [x10, #-1] (unaligned)
    EXPECT_EQ(cpu.x[0], 0x0Fu);                         // the top byte of x2, stored by the stp
    ASSERT_EQ(Step(cpu, 0xF9800140), StepResult::kOk);  // prfm pldl1keep, [x10]
    cpu.x[12] = 0xDEADBEEFFFFFFFFE;                     // w12 = -2
    ASSERT_EQ(Step(cpu, 0xF86CD940), StepResult::kOk);  // ldr x0, [x10, w12, sxtw #3]
    EXPECT_EQ(cpu.x[0], cpu.x[1]);
    cpu.pc = at(128);
    const std::uint64_t literal = 0x1122334455667788;
    std::memcpy(&memory[144], &literal, 8);
    ASSERT_EQ(Step(cpu, 0x58000080), StepResult::kOk);  // ldr x0, .+16
    EXPECT_EQ(cpu.x[0], literal);
    EXPECT_EQ(Step(cpu, 0xF8620820), StepResult::kUndefined);  // ldr x0, [x1, w2, uxtb]: reserved
}

TEST(A64InterpreterTest, RunsStructureLoadsAndStores) {
    alignas(16) std::array<std::uint32_t, 32> memory{};
    for (std::uint32_t i = 0; i < 8; ++i) {
        memory[i] = i;
    }
    memory[8] = 0x5A;
    const auto lane = [](const BiwaCpu& cpu, unsigned v, unsigned i) {
        std::uint32_t value = 0;
        std::memcpy(&value, &cpu.v[v][std::size_t{4} * i], 4);
        return value;
    };
    BiwaCpu cpu = Cpu();
    const std::uint64_t base = reinterpret_cast<std::uintptr_t>(memory.data());
    cpu.x[10] = base;
    ASSERT_EQ(Step(cpu, 0x4CDF8940), StepResult::kOk);  // ld2 {v0.4s, v1.4s}, [x10], #32
    for (unsigned i = 0; i < 4; ++i) {
        EXPECT_EQ(lane(cpu, 0, i), 2 * i);
        EXPECT_EQ(lane(cpu, 1, i), 2 * i + 1);
    }
    EXPECT_EQ(cpu.x[10], base + 32);
    ASSERT_EQ(Step(cpu, 0x0D40C144), StepResult::kOk);  // ld1r {v4.8b}, [x10]
    EXPECT_EQ(lane(cpu, 4, 0), 0x5A5A5A5Au);
    EXPECT_EQ(lane(cpu, 4, 1), 0x5A5A5A5Au);
    EXPECT_EQ(lane(cpu, 4, 2), 0u);
    ASSERT_EQ(Step(cpu, 0x4D009141), StepResult::kOk);  // st1 {v1.s}[3], [x10]
    EXPECT_EQ(memory[8], 7u);
    cpu.x[11] = 100;
    ASSERT_EQ(Step(cpu, 0x4CCBAD42), StepResult::kOk);  // ld1 {v2.2d, v3.2d}, [x10], x11
    EXPECT_EQ(lane(cpu, 2, 0), 7u);
    EXPECT_EQ(cpu.x[10], base + 132);
}

TEST(A64InterpreterTest, RunsBranchesAndSystemInstructions) {
    BiwaCpu cpu = Cpu();
    cpu.nzcv = SEM_FLAG_Z;
    cpu.x[3] = 0xFFFFFFFF00000000;  // w3 = 0
    cpu.x[5] = 0x2000;
    ASSERT_EQ(Step(cpu, 0x14000002), StepResult::kOk);  // b .+8
    EXPECT_EQ(cpu.pc, 0x1008u);
    ASSERT_EQ(Step(cpu, 0x97FFFFFF), StepResult::kOk);  // bl .-4
    EXPECT_EQ(cpu.pc, 0x1004u);
    EXPECT_EQ(cpu.x[30], 0x100Cu);
    ASSERT_EQ(Step(cpu, 0x54000201), StepResult::kOk);  // b.ne .+64 (not taken)
    EXPECT_EQ(cpu.pc, 0x1008u);
    ASSERT_EQ(Step(cpu, 0x34000083), StepResult::kOk);  // cbz w3, .+16
    EXPECT_EQ(cpu.pc, 0x1018u);
    ASSERT_EQ(Step(cpu, 0xB7E00101), StepResult::kOk);  // tbnz x1, #60, .+32
    EXPECT_EQ(cpu.pc, 0x1038u);
    ASSERT_EQ(Step(cpu, 0xD63F00A0), StepResult::kOk);  // blr x5
    EXPECT_EQ(cpu.pc, 0x2000u);
    EXPECT_EQ(cpu.x[30], 0x103Cu);
    ASSERT_EQ(Step(cpu, 0xD65F03C0), StepResult::kOk);  // ret
    EXPECT_EQ(cpu.pc, 0x103Cu);
    ASSERT_EQ(Step(cpu, 0xD53B0020), StepResult::kOk);  // mrs x0, ctr_el0
    EXPECT_EQ(cpu.x[0], 0x8444C004u);
    cpu.x[6] = 0xFFFFFFFF;
    ASSERT_EQ(Step(cpu, 0xD51B4406), StepResult::kOk);  // msr fpcr, x6
    ASSERT_EQ(Step(cpu, 0xD53B4400), StepResult::kOk);  // mrs x0, fpcr
    EXPECT_EQ(cpu.x[0], 0x07F70000u);                   // no trap enables on the A57
    const std::uint64_t pc = cpu.pc;
    EXPECT_EQ(Step(cpu, 0xD40004C1), StepResult::kSupervisorCall);  // svc #0x26
    EXPECT_EQ(cpu.pc, pc + 4);
    EXPECT_EQ(Step(cpu, 0xD4200020), StepResult::kBreakpoint);  // brk #1
    EXPECT_EQ(cpu.pc, pc + 4);
    alignas(64) std::array<std::uint8_t, 192> memory{};
    memory.fill(0xEE);
    cpu.x[7] = reinterpret_cast<std::uintptr_t>(&memory[64 + 6]);
    ASSERT_EQ(Step(cpu, 0xD50B7427), StepResult::kOk);  // dc zva, x7
    EXPECT_EQ(memory[63], 0xEE);
    EXPECT_EQ(memory[64], 0);
    EXPECT_EQ(memory[127], 0);
    EXPECT_EQ(memory[128], 0xEE);
    EXPECT_EQ(Step(cpu, 0xD500401F), StepResult::kUndefined);  // cfinv: ARMv8.4
}

TEST(A64InterpreterTest, RunsExclusivesAndOrderedAccesses) {
    alignas(16) std::array<std::uint64_t, 4> memory{0x1111, 0x2222, 0, 0};
    BiwaCpu cpu = Cpu();
    cpu.x[10] = reinterpret_cast<std::uintptr_t>(memory.data());
    cpu.x[11] = cpu.x[10] + 2;
    ASSERT_EQ(Step(cpu, 0xC85FFD40), StepResult::kOk);  // ldaxr x0, [x10]
    EXPECT_EQ(cpu.x[0], 0x1111u);
    ASSERT_EQ(Step(cpu, 0xC801FD42), StepResult::kOk);  // stlxr w1, x2, [x10]
    EXPECT_EQ(cpu.x[1], 0u);                            // stored
    EXPECT_EQ(memory[0], cpu.x[2]);
    ASSERT_EQ(Step(cpu, 0xC8017D42), StepResult::kOk);  // stxr w1, x2, [x10]
    EXPECT_EQ(cpu.x[1], 1u);                            // the monitor was cleared
    ASSERT_EQ(Step(cpu, 0xC87F1143), StepResult::kOk);  // ldxp x3, x4, [x10]
    EXPECT_EQ(cpu.x[4], 0x2222u);
    memory[1] = 0x3333;  // another thread's store in between
    cpu.x[5] = 5;
    cpu.x[6] = 6;
    ASSERT_EQ(Step(cpu, 0xC8211945), StepResult::kOk);  // stxp w1, x5, x6, [x10]
    EXPECT_EQ(cpu.x[1], 1u);
    EXPECT_EQ(memory[0], cpu.x[2]);
    const std::uint64_t pc = cpu.pc;
    EXPECT_EQ(Step(cpu, 0x88DFFD60), StepResult::kAlignmentFault);  // ldar w0, [x11] (unaligned)
    EXPECT_EQ(cpu.pc, pc);
    cpu.x[2] = 0x4444;
    ASSERT_EQ(Step(cpu, 0xC89FFD42), StepResult::kOk);  // stlr x2, [x10]
    EXPECT_EQ(memory[0], 0x4444u);
    const BiwaCpu before = cpu;
    EXPECT_EQ(Step(cpu, 0xC85F7D60), StepResult::kAlignmentFault);  // ldxr x0, [x11] (unaligned)
    EXPECT_EQ(Step(cpu, 0xC8017D62), StepResult::kAlignmentFault);  // stxr w1, x2, [x11] (unaligned)
    // Nothing happened: registers, pc and the monitor as before.
    EXPECT_TRUE(std::equal(std::begin(cpu.x), std::end(cpu.x), std::begin(before.x)));
    EXPECT_EQ(cpu.pc, before.pc);
    EXPECT_EQ(cpu.excl.valid, before.excl.valid);
    EXPECT_EQ(cpu.excl.addr, before.excl.addr);
    ASSERT_EQ(Step(cpu, 0xC85FFD40), StepResult::kOk);  // ldaxr x0, [x10]
    ASSERT_EQ(Step(cpu, 0xD5033F5F), StepResult::kOk);  // clrex
    ASSERT_EQ(Step(cpu, 0xC801FD42), StepResult::kOk);  // stlxr w1, x2, [x10]
    EXPECT_EQ(cpu.x[1], 1u);
    EXPECT_EQ(Step(cpu, 0xC8DF7D40), StepResult::kUndefined);  // ldlar x0, [x10]: ARMv8.1
}

// One page of host memory holding two words, read-only while the object lives.
class ReadOnlyPage {
   public:
    ReadOnlyPage(std::uint64_t first, std::uint64_t second) {
#ifdef _WIN32
        page_ = VirtualAlloc(nullptr, kSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
        page_ = mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
        const std::array<std::uint64_t, 2> words = {first, second};
        std::memcpy(page_, words.data(), sizeof(words));
#ifdef _WIN32
        DWORD old = 0;
        VirtualProtect(page_, kSize, PAGE_READONLY, &old);
#else
        mprotect(page_, kSize, PROT_READ);
#endif
    }
    ~ReadOnlyPage() {
#ifdef _WIN32
        VirtualFree(page_, 0, MEM_RELEASE);
#else
        munmap(page_, kSize);
#endif
    }
    ReadOnlyPage(const ReadOnlyPage&) = delete;
    ReadOnlyPage& operator=(const ReadOnlyPage&) = delete;

    [[nodiscard]] std::uint64_t Address() const { return reinterpret_cast<std::uintptr_t>(page_); }

   private:
    static constexpr std::size_t kSize = 4096;
    void* page_ = nullptr;
};

// LDXP reads the pair without writing it, so it works on read-only memory, as on the console.
TEST(A64InterpreterTest, LoadsExclusivePairsFromReadOnlyMemory) {
    const ReadOnlyPage page(0x1111, 0x2222);
    BiwaCpu cpu = Cpu();
    cpu.x[2] = page.Address();
    ASSERT_EQ(Step(cpu, 0xC87F0440), StepResult::kOk);  // ldxp x0, x1, [x2]
    EXPECT_EQ(cpu.x[0], 0x1111u);
    EXPECT_EQ(cpu.x[1], 0x2222u);
}

TEST(A64InterpreterTest, SupervisorCallsClearTheExclusiveMonitor) {
    alignas(8) std::uint64_t word = 7;
    BiwaCpu cpu = Cpu();
    cpu.x[4] = reinterpret_cast<std::uintptr_t>(&word);
    cpu.x[6] = 9;
    ASSERT_EQ(Step(cpu, 0xC85F7C83), StepResult::kOk);              // ldxr x3, [x4]
    ASSERT_EQ(Step(cpu, 0xD4000001), StepResult::kSupervisorCall);  // svc #0
    ASSERT_EQ(Step(cpu, 0xC8057C86), StepResult::kOk);              // stxr w5, x6, [x4]
    EXPECT_EQ(cpu.x[5], 1u);                                        // failed
    EXPECT_EQ(word, 7u);
}

TEST(A64InterpreterTest, ExclusivesAreAtomicAcrossThreads) {
    // Four guest threads each add 1 to a counter 5000 times with an exclusive loop.
    alignas(8) std::uint64_t counter = 0;
    constexpr int kThreads = 4;
    constexpr int kAdds = 5000;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&counter] {
            BiwaCpu cpu = Cpu();
            cpu.x[10] = reinterpret_cast<std::uintptr_t>(&counter);
            for (int n = 0; n < kAdds; ++n) {
                do {
                    Step(cpu, 0xC85FFD40);  // ldaxr x0, [x10]
                    Step(cpu, 0x91000400);  // add x0, x0, #1
                    Step(cpu, 0xC801FD40);  // stlxr w1, x0, [x10]
                } while (cpu.x[1] != 0);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(counter, std::uint64_t{kThreads} * kAdds);
}

// The low eight bytes of Vn.
std::uint64_t Low(const BiwaCpu& cpu, unsigned n) {
    std::uint64_t value = 0;
    std::memcpy(&value, cpu.v[n], 8);
    return value;
}

TEST(A64InterpreterTest, RunsFloatingPointMovesAndCompares) {
    BiwaCpu cpu = Cpu();
    sem_fp_enter(&cpu);
    ASSERT_EQ(Step(cpu, 0x1E2F1000), StepResult::kOk);  // fmov s0, #1.5
    EXPECT_EQ(Low(cpu, 0), 0x3FC00000u);
    ASSERT_EQ(Step(cpu, 0x1E701001), StepResult::kOk);  // fmov d1, #-2.0
    EXPECT_EQ(Low(cpu, 1), 0xC000000000000000u);
    ASSERT_EQ(Step(cpu, 0x1E202008), StepResult::kOk);  // fcmp s0, #0.0
    EXPECT_EQ(cpu.nzcv, SEM_FLAG_C);
    ASSERT_EQ(Step(cpu, 0x1E612020), StepResult::kOk);  // fcmp d1, d1
    EXPECT_EQ(cpu.nzcv, SEM_FLAG_Z | SEM_FLAG_C);
    ASSERT_EQ(Step(cpu, 0x9E660022), StepResult::kOk);  // fmov x2, d1
    EXPECT_EQ(cpu.x[2], 0xC000000000000000u);
    cpu.v[3][0] = 0x77;
    ASSERT_EQ(Step(cpu, 0x9EAF0043), StepResult::kOk);  // fmov v3.d[1], x2
    EXPECT_EQ(cpu.v[3][0], 0x77);                       // the low half stays
    EXPECT_EQ(cpu.v[3][15], 0xC0);
    ASSERT_EQ(Step(cpu, 0x1E60C024), StepResult::kOk);  // fabs d4, d1
    ASSERT_EQ(Step(cpu, 0x1E64CC25), StepResult::kOk);  // fcsel d5, d1, d4, gt (gt fails)
    EXPECT_EQ(Low(cpu, 5), 0x4000000000000000u);
    const std::uint32_t quiet_nan = 0x7FC00000;
    std::memcpy(cpu.v[6], &quiet_nan, 4);
    ASSERT_EQ(Step(cpu, 0x1E2020D0), StepResult::kOk);  // fcmpe s6, s0
    EXPECT_EQ(cpu.nzcv, SEM_FLAG_C | SEM_FLAG_V);       // unordered
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IOC);                  // FCMPE signals on a quiet NaN
    ASSERT_EQ(Step(cpu, 0x1E201404), StepResult::kOk);  // fccmp s0, s0, #4, ne
    EXPECT_EQ(cpu.nzcv, SEM_FLAG_Z | SEM_FLAG_C);
}

// d0 = op(d1, d2) or d3 + d1 * d2, under `fpcr`; returns d0 and leaves FPSR in cpu.
std::uint64_t RunFp(BiwaCpu& cpu, std::uint32_t word, std::uint32_t fpcr, std::uint64_t n, std::uint64_t m,
                    std::uint64_t a = 0) {
    cpu.fpcr = fpcr;
    cpu.fpsr = 0;
    std::memcpy(cpu.v[1], &n, 8);
    std::memcpy(cpu.v[2], &m, 8);
    std::memcpy(cpu.v[3], &a, 8);
    sem_fp_enter(&cpu);
    EXPECT_EQ(Step(cpu, word), StepResult::kOk);
    sem_fp_fold(&cpu);
    return Low(cpu, 0);
}

TEST(A64InterpreterTest, RunsFloatingPointArithmeticAsTheA57) {
    BiwaCpu cpu = Cpu();
    constexpr std::uint32_t kFz = SEM_FPCR_FZ;
    constexpr std::uint32_t kRoundDown = 2u << SEM_FPCR_RMODE_SHIFT;
    // fmadd d0, d1, d2, d3: min normal - 2^-1100 rounds to min normal; ARM calls it tiny (before
    // rounding), x86 would not.
    EXPECT_EQ(RunFp(cpu, 0x1F420C20, 0, 0x9D90000000000000, 0x1D90000000000000, 0x0010000000000000),
              0x0010000000000000u);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_UFC | SEM_FPSR_IXC);
    // The same with FZ: flushed to zero, UFC alone.
    EXPECT_EQ(RunFp(cpu, 0x1F420C20, kFz, 0x9D90000000000000, 0x1D90000000000000, 0x0010000000000000), 0u);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_UFC);
    // fsub d0, d1, d2: inf - inf is ARM's default NaN (positive), 1 - 1 rounding down is -0.
    EXPECT_EQ(RunFp(cpu, 0x1E623820, 0, 0x7FF0000000000000, 0x7FF0000000000000), 0x7FF8000000000000u);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IOC);
    EXPECT_EQ(RunFp(cpu, 0x1E623820, kRoundDown, 0x3FF0000000000000, 0x3FF0000000000000), 0x8000000000000000u);
    // fdiv d0, d1, d2: 1 / -0.
    EXPECT_EQ(RunFp(cpu, 0x1E621820, 0, 0x3FF0000000000000, 0x8000000000000000), 0xFFF0000000000000u);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_DZC);
    // fmaxnm d0, d1, d2: a quiet NaN loses to a number; a signalling one does not.
    EXPECT_EQ(RunFp(cpu, 0x1E626820, 0, 0x7FF8000000000005, 0x3FF0000000000000), 0x3FF0000000000000u);
    EXPECT_EQ(RunFp(cpu, 0x1E626820, 0, 0x7FF0000000000005, 0x3FF0000000000000), 0x7FF8000000000005u);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IOC);
}

TEST(A64InterpreterTest, RunsFloatingPointConversions) {
    BiwaCpu cpu = Cpu();
    // fcvtzs w0, d1: 2^31 saturates (IOC); 2^31 - 0.5 truncates (IXC).
    RunFp(cpu, 0x1E780020, 0, 0x41E0000000000000, 0);
    EXPECT_EQ(cpu.x[0], 0x7FFFFFFFu);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IOC);
    RunFp(cpu, 0x1E780020, 0, 0x41DFFFFFFFE00000, 0);
    EXPECT_EQ(cpu.x[0], 0x7FFFFFFFu);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IXC);
    // fcvtzu w0, d1: -0.5 truncates to 0 (IXC), -1 saturates to 0 (IOC).
    RunFp(cpu, 0x1E790020, 0, 0xBFE0000000000000, 0);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IXC);
    RunFp(cpu, 0x1E790020, 0, 0xBFF0000000000000, 0);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IOC);
    // frinta d0, d1: ties away from zero; -0.4 gives -0.
    EXPECT_EQ(RunFp(cpu, 0x1E664020, 0, 0x4004000000000000, 0), 0x4008000000000000u);
    EXPECT_EQ(RunFp(cpu, 0x1E664020, 0, 0xBFD999999999999A, 0), 0x8000000000000000u);
    // fcvt h0, s1: 65520 rounds to infinity in IEEE half precision, to 65536 in the alternative one.
    EXPECT_EQ(RunFp(cpu, 0x1E23C020, 0, 0x477FF000, 0) & 0xFFFF, 0x7C00u);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_OFC | SEM_FPSR_IXC);
    EXPECT_EQ(RunFp(cpu, 0x1E23C020, SEM_FPCR_AHP, 0x477FF000, 0) & 0xFFFF, 0x7C00u);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IXC);
    // fcvt s0, h1: the alternative format's largest value.
    EXPECT_EQ(RunFp(cpu, 0x1EE24020, SEM_FPCR_AHP, 0x7FFF, 0), 0x47FFE000u);
    // scvtf d0, x1: 2^53 + 1 rounds to even.
    cpu.x[1] = 0x0020000000000001;
    sem_fp_enter(&cpu);
    ASSERT_EQ(Step(cpu, 0x9E620020), StepResult::kOk);
    sem_fp_fold(&cpu);
    EXPECT_EQ(Low(cpu, 0), 0x4340000000000000u);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IXC);
}

// The exact operations build and compare values from bits: a host operation the compiler might
// speculate (a conversion for the other precision, a signalling compare ahead of the NaN checks)
// would raise flags that reach FPSR.
TEST(A64InterpreterTest, ExactFloatingPointRaisesNoFlags) {
    BiwaCpu cpu = Cpu();
    // frintp d0, d1: 2^40 + 0.5 rounds up to 2^40 + 1, exactly (frintx would raise IXC).
    EXPECT_EQ(RunFp(cpu, 0x1E64C020, 0, 0x4270000000000800, 0), 0x4270000000001000u);
    EXPECT_EQ(cpu.fpsr, 0u);
    EXPECT_EQ(RunFp(cpu, 0x1E674020, 0, 0x4270000000000800, 0), 0x4270000000000000u);  // frintx d0, d1
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IXC);
    EXPECT_EQ(RunFp(cpu, 0x1E264020, 0, 0x40200000, 0), 0x40400000u);  // frinta s0, s1: 2.5 gives 3
    EXPECT_EQ(cpu.fpsr, 0u);
    // fcmp d1, d2 and fmax d0, d1, d2 on doubles whose low halves read as signalling NaNs.
    RunFp(cpu, 0x1E622020, 0, 0x3FF000007F800001, 0x3FF000007F800001);
    EXPECT_EQ(cpu.nzcv, SEM_FLAG_Z | SEM_FLAG_C);
    EXPECT_EQ(cpu.fpsr, 0u);
    EXPECT_EQ(RunFp(cpu, 0x1E624820, 0, 0x3FF000007F800001, 0x3FF000007F800002), 0x3FF000007F800002u);
    EXPECT_EQ(cpu.fpsr, 0u);
    // Denormals widened: fcvt d0, s1 (2^-149) and fcvt s0, h1 (2^-24).
    EXPECT_EQ(RunFp(cpu, 0x1E22C020, 0, 0x00000001, 0), 0x36A0000000000000u);
    EXPECT_EQ(RunFp(cpu, 0x1EE24020, 0, 0x0001, 0), 0x33800000u);
    EXPECT_EQ(cpu.fpsr, 0u);
    // Quiet NaNs: FCMP, FMAXNM and FCMEQ do not signal; FCMGE does. A signalling NaN always does.
    constexpr std::uint64_t kQuiet = 0x7FF8000000000000;
    RunFp(cpu, 0x1E622020, 0, kQuiet, 0x3FF0000000000000);  // fcmp d1, d2
    EXPECT_EQ(cpu.nzcv, SEM_FLAG_C | SEM_FLAG_V);
    EXPECT_EQ(cpu.fpsr, 0u);
    EXPECT_EQ(RunFp(cpu, 0x1E626820, 0, kQuiet, 0x4014000000000000), 0x4014000000000000u);  // fmaxnm d0, d1, d2
    EXPECT_EQ(cpu.fpsr, 0u);
    EXPECT_EQ(RunFp(cpu, 0x1E626820, 0, 0x7FF0000000000001, 0x4014000000000000), 0x7FF8000000000001u);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IOC);
    EXPECT_EQ(RunFp(cpu, 0x1E626820, 0, 0x8000000000000000, 0), 0u);       // fmaxnm(-0, +0) is +0
    EXPECT_EQ(RunFp(cpu, 0x4E62E420, 0, kQuiet, 0x3FF0000000000000), 0u);  // fcmeq v0.2d, v1.2d, v2.2d
    EXPECT_EQ(cpu.fpsr, 0u);
    EXPECT_EQ(RunFp(cpu, 0x6E62E420, 0, kQuiet, 0x3FF0000000000000), 0u);  // fcmge v0.2d, v1.2d, v2.2d
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IOC);
}

TEST(A64InterpreterTest, RunsSimdMovesAndPermutes) {
    BiwaCpu cpu = Cpu();
    for (std::uint8_t i = 0; i < 16; ++i) {
        cpu.v[4][i] = i;
        cpu.v[5][i] = static_cast<std::uint8_t>(15 - i);
        cpu.v[7][i] = static_cast<std::uint8_t>(0x70 + i);
        cpu.v[8][i] = static_cast<std::uint8_t>(0x80 + i);
    }
    cpu.v[5][0] = 0x20;  // out of the one-register table
    const std::uint32_t lane3 = 0xAABBCCDD;
    std::memcpy(&cpu.v[2][12], &lane3, 4);
    const auto word = [&](unsigned v, unsigned i) {
        std::uint32_t value = 0;
        std::memcpy(&value, &cpu.v[v][std::size_t{4} * i], 4);
        return value;
    };
    ASSERT_EQ(Step(cpu, 0x4E040C20), StepResult::kOk);  // dup v0.4s, w1
    EXPECT_EQ(word(0, 3), 0x9ABCDEF0u);
    ASSERT_EQ(Step(cpu, 0x6E0C6440), StepResult::kOk);  // mov v0.s[1], v2.s[3]
    EXPECT_EQ(word(0, 1), 0xAABBCCDDu);
    EXPECT_EQ(word(0, 2), 0x9ABCDEF0u);
    ASSERT_EQ(Step(cpu, 0x4E050083), StepResult::kOk);  // tbl v3.16b, {v4.16b}, v5.16b
    EXPECT_EQ(cpu.v[3][0], 0);
    EXPECT_EQ(cpu.v[3][1], 14);
    EXPECT_EQ(cpu.v[3][15], 0);
    ASSERT_EQ(Step(cpu, 0x0E0838E6), StepResult::kOk);  // zip1 v6.8b, v7.8b, v8.8b
    EXPECT_EQ(Low(cpu, 6), 0x8373827281718070u);
    EXPECT_EQ(cpu.v[6][8], 0);                          // the upper half is cleared
    ASSERT_EQ(Step(cpu, 0x6F05E549), StepResult::kOk);  // movi v9.2d, #0xff00ff00ff00ff00
    EXPECT_EQ(Low(cpu, 9), 0xFF00FF00FF00FF00u);
    ASSERT_EQ(Step(cpu, 0x4F03F60A), StepResult::kOk);  // fmov v10.4s, #1.0
    EXPECT_EQ(word(10, 3), 0x3F800000u);
    ASSERT_EQ(Step(cpu, 0x6F00242B), StepResult::kOk);  // mvni v11.4s, #1, lsl #8
    EXPECT_EQ(word(11, 0), 0xFFFFFEFFu);
    ASSERT_EQ(Step(cpu, 0x6E05188C), StepResult::kOk);  // ext v12.16b, v4.16b, v5.16b, #3
    EXPECT_EQ(cpu.v[12][0], 3);
    EXPECT_EQ(cpu.v[12][13], 0x20);
    EXPECT_EQ(cpu.v[12][15], 13);
    ASSERT_EQ(Step(cpu, 0x0E1F3C82), StepResult::kOk);  // umov w2, v4.b[15]
    EXPECT_EQ(cpu.x[2], 15u);
    ASSERT_EQ(Step(cpu, 0x0E20588D), StepResult::kOk);  // cnt v13.8b, v4.8b
    EXPECT_EQ(Low(cpu, 13), 0x0302020102010100u);
}

TEST(A64InterpreterTest, RunsSimdIntegerArithmetic) {
    BiwaCpu cpu = Cpu();
    const auto set = [&](unsigned v, std::array<std::uint32_t, 4> lanes) { std::memcpy(cpu.v[v], lanes.data(), 16); };
    const auto lane = [&](unsigned v, unsigned i) {
        std::uint32_t value = 0;
        std::memcpy(&value, &cpu.v[v][std::size_t{4} * i], 4);
        return value;
    };
    set(1, {0x7FFF0001, 2, 3, 0x80000000});
    set(2, {0x00010001, 5, 3, 7});
    set(8, {0xFFFFFFFF, 1, 0, 0xFFFFFFE0});             // shifts -1, 1, 0, -32
    ASSERT_EQ(Step(cpu, 0x4EA28420), StepResult::kOk);  // add v0.4s, v1.4s, v2.4s
    EXPECT_EQ(lane(0, 0), 0x80000002u);
    EXPECT_EQ(lane(0, 3), 0x80000007u);
    ASSERT_EQ(Step(cpu, 0x4E620C23), StepResult::kOk);  // sqadd v3.8h, v1.8h, v2.8h
    EXPECT_EQ(lane(3, 0), 0x7FFF0002u);                 // 0x7FFF + 1 saturates
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_QC);
    ASSERT_EQ(Step(cpu, 0x6E228C24), StepResult::kOk);  // cmeq v4.16b, v1.16b, v2.16b
    EXPECT_EQ(lane(4, 0), 0x0000FFFFu);
    ASSERT_EQ(Step(cpu, 0x4EB1B825), StepResult::kOk);  // addv s5, v1.4s
    EXPECT_EQ(Low(cpu, 5), 0xFFFF0006u);
    ASSERT_EQ(Step(cpu, 0x2E214826), StepResult::kOk);  // uqxtn v6.8b, v1.8h
    EXPECT_EQ(Low(cpu, 6), 0xFF0000030002FF01u);
    ASSERT_EQ(Step(cpu, 0x4EA85427), StepResult::kOk);  // srshl v7.4s, v1.4s, v8.4s
    EXPECT_EQ(lane(7, 0), 0x3FFF8001u);
    EXPECT_EQ(lane(7, 1), 4u);
    EXPECT_EQ(lane(7, 3), 0u);
    ASSERT_EQ(Step(cpu, 0x6EA2A429), StepResult::kOk);  // umaxp v9.4s, v1.4s, v2.4s
    EXPECT_EQ(lane(9, 1), 0x80000000u);
    EXPECT_EQ(lane(9, 2), 0x00010001u);
}

TEST(A64InterpreterTest, RunsSimdFloatingPoint) {
    BiwaCpu cpu = Cpu();
    const auto set = [&](unsigned v, std::array<std::uint32_t, 4> lanes) { std::memcpy(cpu.v[v], lanes.data(), 16); };
    const auto lane = [&](unsigned v, unsigned i) {
        std::uint32_t value = 0;
        std::memcpy(&value, &cpu.v[v][std::size_t{4} * i], 4);
        return value;
    };
    set(1, {0x3F800000, 0x40000000, 0x40400000, 0x40800000});  // 1, 2, 3, 4
    set(2, {0x3F000000, 0xBF800000, 0x41000000, 0x7FC00000});  // 0.5, -1, 8, NaN
    set(3, {0x3F800000, 0x3F800000, 0x3F800000, 0x3F800000});
    sem_fp_enter(&cpu);
    ASSERT_EQ(Step(cpu, 0x4E22D420), StepResult::kOk);  // fadd v0.4s, v1.4s, v2.4s
    EXPECT_EQ(lane(0, 0), 0x3FC00000u);
    EXPECT_EQ(lane(0, 3), 0x7FC00000u);
    ASSERT_EQ(Step(cpu, 0x4FA21023), StepResult::kOk);  // fmla v3.4s, v1.4s, v2.s[1]
    EXPECT_EQ(lane(3, 0), 0u);
    EXPECT_EQ(lane(3, 1), 0xBF800000u);
    ASSERT_EQ(Step(cpu, 0x6E22D424), StepResult::kOk);  // faddp v4.4s, v1.4s, v2.4s
    EXPECT_EQ(lane(4, 0), 0x40400000u);
    EXPECT_EQ(lane(4, 2), 0xBF000000u);
    ASSERT_EQ(Step(cpu, 0x0E216825), StepResult::kOk);  // fcvtn v5.4h, v1.4s
    EXPECT_EQ(Low(cpu, 5), 0x4400420040003C00u);
    EXPECT_EQ(lane(5, 2), 0u);
    ASSERT_EQ(Step(cpu, 0x6E22E426), StepResult::kOk);  // fcmge v6.4s, v1.4s, v2.4s
    EXPECT_EQ(lane(6, 1), 0xFFFFFFFFu);
    EXPECT_EQ(lane(6, 3), 0u);
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IOC);                  // FCMGE signals on the quiet NaN
    ASSERT_EQ(Step(cpu, 0x6E30F827), StepResult::kOk);  // fmaxv s7, v1.4s
    EXPECT_EQ(Low(cpu, 7), 0x40800000u);
    sem_fp_fold(&cpu);
}

TEST(A64InterpreterTest, RunsCrypto) {
    BiwaCpu cpu = Cpu();
    std::memset(cpu.v[0], 0, 16);
    std::memset(cpu.v[1], 0, 16);
    ASSERT_EQ(Step(cpu, 0x4E284820), StepResult::kOk);  // aese v0.16b, v1.16b: SubBytes(0) = 0x63
    EXPECT_EQ(Low(cpu, 0), 0x6363636363636363u);
    const std::array<std::uint8_t, 4> column = {0xDB, 0x13, 0x53, 0x45};  // the classic MixColumns example
    for (std::size_t i = 0; i < 16; ++i) {
        cpu.v[3][i] = column[i % 4];
    }
    ASSERT_EQ(Step(cpu, 0x4E286862), StepResult::kOk);  // aesmc v2.16b, v3.16b
    EXPECT_EQ(cpu.v[2][0], 0x8E);
    EXPECT_EQ(cpu.v[2][1], 0x4D);
    EXPECT_EQ(cpu.v[2][2], 0xA1);
    EXPECT_EQ(cpu.v[2][3], 0xBC);
    const std::uint32_t e = 0x80000001;
    std::memcpy(cpu.v[5], &e, 4);
    ASSERT_EQ(Step(cpu, 0x5E2808A4), StepResult::kOk);  // sha1h s4, s5: rotated left by 30
    EXPECT_EQ(Low(cpu, 4), 0x60000000u);
}

TEST(A64InterpreterTest, RejectsWhatItCannotRun) {
    BiwaCpu cpu = Cpu();
    EXPECT_EQ(Step(cpu, 0x91800000), StepResult::kUndefined);  // add with a reserved shift
    EXPECT_EQ(Step(cpu, 0x8BC20020), StepResult::kUndefined);  // add (shifted) with ror
    EXPECT_EQ(Step(cpu, 0x5AC00C20), StepResult::kUndefined);  // rev with the 64-bit opc on w
    EXPECT_EQ(Step(cpu, 0x00000000), StepResult::kUndefined);  // udf
    EXPECT_EQ(cpu.pc, 0x1000u);
}

// The system counter ticks at 19.2 MHz from the host's steady clock until the runtime supplies it.
TEST(A64InterpreterTest, ReadsTheSystemCounter) {
    BiwaCpu cpu = Cpu();
    ASSERT_EQ(Step(cpu, 0xD53BE020), StepResult::kOk);  // mrs x0, cntpct_el0
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    ASSERT_EQ(Step(cpu, 0xD53BE041), StepResult::kOk);  // mrs x1, cntvct_el0
    EXPECT_GT(cpu.x[0], 0u);
    EXPECT_GE(cpu.x[1] - cpu.x[0], 2 * 19200u);  // 2 ms at least
}

// The guest address of a program's instruction at `index`.
template <std::size_t N>
std::uint64_t At(const std::array<std::uint32_t, N>& code, std::size_t index) {
    return reinterpret_cast<std::uintptr_t>(&code[index]);
}

TEST(A64InterpreterRunTest, RunsUntilTheStopAddress) {
    const std::array<std::uint32_t, 9> code = {
        0x94000002,  //  0: bl sum
        0x14000008,  //  4: b end
        0xD2800002,  //  8: sum: mov x2, #0
        0xB8404403,  //  c: loop: ldr w3, [x0], #4
        0x8B030042,  // 10: add x2, x2, x3
        0xF1000421,  // 14: subs x1, x1, #1
        0x54FFFFA1,  // 18: b.ne loop
        0xAA0203E0,  // 1c: mov x0, x2
        0xD65F03C0,  // 20: ret
    };
    std::array<std::uint32_t, 10> values{};
    for (std::uint32_t i = 0; i < values.size(); ++i) {
        values[i] = i * i;
    }
    BiwaCpu cpu{};
    cpu.pc = At(code, 0);
    cpu.x[0] = reinterpret_cast<std::uintptr_t>(values.data());
    cpu.x[1] = values.size();
    const RunResult result = biwa::a64::Run(cpu, {.stop_address = At(code, 0) + 0x24});
    EXPECT_EQ(result.reason, StopReason::kStopAddress);
    EXPECT_EQ(result.steps, 5 + 4 * values.size());
    EXPECT_EQ(cpu.pc, At(code, 0) + 0x24);
    EXPECT_EQ(cpu.x[0], 285u);  // 0 + 1 + 4 + ... + 81
    EXPECT_EQ(cpu.x[30], At(code, 1));
}

TEST(A64InterpreterRunTest, StopsOnExceptionsAndResumes) {
    const std::array<std::uint32_t, 4> code = {
        0xD2800020,  // mov x0, #1
        0xD40004C1,  // svc #0x26
        0x91000400,  // add x0, x0, #1
        0xD4200000,  // brk #0
    };
    BiwaCpu cpu{};
    cpu.pc = At(code, 0);
    RunResult result = biwa::a64::Run(cpu);
    EXPECT_EQ(result.reason, StopReason::kStep);
    EXPECT_EQ(result.step, StepResult::kSupervisorCall);
    EXPECT_EQ(result.steps, 2u);
    EXPECT_EQ(cpu.pc, At(code, 2));
    result = biwa::a64::Run(cpu);
    EXPECT_EQ(result.step, StepResult::kBreakpoint);
    EXPECT_EQ(result.steps, 1u);
    EXPECT_EQ(cpu.pc, At(code, 3));
    EXPECT_EQ(cpu.x[0], 2u);
}

TEST(A64InterpreterRunTest, StopsAfterTheStepLimit) {
    const std::array<std::uint32_t, 1> code = {0x14000000};  // b .
    BiwaCpu cpu{};
    cpu.pc = At(code, 0);
    RunResult result = biwa::a64::Run(cpu, {.max_steps = 1000});
    EXPECT_EQ(result.reason, StopReason::kStepLimit);
    EXPECT_EQ(result.steps, 1000u);
    result = biwa::a64::Run(cpu, {.max_steps = 0});
    EXPECT_EQ(result.reason, StopReason::kStepLimit);
    EXPECT_EQ(result.steps, 0u);
    EXPECT_EQ(cpu.pc, At(code, 0));
}

TEST(A64InterpreterRunTest, StopsOnAMisalignedPcOrAnUndefinedInstruction) {
    const std::array<std::uint32_t, 2> code = {
        0xD61F0020,  // br x1
        0x00000000,  // udf #0
    };
    BiwaCpu cpu{};
    cpu.pc = At(code, 0);
    cpu.x[1] = At(code, 0) + 2;
    RunResult result = biwa::a64::Run(cpu);
    EXPECT_EQ(result.reason, StopReason::kPcAlignment);
    EXPECT_EQ(result.steps, 1u);
    EXPECT_EQ(cpu.pc, At(code, 0) + 2);
    cpu.pc = At(code, 1);
    result = biwa::a64::Run(cpu);
    EXPECT_EQ(result.reason, StopReason::kStep);
    EXPECT_EQ(result.step, StepResult::kUndefined);
    EXPECT_EQ(result.steps, 0u);
    EXPECT_EQ(cpu.pc, At(code, 1));
}

// A host division at run time.
double Divide(double a, double b) {
    volatile double n = a;
    volatile double d = b;
    return n / d;
}

// FPCR's rounding mode and the raised flags hold for the guest while it runs; the host's rounding
// and flags are back afterwards.
TEST(A64InterpreterRunTest, KeepsTheGuestFpEnvironmentApart) {
    const std::array<std::uint32_t, 5> code = {
        0x52A00809,  // mov w9, #0x400000: rounding towards +infinity
        0xD51B4409,  // msr fpcr, x9
        0x1E621820,  // fdiv d0, d1, d2
        0xD53B442A,  // mrs x10, fpsr
        0xD4200000,  // brk #0
    };
    BiwaCpu cpu{};
    cpu.pc = At(code, 0);
    const double one = 1;
    const double three = 3;
    std::memcpy(cpu.v[1], &one, 8);
    std::memcpy(cpu.v[2], &three, 8);
    std::feclearexcept(FE_ALL_EXCEPT);
    EXPECT_GT(Divide(1, 0), 0);  // raises the host's division-by-zero flag
    ASSERT_EQ(biwa::a64::Run(cpu).step, StepResult::kBreakpoint);
    EXPECT_EQ(Low(cpu, 0), 0x3FD5555555555556u);  // 1/3 rounded up
    EXPECT_EQ(cpu.x[10], SEM_FPSR_IXC);           // not DZC: that flag is the host's
    EXPECT_EQ(cpu.fpsr, SEM_FPSR_IXC);
    EXPECT_EQ(std::fetestexcept(FE_ALL_EXCEPT), FE_DIVBYZERO);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(Divide(1, 3)), 0x3FD5555555555555u);  // to nearest
}

TEST(A64InterpreterTest, TheSemanticsCompileAsC) { EXPECT_EQ(biwa_test_sem_in_c(), 0); }

// Guest accesses of every size at every alignment: unaligned ones are allowed, as for normal memory
// on the console (and the linux-asan preset checks them with UBSan's alignment check).
TEST(A64InterpreterTest, AccessesMemoryAtAnyAlignment) {
    alignas(16) std::array<std::uint8_t, 64> memory{};
    for (std::size_t i = 0; i < memory.size(); ++i) {
        memory[i] = static_cast<std::uint8_t>(i * 7 + 1);
    }
    const auto at = [&](std::size_t offset) { return reinterpret_cast<std::uintptr_t>(memory.data() + offset); };
    for (std::size_t offset = 0; offset < 16; ++offset) {
        for (const unsigned bytes : {1u, 2u, 4u, 8u}) {
            std::uint64_t expected = 0;
            std::memcpy(&expected, memory.data() + offset, bytes);
            EXPECT_EQ(sem_read(at(offset), bytes), expected) << offset << " " << bytes;
            sem_write(at(offset + 32), bytes, expected);
            EXPECT_EQ(std::memcmp(memory.data() + offset + 32, memory.data() + offset, bytes), 0);
        }
        std::array<std::uint8_t, 16> q{};
        sem_copy_in(q.data(), at(offset), 16);  // LDR Q: one 16-byte access
        EXPECT_EQ(std::memcmp(q.data(), memory.data() + offset, 16), 0) << offset;
        sem_copy_out(at(offset + 32), q.data(), 16);
        EXPECT_EQ(std::memcmp(memory.data() + offset + 32, q.data(), 16), 0) << offset;
    }
}

}  // namespace
