// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/memory_map.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <vector>

namespace {

using biwa::rt::kPermissionRead;
using biwa::rt::kPermissionWrite;
using biwa::rt::Mapping;
using biwa::rt::MemoryInfo;
using biwa::rt::MemoryMap;
using biwa::rt::MemoryProperties;
using biwa::rt::MemoryState;

constexpr biwa::rt::Region kSpace{0x10'0000'0000, 0x100'0000};
constexpr std::uint64_t kPage = 0x1000;
constexpr MemoryProperties kFree{};
constexpr MemoryProperties kHeap{.state = MemoryState::kNormal, .permission = kPermissionRead | kPermissionWrite};
constexpr MemoryProperties kStack{.state = MemoryState::kStack, .permission = kPermissionRead | kPermissionWrite};

std::vector<MemoryInfo> Blocks(std::initializer_list<MemoryInfo> blocks) { return blocks; }

TEST(MemoryMapTest, StartsFreeInOneBlock) {
    const MemoryMap map(kSpace);
    EXPECT_EQ(map.Query(kSpace.base + 0x12345), (MemoryInfo{kSpace.base, kSpace.size, kFree}));
    EXPECT_EQ(map.Query(kSpace.end() - 1), (MemoryInfo{kSpace.base, kSpace.size, kFree}));
}

// Horizon's answer for an address outside the address space, whichever side it is on.
TEST(MemoryMapTest, AnswersInaccessibleUpToTheEndOfTheRangeOutsideTheSpace) {
    const MemoryMap map(kSpace);
    const MemoryInfo outside{kSpace.end(), 0 - kSpace.end(), {.state = MemoryState::kInaccessible}};
    EXPECT_EQ(map.Query(kSpace.end()), outside);
    EXPECT_EQ(map.Query(kSpace.base - 1), outside);
    EXPECT_EQ(map.Query(0), outside);
    EXPECT_EQ(map.Query(~std::uint64_t{0}), outside);
}

TEST(MemoryMapTest, SplitsBlocksAndJoinsThemAgain) {
    MemoryMap map(kSpace);
    const std::uint64_t at = kSpace.base + (4 * kPage);
    ASSERT_TRUE(map.Set(at, 2 * kPage, kHeap, Mapping::kMap));
    EXPECT_EQ(map.Blocks(), Blocks({{kSpace.base, 4 * kPage, kFree},
                                    {at, 2 * kPage, kHeap},
                                    {at + (2 * kPage), kSpace.size - (6 * kPage), kFree}}));
    EXPECT_EQ(map.Query(at + kPage + 8), (MemoryInfo{at, 2 * kPage, kHeap}));
    ASSERT_TRUE(map.Set(at, 2 * kPage, kFree, Mapping::kUnmap));
    EXPECT_EQ(map.Blocks(), Blocks({{kSpace.base, kSpace.size, kFree}}));
}

// The heap grows into one block; a mapping of its own next to it stays a block of its own.
TEST(MemoryMapTest, JoinsEqualPagesUnlessAMappingStarts) {
    MemoryMap map(kSpace);
    ASSERT_TRUE(map.Set(kSpace.base, kPage, kHeap, Mapping::kMap));
    ASSERT_TRUE(map.Set(kSpace.base + kPage, kPage, kHeap));
    EXPECT_EQ(map.Query(kSpace.base), (MemoryInfo{kSpace.base, 2 * kPage, kHeap}));
    ASSERT_TRUE(map.Set(kSpace.base + (2 * kPage), kPage, kHeap, Mapping::kMap));
    EXPECT_EQ(map.Query(kSpace.base + (2 * kPage)), (MemoryInfo{kSpace.base + (2 * kPage), kPage, kHeap}));
    EXPECT_EQ(map.Query(kSpace.base), (MemoryInfo{kSpace.base, 2 * kPage, kHeap}));
}

// Two stacks side by side: protecting both keeps two blocks; unmapping one joins it to the free
// pages around it.
TEST(MemoryMapTest, KeepsMappingsApartWhenTheirPropertiesChange) {
    MemoryMap map(kSpace);
    const std::uint64_t at = kSpace.base + (8 * kPage);
    ASSERT_TRUE(map.Set(at, 2 * kPage, kStack, Mapping::kMap));
    ASSERT_TRUE(map.Set(at + (2 * kPage), 2 * kPage, kStack, Mapping::kMap));
    MemoryProperties read_only = kStack;
    read_only.permission = kPermissionRead;
    ASSERT_TRUE(map.Set(at, 4 * kPage, read_only));
    EXPECT_EQ(map.Query(at), (MemoryInfo{at, 2 * kPage, read_only}));
    EXPECT_EQ(map.Query(at + (2 * kPage)), (MemoryInfo{at + (2 * kPage), 2 * kPage, read_only}));
    ASSERT_TRUE(map.Set(at + (2 * kPage), 2 * kPage, kFree, Mapping::kUnmap));
    EXPECT_EQ(map.Query(at + (2 * kPage)), (MemoryInfo{at + (2 * kPage), kSpace.size - (10 * kPage), kFree}));
    ASSERT_TRUE(map.Set(at, 2 * kPage, kFree, Mapping::kUnmap));
    EXPECT_EQ(map.Blocks(), Blocks({{kSpace.base, kSpace.size, kFree}}));
}

// State, permission, attribute and both counts must all match.
TEST(MemoryMapTest, JoinsOnlyWhenEveryPropertyMatches) {
    MemoryProperties ipc = kHeap;
    ipc.ipc_count = 1;
    MemoryProperties device = kHeap;
    device.device_count = 1;
    MemoryProperties locked = kHeap;
    locked.attribute = biwa::rt::kAttributeLocked;
    MemoryProperties read_only = kHeap;
    read_only.permission = kPermissionRead;
    for (const MemoryProperties& other : {ipc, device, locked, read_only, kStack}) {
        MemoryMap pages(kSpace);
        ASSERT_TRUE(pages.Set(kSpace.base, 2 * kPage, kHeap, Mapping::kMap));
        ASSERT_TRUE(pages.Set(kSpace.base + kPage, kPage, other));
        EXPECT_EQ(pages.Query(kSpace.base), (MemoryInfo{kSpace.base, kPage, kHeap}));
        ASSERT_TRUE(pages.Set(kSpace.base + kPage, kPage, kHeap));
        EXPECT_EQ(pages.Query(kSpace.base), (MemoryInfo{kSpace.base, 2 * kPage, kHeap}));
    }
}

// Pages lent by svcMapMemory stay apart from the pages before them, even next to other lent pages;
// returned, they join their neighbours again, but a mapping that started there still starts there.
TEST(MemoryMapTest, KeepsLentPagesApartUntilTheyAreReturned) {
    MemoryMap map(kSpace);
    const std::uint64_t at = kSpace.base;
    MemoryProperties lent = kHeap;
    lent.permission = biwa::rt::kPermissionNone;
    lent.attribute = biwa::rt::kAttributeLocked;
    ASSERT_TRUE(map.Set(at, 4 * kPage, kHeap, Mapping::kMap));
    ASSERT_TRUE(map.Set(at + kPage, kPage, lent, Mapping::kLock));
    ASSERT_TRUE(map.Set(at + (2 * kPage), kPage, lent, Mapping::kLock));
    EXPECT_EQ(map.Query(at + kPage), (MemoryInfo{at + kPage, kPage, lent}));
    EXPECT_EQ(map.Query(at + (2 * kPage)), (MemoryInfo{at + (2 * kPage), kPage, lent}));
    ASSERT_TRUE(map.Set(at + kPage, 2 * kPage, kHeap, Mapping::kUnlock));
    EXPECT_EQ(map.Query(at + kPage), (MemoryInfo{at, 4 * kPage, kHeap}));

    ASSERT_TRUE(map.Set(at + (4 * kPage), 2 * kPage, kHeap, Mapping::kMap));
    ASSERT_TRUE(map.Set(at + (4 * kPage), kPage, lent, Mapping::kLock));
    ASSERT_TRUE(map.Set(at + (4 * kPage), kPage, kHeap, Mapping::kUnlock));
    EXPECT_EQ(map.Query(at), (MemoryInfo{at, 4 * kPage, kHeap}));
    EXPECT_EQ(map.Query(at + (4 * kPage)), (MemoryInfo{at + (4 * kPage), 2 * kPage, kHeap}));
}

TEST(MemoryMapTest, AnswersWhatEveryPageOfARangeShares) {
    MemoryMap map(kSpace);
    ASSERT_TRUE(map.Set(kSpace.base, 2 * kPage, kHeap, Mapping::kMap));
    ASSERT_TRUE(map.Set(kSpace.base + (2 * kPage), kPage, kHeap, Mapping::kMap));
    EXPECT_EQ(map.Uniform(kSpace.base, 3 * kPage), kHeap);  // two mappings, equal properties
    EXPECT_EQ(map.Uniform(kSpace.base + kPage, kPage), kHeap);
    EXPECT_EQ(map.Uniform(kSpace.base + (2 * kPage), 2 * kPage), std::nullopt);
    EXPECT_EQ(map.Uniform(kSpace.base + (4 * kPage), 4 * kPage), kFree);
    EXPECT_EQ(map.Uniform(kSpace.end() - kPage, 2 * kPage), std::nullopt);
}

// What Horizon lets each state do (Atmosphère's KMemoryState).
TEST(MemoryMapTest, KnowsWhatEachStateAllows) {
    using biwa::rt::KernelState;
    constexpr std::uint32_t kChanges = biwa::rt::kStateCanReprotect | biwa::rt::kStateCanAlias |
                                       biwa::rt::kStateCanChangeAttribute | biwa::rt::kStateCanPermissionLock;
    EXPECT_EQ(KernelState(MemoryState::kNormal) & kChanges, kChanges & ~biwa::rt::kStateCanPermissionLock);
    EXPECT_EQ(KernelState(MemoryState::kCodeData) & kChanges, kChanges);
    EXPECT_EQ(KernelState(MemoryState::kCode) & kChanges, 0U);
    EXPECT_EQ(KernelState(MemoryState::kStack) & kChanges, 0U);
    EXPECT_EQ(KernelState(MemoryState::kFree), 0U);
    EXPECT_EQ(KernelState(MemoryState::kNormal) & 0xFFU, 0x05U);
}

TEST(MemoryMapTest, RefusesRangesThatAreNotWholePagesInsideTheSpace) {
    MemoryMap map(kSpace);
    EXPECT_EQ(map.Set(kSpace.base, 0, kHeap).error().code(), biwa::Errc::kInvalidArgument);
    EXPECT_FALSE(map.Set(kSpace.base + 8, kPage, kHeap));
    EXPECT_FALSE(map.Set(kSpace.base, kPage + 8, kHeap));
    EXPECT_FALSE(map.Set(kSpace.end() - kPage, 2 * kPage, kHeap));
    EXPECT_FALSE(map.Set(kSpace.base - kPage, kPage, kHeap));
    EXPECT_EQ(map.Blocks(), Blocks({{kSpace.base, kSpace.size, kFree}}));
}

TEST(MemoryMapTest, ChecksPermissionsAcrossBlocks) {
    MemoryMap map(kSpace);
    ASSERT_TRUE(map.Set(kSpace.base, kPage, kHeap, Mapping::kMap));
    ASSERT_TRUE(map.Set(kSpace.base + kPage, kPage, kStack, Mapping::kMap));
    EXPECT_TRUE(map.HasPermission(kSpace.base + kPage - 8, 16, kPermissionWrite));
    EXPECT_TRUE(map.HasPermission(kSpace.base, 2 * kPage, kPermissionRead | kPermissionWrite));
    EXPECT_FALSE(map.HasPermission(kSpace.base + (2 * kPage) - 8, 16, kPermissionRead));
    EXPECT_FALSE(map.HasPermission(kSpace.base - 8, 16, kPermissionRead));
    EXPECT_FALSE(map.HasPermission(kSpace.base, 0, kPermissionRead));
}

// Room for a mapping between guard pages, inside a region, at the lowest address it fits.
TEST(MemoryMapTest, FindsFreePagesBetweenGuards) {
    MemoryMap map(kSpace);
    const biwa::rt::Region region{kSpace.base + (4 * kPage), 16 * kPage};
    EXPECT_EQ(map.FindFree(region, 2 * kPage, kPage), region.base + kPage);
    ASSERT_TRUE(map.Set(region.base + kPage, 2 * kPage, kStack, Mapping::kMap));
    EXPECT_EQ(map.FindFree(region, 2 * kPage, kPage), region.base + (4 * kPage));
    ASSERT_TRUE(map.Set(region.base + (6 * kPage), kPage, kStack, Mapping::kMap));
    EXPECT_EQ(map.FindFree(region, kPage, kPage), region.base + (4 * kPage));  // a guard page on each side
    EXPECT_EQ(map.FindFree(region, 2 * kPage, kPage), region.base + (8 * kPage));
    EXPECT_EQ(map.FindFree(region, 7 * kPage, kPage), region.base + (8 * kPage));
    EXPECT_EQ(map.FindFree(region, 8 * kPage, kPage), std::nullopt);  // past the region
    EXPECT_EQ(map.FindFree({kSpace.base, kSpace.size}, 2 * kPage, kPage), kSpace.base + kPage);
    EXPECT_EQ(map.FindFree({kSpace.base, kSpace.size}, 4 * kPage, kPage), region.base + (8 * kPage));
}

TEST(MemoryMapTest, SumsTheSizeOfAState) {
    MemoryMap map(kSpace);
    ASSERT_TRUE(map.Set(kSpace.base, kPage, kHeap, Mapping::kMap));
    ASSERT_TRUE(map.Set(kSpace.base + kPage, kPage, kStack, Mapping::kMap));
    ASSERT_TRUE(map.Set(kSpace.base + (4 * kPage), 3 * kPage, kHeap, Mapping::kMap));
    EXPECT_EQ(map.SizeOf(MemoryState::kNormal), 4 * kPage);
    EXPECT_EQ(map.SizeOf(MemoryState::kStack), kPage);
    EXPECT_EQ(map.SizeOf(MemoryState::kFree), kSpace.size - (5 * kPage));
}

}  // namespace
