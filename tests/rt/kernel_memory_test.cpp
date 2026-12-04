// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The memory SVCs against the process's memory: what the heap may take, the limit the heap and
// physical memory share, physical memory only for processes with a system resource, and shared
// memory mapped, unmapped and mapped again. The guest tests (tests/guest/memory_main.c,
// services_main.c) cover the rest as games call them.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/lifted.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/dispatch.h"
#include "biwa/rt/kernel.h"

namespace {

using biwa::rt::InfoType;
using biwa::rt::Kernel;
using biwa::rt::kHeapRegion;

constexpr std::uint64_t kMiB = 0x10'0000;
constexpr std::uint64_t kGiB = 0x4000'0000;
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
    std::uint64_t Info(InfoType type) {
        BiwaCpu c{};
        c.x[1] = static_cast<std::uint32_t>(type);
        c.x[2] = biwa::rt::kCurrentProcessHandle;
        kernel_.GetInfo(c);
        EXPECT_EQ(c.x[0], biwa::rt::kResultSuccess);
        return c.x[1];
    }
    std::uint64_t Used() { return Info(InfoType::kUsedMemorySize); }
    std::uint64_t MapShared(std::uint32_t handle, std::uint64_t address, std::uint64_t size, std::uint32_t permission) {
        BiwaCpu c{};
        c.x[0] = handle;
        c.x[1] = address;
        c.x[2] = size;
        c.x[3] = permission;
        kernel_.MapSharedMemory(c);
        return c.x[0];
    }
    std::uint64_t UnmapShared(std::uint32_t handle, std::uint64_t address, std::uint64_t size) {
        BiwaCpu c{};
        c.x[0] = handle;
        c.x[1] = address;
        c.x[2] = size;
        kernel_.UnmapSharedMemory(c);
        return c.x[0];
    }

    Kernel kernel_{Process(kMiB)};
};

// The system resource is reserved from the process's memory: used, and not the process's own.
TEST_F(KernelMemoryTest, CountsTheSystemResourceAsUsed) {
    EXPECT_EQ(Info(InfoType::kTotalMemorySize), 32 * kMiB);
    EXPECT_EQ(Info(InfoType::kUsedMemorySize), 2 * kMiB);  // the main stack and the system resource
    EXPECT_EQ(Info(InfoType::kSystemResourceSizeTotal), kMiB);
    EXPECT_EQ(Info(InfoType::kTotalNonSystemMemorySize), 31 * kMiB);
    EXPECT_EQ(Info(InfoType::kUsedNonSystemMemorySize), kMiB);
    EXPECT_EQ(Info(InfoType::kAliasRegionExtraSize), 0U);
}

// The heap may take what the code and the main thread's stack leave of the process's memory, as
// far as the system resource leaves it.
TEST_F(KernelMemoryTest, GrowsTheHeapAsFarAsTheProcesssMemoryGoes) {
    EXPECT_EQ(SetHeapSize(32 * kMiB).result, biwa::rt::kResultOutOfMemory);  // with the stack: 33 MiB
    EXPECT_EQ(SetHeapSize(kMiB).result, biwa::rt::kResultInvalidSize);
    EXPECT_EQ(Used(), 2 * kMiB);
    EXPECT_EQ(SetHeapSize(32 * kMiB - (2 * kMiB)).result, biwa::rt::kResultSuccess);  // 30 MiB: all there is
    EXPECT_EQ(SetHeapSize(0).result, biwa::rt::kResultSuccess);
    const Answer grown = SetHeapSize(28 * kMiB);
    EXPECT_EQ(grown.result, biwa::rt::kResultSuccess);
    EXPECT_EQ(grown.value, kHeapRegion.base);
    EXPECT_EQ(Used(), 30 * kMiB);
    EXPECT_EQ(Info(InfoType::kUsedNonSystemMemorySize), 29 * kMiB);
    EXPECT_EQ(SetHeapSize(0).result, biwa::rt::kResultSuccess);
    EXPECT_EQ(Used(), 2 * kMiB);
}

// The heap and physical memory share the process's memory: what one maps, the other cannot.
TEST_F(KernelMemoryTest, ReachesTheLimitTheHeapAndPhysicalMemoryShare) {
    ASSERT_EQ(MapPhysicalMemory(kernel_, kAlias, 16 * kMiB), biwa::rt::kResultSuccess);
    EXPECT_EQ(Used(), 18 * kMiB);
    EXPECT_EQ(SetHeapSize(16 * kMiB).result, biwa::rt::kResultLimitReached);
    EXPECT_EQ(SetHeapSize(12 * kMiB).result, biwa::rt::kResultSuccess);
    EXPECT_EQ(MapPhysicalMemory(kernel_, kAlias + (16 * kMiB), 4 * kMiB), biwa::rt::kResultLimitReached);
    EXPECT_EQ(MapPhysicalMemory(kernel_, kAlias + (8 * kMiB), 10 * kMiB), biwa::rt::kResultSuccess);  // 2 MiB new
    EXPECT_EQ(Used(), 32 * kMiB);
    EXPECT_EQ(UnmapPhysicalMemory(kernel_, kAlias, 18 * kMiB), biwa::rt::kResultSuccess);
    EXPECT_EQ(SetHeapSize(0).result, biwa::rt::kResultSuccess);
    EXPECT_EQ(Used(), 2 * kMiB);
}

