// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/platform/virtual_memory.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {

using biwa::platform::kPageSize;
using biwa::platform::Protection;

TEST(VirtualMemoryTest, CommitsDecommitsAndProtectsPagesOfAReservation) {
    constexpr std::size_t kSize = 64 * kPageSize;
    const biwa::Result<std::byte*> base = biwa::platform::Reserve(nullptr, kSize);
    ASSERT_TRUE(base) << base.error();
    std::byte* const page = *base + (8 * kPageSize);
    ASSERT_TRUE(biwa::platform::Commit(page, 2 * kPageSize, Protection::kReadWrite));
    EXPECT_EQ(page[0], std::byte{0});
    std::memset(page, 0x5A, 2 * kPageSize);
    // Committing again keeps the contents; read-only still reads.
    ASSERT_TRUE(biwa::platform::Commit(page, kPageSize, Protection::kRead));
    EXPECT_EQ(page[kPageSize - 1], std::byte{0x5A});
    ASSERT_TRUE(biwa::platform::Protect(page, kPageSize, Protection::kReadWrite));
    page[0] = std::byte{1};
    // Decommitted pages come back as zero; their neighbours keep theirs.
    ASSERT_TRUE(biwa::platform::Decommit(page, kPageSize));
    ASSERT_TRUE(biwa::platform::Commit(page, kPageSize, Protection::kReadWrite));
    EXPECT_EQ(page[0], std::byte{0});
    EXPECT_EQ(page[kPageSize], std::byte{0x5A});
    EXPECT_TRUE(biwa::platform::Release(*base, kSize));
}

TEST(VirtualMemoryTest, ReservesAtAnAddressOnlyWhereNothingIs) {
    constexpr std::size_t kSize = 16 * kPageSize;
    const biwa::Result<std::byte*> first = biwa::platform::Reserve(nullptr, kSize);
    ASSERT_TRUE(first) << first.error();
    const biwa::Result<std::byte*> again = biwa::platform::Reserve(*first, kSize);
    ASSERT_FALSE(again);
    EXPECT_EQ(again.error().code(), biwa::Errc::kIo);
    ASSERT_TRUE(biwa::platform::Release(*first, kSize));
    const biwa::Result<std::byte*> there = biwa::platform::Reserve(*first, kSize);
    ASSERT_TRUE(there) << there.error();
    EXPECT_EQ(*there, *first);
    EXPECT_TRUE(biwa::platform::Release(*there, kSize));
}

TEST(VirtualMemoryTest, RefusesPartPages) {
    EXPECT_EQ(biwa::platform::Reserve(nullptr, kPageSize + 1).error().code(), biwa::Errc::kInvalidArgument);
    auto* const odd = reinterpret_cast<std::byte*>(std::uintptr_t{kPageSize} + 8);  // NOLINT(performance-no-int-to-ptr)
    EXPECT_EQ(biwa::platform::Commit(odd, kPageSize, Protection::kRead).error().code(), biwa::Errc::kInvalidArgument);
}

}  // namespace
