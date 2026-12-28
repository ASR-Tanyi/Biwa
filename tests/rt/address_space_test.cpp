// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// A test program of its own: the window is the process's, and in builds with AddressSanitizer it
// sets biwa_guest_offset, which other tests set too.

#include "biwa/rt/address_space.h"

#include <gtest/gtest.h>

#include <cstring>
#include <optional>

#include "biwa/a64/a64_sem.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

using biwa::platform::kPageSize;
using biwa::platform::Protection;
using biwa::rt::kHeapRegion;

TEST(AddressSpaceTest, ReservesTheWindowBeforeMainOnWindows) {
    const biwa::Result<std::byte*> window = biwa::rt::GuestWindow();
    ASSERT_TRUE(window) << window.error();
#ifdef _WIN32
    EXPECT_TRUE(biwa::rt::WindowReservedBeforeMain());
    // Without high-entropy ASLR, which would start the process's first allocations anywhere in its
    // first TiB, at times inside the window, before the TLS callback could reserve it.
    const auto* image = reinterpret_cast<const std::byte*>(GetModuleHandleW(nullptr));
    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, image, sizeof dos);
    IMAGE_NT_HEADERS64 nt{};
    std::memcpy(&nt, image + dos.e_lfanew, sizeof nt);
    EXPECT_EQ(nt.OptionalHeader.DllCharacteristics & IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA, 0);
    EXPECT_NE(nt.OptionalHeader.DllCharacteristics & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE, 0);
#endif
#ifndef BIWA_GUEST_OFFSET
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(*window), biwa::rt::kWindow.base);
#endif
    EXPECT_EQ(biwa::rt::GuestWindow().value_or(nullptr), *window);  // once
}

// Guest addresses reach committed pages through the accessors; decommitted ones come back empty.
TEST(AddressSpaceTest, CommitsGuestPages) {
    const std::uint64_t page = kHeapRegion.base + (3 * kPageSize);
    ASSERT_TRUE(biwa::rt::CommitGuest(page, 2 * kPageSize, Protection::kReadWrite));
    sem_write(page + 8, 8, 0x1122334455667788);
    sem_write(page + kPageSize, 4, 7);
    EXPECT_EQ(sem_read(page + 8, 8), 0x1122334455667788U);
    ASSERT_TRUE(biwa::rt::ProtectGuest(page, kPageSize, Protection::kRead));
    EXPECT_EQ(sem_read(page + 8, 8), 0x1122334455667788U);
    ASSERT_TRUE(biwa::rt::DecommitGuest(page, kPageSize));
    ASSERT_TRUE(biwa::rt::CommitGuest(page, kPageSize, Protection::kReadWrite));
    EXPECT_EQ(sem_read(page + 8, 8), 0U);
    EXPECT_EQ(sem_read(page + kPageSize, 4), 7U);
    EXPECT_TRUE(biwa::rt::DecommitGuest(page, 2 * kPageSize));
}

// A block of the heap that the GPU has: its pages stay, cleared when the game gives them up.
TEST(AddressSpaceTest, HoldsBlocksOfTheHeap) {
    using biwa::rt::HoldHeap;
    using biwa::rt::kHeapBlock;
    const std::uint64_t block = kHeapRegion.base + (5 * kHeapBlock);
    EXPECT_EQ(HoldHeap(block - kPageSize, 2 * kPageSize), std::nullopt);  // in two
    EXPECT_EQ(HoldHeap(kHeapRegion.base - kPageSize, kPageSize), std::nullopt);
    EXPECT_EQ(HoldHeap(kHeapRegion.end() - kPageSize, 2 * kPageSize), std::nullopt);
    const std::uint64_t start = block - (2 * kPageSize);  // the game's memory: from the block before
    ASSERT_TRUE(biwa::rt::CommitGuest(start, 4 * kPageSize, Protection::kReadWrite));
    for (std::uint64_t page = 0; page < 4; ++page) {
        sem_write(start + (page * kPageSize), 8, page + 1);
    }
    const biwa::rt::Region held = HoldHeap(block + kPageSize, kPageSize).value_or(biwa::rt::Region{});
    EXPECT_EQ(held.base, block);
    EXPECT_EQ(held.size, kHeapBlock);
    EXPECT_EQ(sem_read(block, 8), 3U);
    sem_write(held.end() - 8, 8, 9);  // what the game has not mapped of it is there too
    ASSERT_TRUE(biwa::rt::ProtectGuest(start, 4 * kPageSize, Protection::kRead));
    sem_write(block + 8, 8, 5);
    ASSERT_TRUE(biwa::rt::DecommitGuest(start, 3 * kPageSize));
    EXPECT_EQ(sem_read(block, 8), 0U);  // still there, but cleared
    EXPECT_EQ(sem_read(block + 8, 8), 0U);
    EXPECT_EQ(sem_read(block + kPageSize, 8), 4U);
    ASSERT_TRUE(biwa::rt::CommitGuest(start, 3 * kPageSize, Protection::kReadWrite));
    EXPECT_EQ(sem_read(start, 8), 0U);
    EXPECT_EQ(sem_read(held.end() - 8, 8), 9U);
    ASSERT_TRUE(biwa::rt::DecommitGuest(start, kHeapBlock));
}

TEST(AddressSpaceTest, RefusesAddressesOutsideTheWindow) {
    EXPECT_EQ(biwa::rt::CommitGuest(biwa::rt::kWindow.end(), kPageSize, Protection::kRead).error().code(),
              biwa::Errc::kInvalidArgument);
    EXPECT_FALSE(biwa::rt::CommitGuest(biwa::rt::kWindow.end() - kPageSize, 2 * kPageSize, Protection::kRead));
    EXPECT_FALSE(biwa::rt::CommitGuest(0, kPageSize, Protection::kRead));
}

}  // namespace