TEST_F(KernelMemoryTest, MapsPhysicalMemoryOnlyWithASystemResource) {
    Kernel kernel(Process(0));
    EXPECT_EQ(MapPhysicalMemory(kernel, kAlias, kMiB), biwa::rt::kResultInvalidState);
    EXPECT_EQ(UnmapPhysicalMemory(kernel, kAlias, kMiB), biwa::rt::kResultInvalidState);
    EXPECT_EQ(MapPhysicalMemory(kernel, kAlias + 1, kMiB), biwa::rt::kResultInvalidAddress);  // checked first
}

// Shared memory: the process maps an object where it asks (one place at a time), sees what it
// holds, and hands what it wrote back to the object when it unmaps it, so the object can be mapped
// again elsewhere.
TEST_F(KernelMemoryTest, MapsSharedMemoryWhereTheProcessAsks) {
    using biwa::rt::kResultSuccess;
    constexpr std::uint32_t kRead = biwa::rt::kPermissionRead;
    constexpr std::uint32_t kReadWrite = kRead | biwa::rt::kPermissionWrite;
    const auto memory = std::make_shared<biwa::rt::SharedMemory>(0x2000, kReadWrite);
    memory->bytes[0x1234] = std::byte{0x5A};
    const std::uint32_t handle = kernel_.handles().Add(memory).value_or(0);  // 0 names nothing
    const std::uint64_t at = biwa::rt::kWindow.base + (4 * kGiB);
    const std::uint64_t elsewhere = at + 0x10000;

    EXPECT_EQ(MapShared(handle, at, 0x2000, kRead), biwa::rt::kResultInvalidNewMemoryPermission);
    EXPECT_EQ(MapShared(handle, at, 0x1000, kReadWrite), biwa::rt::kResultInvalidSize);
    EXPECT_EQ(MapShared(handle, kHeapRegion.base, 0x2000, kReadWrite), biwa::rt::kResultInvalidMemoryRegion);
    EXPECT_EQ(MapShared(handle, kAlias, 0x2000, kReadWrite), biwa::rt::kResultInvalidMemoryRegion);
    EXPECT_EQ(MapShared(handle + 1, at, 0x2000, kReadWrite), biwa::rt::kResultInvalidHandle);
    EXPECT_EQ(MapShared(handle + 1, at, 0x2000, 5), biwa::rt::kResultInvalidNewMemoryPermission);  // before the handle
    ASSERT_EQ(MapShared(handle, at, 0x2000, kReadWrite), kResultSuccess);
    EXPECT_EQ(memory->mapped_at, at);
    EXPECT_EQ(sem_read(at + 0x1234, 1), 0x5AU);
    sem_write(at + 0x1235, 1, 0xA5);
    EXPECT_THROW(MapShared(handle, at + 0x20000, 0x2000, kReadWrite), biwa::rt::GuestStop);  // one place at a time

    // Another memory's Shared pages are not this one's to unmap.
    const auto other = std::make_shared<biwa::rt::SharedMemory>(0x2000, kReadWrite);
    const std::uint32_t other_handle = kernel_.handles().Add(other).value_or(0);
    ASSERT_EQ(MapShared(other_handle, elsewhere, 0x2000, kReadWrite), kResultSuccess);
    EXPECT_EQ(UnmapShared(handle, elsewhere, 0x2000), biwa::rt::kResultInvalidMemoryRegion);
    ASSERT_EQ(UnmapShared(other_handle, elsewhere, 0x2000), kResultSuccess);
    EXPECT_EQ(UnmapShared(handle, elsewhere, 0x2000), biwa::rt::kResultInvalidCurrentMemory);

    // Unmapped, it keeps what the process wrote, wherever it goes next.
    ASSERT_EQ(UnmapShared(handle, at, 0x2000), kResultSuccess);
    EXPECT_EQ(memory->mapped_at, 0U);
    EXPECT_EQ(memory->bytes[0x1235], std::byte{0xA5});
    ASSERT_EQ(MapShared(handle, elsewhere, 0x2000, kReadWrite), kResultSuccess);
    EXPECT_EQ(sem_read(elsewhere + 0x1235, 1), 0xA5U);
    EXPECT_EQ(UnmapShared(handle, elsewhere, 0x2000), kResultSuccess);
}

}  // namespace
