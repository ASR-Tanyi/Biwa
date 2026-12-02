// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// A test program of its own: the window is the process's, and in builds with AddressSanitizer it
// sets biwa_guest_offset, which other tests set too.

#include "biwa/rt/address_space.h"

#include <gtest/gtest.h>

#include "biwa/a64/a64_sem.h"

namespace {

using biwa::platform::kPageSize;
using biwa::platform::Protection;
using biwa::rt::kHeapRegion;

TEST(AddressSpaceTest, ReservesTheWindowBeforeMainOnWindows) {
    const biwa::Result<std::byte*> window = biwa::rt::GuestWindow();
    ASSERT_TRUE(window) << window.error();
#ifdef _WIN32
    EXPECT_TRUE(biwa::rt::WindowReservedBeforeMain());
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

TEST(AddressSpaceTest, RefusesAddressesOutsideTheWindow) {
    EXPECT_EQ(biwa::rt::CommitGuest(biwa::rt::kWindow.end(), kPageSize, Protection::kRead).error().code(),
              biwa::Errc::kInvalidArgument);
    EXPECT_FALSE(biwa::rt::CommitGuest(biwa::rt::kWindow.end() - kPageSize, 2 * kPageSize, Protection::kRead));
    EXPECT_FALSE(biwa::rt::CommitGuest(0, kPageSize, Protection::kRead));
}

}  // namespace
