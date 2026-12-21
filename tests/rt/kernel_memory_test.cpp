// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The memory SVCs against the process's memory: what the heap may take, the limit the heap and
// physical memory share, physical memory only for processes with a system resource, shared
// memory mapped, unmapped and mapped again, and transfer memory locked until its last reference
// goes. The guest tests (tests/guest/memory_main.c,
// services_main.c) cover the rest as games call them.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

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
    Answer Transfer(std::uint64_t address, std::uint64_t size, std::uint32_t permission) {
        BiwaCpu c{};
        c.x[1] = address;
        c.x[2] = size;
        c.x[3] = permission;
        kernel_.CreateTransferMemory(c);
        return {c.x[0], c.x[1]};
    }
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

// Transfer memory: pages lent in place, Locked with the permission the process keeps, until the
// last reference goes (a service's too); then read-write again, one block with their neighbours.
TEST_F(KernelMemoryTest, LocksTransferMemoryUntilItsLastReferenceGoes) {
    using biwa::rt::kAttributeLocked;
    using biwa::rt::kResultSuccess;
    using biwa::rt::MemoryState;
    ASSERT_EQ(SetHeapSize(4 * kMiB).result, kResultSuccess);
    const std::uint64_t lent = kHeapRegion.base + kMiB;
    sem_write(lent, 8, 66);
    EXPECT_EQ(Transfer(lent, 0x2000, 2).result, biwa::rt::kResultInvalidNewMemoryPermission);
    EXPECT_EQ(Transfer(lent, 0x2000, 5).result, biwa::rt::kResultInvalidNewMemoryPermission);
    EXPECT_EQ(Transfer(kHeapRegion.base + (4 * kMiB), 0x2000, 0).result, biwa::rt::kResultInvalidCurrentMemory);
    const Answer created = Transfer(lent, 0x2000, biwa::rt::kPermissionNone);
    ASSERT_EQ(created.result, kResultSuccess);
    const auto handle = static_cast<std::uint32_t>(created.value);
    std::shared_ptr<biwa::rt::TransferMemory> kept = kernel_.handles().Get<biwa::rt::TransferMemory>(handle);
    ASSERT_NE(kept, nullptr);
    EXPECT_EQ(kept->address(), lent);
    EXPECT_EQ(kept->size(), 0x2000U);
    EXPECT_EQ(kept->permission(), biwa::rt::kPermissionNone);
    const biwa::rt::MemoryInfo locked = kernel_.memory().Query(lent + 0x1000);
    EXPECT_EQ(locked.base, lent);
    EXPECT_EQ(locked.size, 0x2000U);
    EXPECT_EQ(locked.properties, (biwa::rt::MemoryProperties{.state = MemoryState::kNormal,
                                                             .permission = biwa::rt::kPermissionNone,
                                                             .attribute = kAttributeLocked}));
    EXPECT_EQ(SetHeapSize(0).result, biwa::rt::kResultInvalidCurrentMemory);
    EXPECT_EQ(Transfer(lent, 0x1000, biwa::rt::kPermissionRead).result, biwa::rt::kResultInvalidCurrentMemory);

    // The handle closes; the reference a service would keep holds the pages.
    BiwaCpu close{};
    close.x[0] = handle;
    kernel_.CloseHandle(close);
    EXPECT_EQ(close.x[0], kResultSuccess);
    EXPECT_EQ(kernel_.memory().Query(lent).properties.attribute, kAttributeLocked);
    kept.reset();
    const biwa::rt::MemoryInfo unlocked = kernel_.memory().Query(lent);
    EXPECT_EQ(unlocked.base, kHeapRegion.base);
    EXPECT_EQ(unlocked.size, 4 * kMiB);
    EXPECT_EQ(unlocked.properties,
              (biwa::rt::MemoryProperties{.state = MemoryState::kNormal, .permission = 3, .attribute = 0}));
    EXPECT_EQ(sem_read(lent, 8), 66U);
    sem_write(lent + 0x1000, 8, 67);  // writable on the host again
    EXPECT_EQ(SetHeapSize(0).result, kResultSuccess);
}

// A kernel that ends with a transfer memory open gives its pages back first.
TEST_F(KernelMemoryTest, GivesTransferMemoryBackAsItEnds) {
    std::optional<Kernel> kernel(std::in_place, Process(kMiB));
    BiwaCpu c{};
    c.x[1] = 2 * kMiB;
    kernel->SetHeapSize(c);
    ASSERT_EQ(c.x[0], biwa::rt::kResultSuccess);
    c = {};
    c.x[1] = kHeapRegion.base;
    c.x[2] = 0x1000;
    c.x[3] = biwa::rt::kPermissionNone;
    kernel->CreateTransferMemory(c);
    ASSERT_EQ(c.x[0], biwa::rt::kResultSuccess);
    kernel.reset();
    sem_write(kHeapRegion.base, 8, 1);  // would fault were the page still inaccessible
    EXPECT_EQ(sem_read(kHeapRegion.base, 8), 1U);
}

}  // namespace

namespace {

// The runtime's own data for the guest: zeroed, read-write pages of the kernel region, apart.
TEST(KernelRuntimeDataTest, MapsReadWritePagesOfTheKernelRegion) {
    biwa::rt::Kernel kernel{Process(0)};
    const biwa::Result<std::uint64_t> first = kernel.MapRuntimeData(0x1800);
    ASSERT_TRUE(first) << first.error();
    const biwa::Result<std::uint64_t> second = kernel.MapRuntimeData(0x1000);
    ASSERT_TRUE(second) << second.error();
    for (const std::uint64_t address : {*first, *second}) {
        EXPECT_TRUE(biwa::rt::kKernelRegion.Contains(address)) << std::hex << address;
        EXPECT_EQ(address % 0x1000, 0U);
    }
    const biwa::rt::MemoryInfo info = kernel.memory().Query(*first);
    EXPECT_EQ(info.base, *first);
    EXPECT_EQ(info.size, 0x2000U);  // whole pages
    EXPECT_EQ(info.properties,
              (biwa::rt::MemoryProperties{.state = biwa::rt::MemoryState::kStatic,
                                          .permission = biwa::rt::kPermissionRead | biwa::rt::kPermissionWrite,
                                          .attribute = 0}));
    EXPECT_EQ(sem_read(*first + 0x17F8, 8), 0U);
    sem_write(*first + 0x17F8, 8, 0x1234);
    EXPECT_EQ(sem_read(*first + 0x17F8, 8), 0x1234U);
    EXPECT_NE(*second, *first + 0x2000);  // a guard page between them
    EXPECT_TRUE(biwa::rt::DecommitGuest(*first, 0x2000));
    EXPECT_TRUE(biwa::rt::DecommitGuest(*second, 0x1000));
}

}  // namespace
