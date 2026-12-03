// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The memory SVCs against the process's memory: what the heap may take, the limit the heap and
// physical memory share, and physical memory only for processes with a system resource. The guest
// test (tests/guest/memory_main.c) covers the rest as games call them.

#include <gtest/gtest.h>

#include <cstdint>

#include "biwa/a64/lifted.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/kernel.h"

namespace {

using biwa::rt::InfoType;
using biwa::rt::Kernel;
using biwa::rt::kHeapRegion;

constexpr std::uint64_t kMiB = 0x10'0000;
constexpr std::uint64_t kAlias = biwa::rt::kAliasRegion.base;

biwa::rt::ProcessInfo Process(std::uint64_t system_resource_size) {
    return {.program_id = 0x0100'0000'0000'1000,
            .core_mask = 0b111,
            .priority_mask = 0xFFFF'FFFF'FFFF'FFF0,
            .memory_size = 32 * kMiB,
            .main_stack_size = kMiB,
            .system_resource_size = system_resource_size,
            .is_application = true};
}

std::uint64_t MapPhysicalMemory(Kernel& kernel, std::uint64_t address, std::uint64_t size) {
    BiwaCpu c{};
    c.x[0] = address;
    c.x[1] = size;
    kernel.MapPhysicalMemory(c);
    return c.x[0];
}

std::uint64_t UnmapPhysicalMemory(Kernel& kernel, std::uint64_t address, std::uint64_t size) {
    BiwaCpu c{};
    c.x[0] = address;
    c.x[1] = size;
    kernel.UnmapPhysicalMemory(c);
    return c.x[0];
}

class KernelMemoryTest : public ::testing::Test {
   protected:
    void TearDown() override {
        EXPECT_TRUE(biwa::rt::DecommitGuest(kHeapRegion.base, 32 * kMiB));
        EXPECT_TRUE(biwa::rt::DecommitGuest(kAlias, 32 * kMiB));
    }

    struct Answer {
        std::uint64_t result;
        std::uint64_t value;
    };
    Answer SetHeapSize(std::uint64_t size) {
        BiwaCpu c{};
        c.x[1] = size;
        kernel_.SetHeapSize(c);
        return {c.x[0], c.x[1]};
    }
    std::uint64_t Used() {
        BiwaCpu c{};
        c.x[1] = static_cast<std::uint32_t>(InfoType::kUsedMemorySize);
        c.x[2] = biwa::rt::kCurrentProcessHandle;
        kernel_.GetInfo(c);
        EXPECT_EQ(c.x[0], biwa::rt::kResultSuccess);
        return c.x[1];
    }

    Kernel kernel_{Process(kMiB)};
};

// The heap may take what the code and the main thread's stack leave of the process's memory.
TEST_F(KernelMemoryTest, GrowsTheHeapAsFarAsTheProcesssMemoryGoes) {
    EXPECT_EQ(SetHeapSize(32 * kMiB).result, biwa::rt::kResultOutOfMemory);  // with the stack: 33 MiB
    EXPECT_EQ(SetHeapSize(kMiB).result, biwa::rt::kResultInvalidSize);
    EXPECT_EQ(Used(), kMiB);
    const Answer grown = SetHeapSize(30 * kMiB);
    EXPECT_EQ(grown.result, biwa::rt::kResultSuccess);
    EXPECT_EQ(grown.value, kHeapRegion.base);
    EXPECT_EQ(Used(), 31 * kMiB);
    EXPECT_EQ(SetHeapSize(0).result, biwa::rt::kResultSuccess);
    EXPECT_EQ(Used(), kMiB);
}

// The heap and physical memory share the process's memory: what one maps, the other cannot.
TEST_F(KernelMemoryTest, ReachesTheLimitTheHeapAndPhysicalMemoryShare) {
    ASSERT_EQ(MapPhysicalMemory(kernel_, kAlias, 16 * kMiB), biwa::rt::kResultSuccess);
    EXPECT_EQ(Used(), 17 * kMiB);
    EXPECT_EQ(SetHeapSize(16 * kMiB).result, biwa::rt::kResultLimitReached);
    EXPECT_EQ(SetHeapSize(14 * kMiB).result, biwa::rt::kResultSuccess);
    EXPECT_EQ(MapPhysicalMemory(kernel_, kAlias + (16 * kMiB), 2 * kMiB), biwa::rt::kResultLimitReached);
    EXPECT_EQ(MapPhysicalMemory(kernel_, kAlias + (8 * kMiB), 9 * kMiB), biwa::rt::kResultSuccess);  // 1 MiB new
    EXPECT_EQ(Used(), 32 * kMiB);
    EXPECT_EQ(UnmapPhysicalMemory(kernel_, kAlias, 17 * kMiB), biwa::rt::kResultSuccess);
    EXPECT_EQ(SetHeapSize(0).result, biwa::rt::kResultSuccess);
    EXPECT_EQ(Used(), kMiB);
}

TEST_F(KernelMemoryTest, MapsPhysicalMemoryOnlyWithASystemResource) {
    Kernel kernel(Process(0));
    EXPECT_EQ(MapPhysicalMemory(kernel, kAlias, kMiB), biwa::rt::kResultInvalidState);
    EXPECT_EQ(UnmapPhysicalMemory(kernel, kAlias, kMiB), biwa::rt::kResultInvalidState);
    EXPECT_EQ(MapPhysicalMemory(kernel, kAlias + 1, kMiB), biwa::rt::kResultInvalidAddress);  // checked first
}

}  // namespace
