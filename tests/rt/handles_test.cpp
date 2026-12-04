// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/handles.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace {

using biwa::rt::HandleTable;

struct Thing : biwa::rt::KernelObject {
    explicit Thing(int thing_value) : value(thing_value) {}
    int value;
};
struct Other : biwa::rt::KernelObject {};
// Notes, as it ends, how many handles the table has: that takes the table's lock.
struct Counting : biwa::rt::KernelObject {
    Counting(const HandleTable& handles, std::uint32_t& seen_count) : table(&handles), seen(&seen_count) {}
    ~Counting() override { *seen = table->count(); }
    Counting(const Counting&) = delete;
    Counting& operator=(const Counting&) = delete;
    Counting(Counting&&) = delete;
    Counting& operator=(Counting&&) = delete;
    const HandleTable* table;
    std::uint32_t* seen;
};

// A new handle, or 0 (no handle is) when the table is full.
std::uint32_t Added(HandleTable& table, std::shared_ptr<biwa::rt::KernelObject> object) {
    return table.Add(std::move(object)).value_or(0);
}

// Entries come from the top of the table, each handle with the next serial number.
TEST(HandleTableTest, NumbersHandlesAsHorizonDoes) {
    HandleTable table;
    EXPECT_EQ(table.size(), 1024U);
    EXPECT_EQ(table.Add(std::make_shared<Thing>(1)), 0x83FFU);
    EXPECT_EQ(table.Add(std::make_shared<Thing>(2)), 0x103FEU);
    HandleTable small(0x200);
    EXPECT_EQ(small.Add(std::make_shared<Thing>(3)), 0x81FFU);
    EXPECT_EQ(HandleTable(5000).size(), 1024U);
}

TEST(HandleTableTest, FindsTheObjectOfAHandle) {
    HandleTable table(8);
    const auto thing = std::make_shared<Thing>(7);
    const std::uint32_t handle = Added(table, thing);
    EXPECT_EQ(table.Get(handle), thing);
    EXPECT_EQ(table.Get<Thing>(handle)->value, 7);
    EXPECT_EQ(table.Get<Other>(handle), nullptr);
    EXPECT_EQ(table.Get(handle | 0x4000'0000), thing);  // the two top bits are not looked at
    EXPECT_EQ(table.Get(handle & 0x7FFF), nullptr);     // no serial
    EXPECT_EQ(table.Get(handle + 0x8000), nullptr);     // another serial
    EXPECT_EQ(table.Get((1U << 15) | 3), nullptr);      // an empty entry
    EXPECT_EQ(table.Get((1U << 15) | 8), nullptr);      // past the table
    EXPECT_EQ(table.Get(biwa::rt::kCurrentThreadHandle), nullptr);
    EXPECT_EQ(table.Get(0), nullptr);
}

// A closed handle's entry is the next one taken, with a new serial number: the old handle stays
// invalid.
TEST(HandleTableTest, ClosesHandlesAndReusesTheirEntries) {
    HandleTable table(8);
    const std::uint32_t first = Added(table, std::make_shared<Thing>(1));
    const std::uint32_t second = Added(table, std::make_shared<Thing>(2));
    EXPECT_EQ(table.count(), 2U);
    EXPECT_FALSE(table.Remove(first | 0x4000'0000));  // as pseudo-handles have: not closed
    EXPECT_TRUE(table.Remove(first));
    EXPECT_FALSE(table.Remove(first));
    EXPECT_EQ(table.Get(first), nullptr);
    EXPECT_EQ(table.count(), 1U);
    const std::uint32_t third = Added(table, std::make_shared<Thing>(3));
    EXPECT_EQ(third, (3U << 15) | 7);
    EXPECT_EQ(table.Get(first), nullptr);
    EXPECT_EQ(table.Get<Thing>(second)->value, 2);
}

// Clear closes every handle, and the objects end after the table's lock, as with Remove.
TEST(HandleTableTest, ClearsEveryHandle) {
    HandleTable table(4);
    std::uint32_t seen = 99;
    const std::uint32_t first = Added(table, std::make_shared<Thing>(1));
    EXPECT_NE(Added(table, std::make_shared<Counting>(table, seen)), 0U);
    table.Clear();
    EXPECT_EQ(seen, 0U);
    EXPECT_EQ(table.count(), 0U);
    EXPECT_EQ(table.Get(first), nullptr);
    for (int i = 0; i < 4; ++i) {
        EXPECT_NE(Added(table, std::make_shared<Other>()), 0U);
    }
    EXPECT_EQ(Added(table, std::make_shared<Other>()), 0U);
}

TEST(HandleTableTest, RunsOutOfHandles) {
    HandleTable table(2);
    EXPECT_TRUE(table.Add(std::make_shared<Thing>(1)));
    const std::uint32_t last = Added(table, std::make_shared<Thing>(2));
    EXPECT_FALSE(table.Add(std::make_shared<Thing>(3)));
    EXPECT_TRUE(table.Remove(last));
    EXPECT_TRUE(table.Add(std::make_shared<Thing>(4)));
}

// Serial numbers count to 0x7FFF and start again at 1, never 0.
TEST(HandleTableTest, WrapsSerialNumbers) {
    HandleTable table(1);
    std::uint32_t handle = 0;
    for (int i = 0; i < 0x7FFF; ++i) {
        handle = Added(table, std::make_shared<Other>());
        ASSERT_TRUE(table.Remove(handle));
    }
    EXPECT_EQ(handle, 0x7FFFU << 15);
    EXPECT_EQ(table.Add(std::make_shared<Other>()), 1U << 15);
}

}  // namespace
