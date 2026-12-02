// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Sanitizer builds reach guest memory at an offset (BIWA_GUEST_OFFSET in biwa/a64/a64_sem.h): the
// accessors and the interpreter's fetches go to guest address + biwa_guest_offset.

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/interpreter.h"

namespace {

#ifdef BIWA_GUEST_OFFSET

TEST(GuestOffsetTest, AccessesAndFetchesAddTheOffset) {
    constexpr std::uint64_t kGuest = 0x10'0000'0000;  // inside AddressSanitizer's shadow
    alignas(16) std::array<std::uint8_t, 0x40> memory{};
    biwa_guest_offset = reinterpret_cast<std::uintptr_t>(memory.data()) - kGuest;

    sem_write(kGuest + 8, 4, 0x11223344);
    EXPECT_EQ(memory[8], 0x44);
    EXPECT_EQ(memory[11], 0x11);
    EXPECT_EQ(sem_read(kGuest + 8, 4), 0x11223344U);

    // ldr x1, [x0]; add x1, x1, #1; str x1, [x0], run from guest memory.
    const std::array<std::uint32_t, 3> program = {0xF9400001, 0x91000421, 0xF9000001};
    std::memcpy(&memory[0x20], program.data(), sizeof program);
    BiwaCpu cpu{};
    cpu.x[0] = kGuest + 8;
    cpu.pc = kGuest + 0x20;
    const biwa::a64::RunResult result = biwa::a64::Run(cpu, {.stop_address = kGuest + 0x2C});
    EXPECT_EQ(result.reason, biwa::a64::StopReason::kStopAddress);
    EXPECT_EQ(cpu.x[1], 0x11223345U);
    EXPECT_EQ(memory[8], 0x45);
    biwa_guest_offset = 0;
}

#else

TEST(GuestOffsetTest, AccessesAndFetchesAddTheOffset) {
    GTEST_SKIP() << "this build reaches guest memory at guest addresses";
}

#endif

}  // namespace
