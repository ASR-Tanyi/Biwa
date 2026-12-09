// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/gpu/block_linear.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace {

using biwa::gpu::BlockLinear;

std::vector<std::byte> Counting(std::size_t size) {
    std::vector<std::byte> bytes(size);
    for (std::size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<std::byte>(i % 251);  // a prime: no two of 251 bytes alike
    }
    return bytes;
}

// A GOB's bytes: rows in pairs, each row in 16-byte quarters, its 32-byte halves 256 bytes apart.
TEST(BlockLinearTest, PlacesBytesWithinAGob) {
    EXPECT_EQ(biwa::gpu::GobOffset(0, 0), 0U);
    EXPECT_EQ(biwa::gpu::GobOffset(0, 1), 16U);
    EXPECT_EQ(biwa::gpu::GobOffset(16, 0), 32U);
    EXPECT_EQ(biwa::gpu::GobOffset(0, 2), 64U);
    EXPECT_EQ(biwa::gpu::GobOffset(32, 0), 256U);
    EXPECT_EQ(biwa::gpu::GobOffset(15, 7), 223U);
    EXPECT_EQ(biwa::gpu::GobOffset(63, 7), 511U);
}

// Level 0 at the package's block height, smaller levels at their own; layers whole blocks apart.
TEST(BlockLinearTest, LaysOutLevelsAndLayers) {
    const BlockLinear texture{.width = 64, .height = 64, .levels = 7, .layers = 6, .block_height = 3};
    const biwa::gpu::Layout layout = biwa::gpu::LayoutOf(texture);
    ASSERT_EQ(layout.levels.size(), 7U);
    EXPECT_EQ(layout.levels[0].size, 256U * 64);   // 4 GOBs across, 8 down: one block of 8
    EXPECT_EQ(layout.levels[1].block_height, 2U);  // 32 rows: 4 GOBs
    EXPECT_EQ(layout.levels[1].offset, 256U * 64);
    EXPECT_EQ(layout.levels[1].size, 128U * 32);
    EXPECT_EQ(layout.levels[6].block_height, 0U);
    EXPECT_EQ(layout.levels[6].size, 512U);  // 1 x 1: one GOB
    EXPECT_EQ(layout.layer_stride % (512U << 3), 0U);
    EXPECT_EQ(layout.size, layout.layer_stride * 6);
    // BC1: 4 x 4 texels in 8 bytes; 64 x 64 is 16 x 16 blocks, 128 bytes a row.
    const biwa::gpu::Layout compressed =
        biwa::gpu::LayoutOf({.width = 64, .height = 64, .block = 4, .bytes = 8, .block_height = 1});
    EXPECT_EQ(compressed.levels[0].columns, 16U);
    EXPECT_EQ(compressed.levels[0].rows, 16U);
    EXPECT_EQ(compressed.size, 128U * 16);
}

// One GOB (16 x 8 RGBA8): rows of 64 bytes from their pieces.
TEST(BlockLinearTest, UntilesAGob) {
    const BlockLinear texture{.width = 16, .height = 8};
    const biwa::gpu::Layout layout = biwa::gpu::LayoutOf(texture);
    const std::vector<std::byte> tiled = Counting(layout.size);
    std::vector<std::byte> linear(std::size_t{64} * 8);
    ASSERT_TRUE(biwa::gpu::Untile(texture, layout, 0, 0, tiled, linear));
    EXPECT_EQ(linear[16], tiled[32]);   // row 0, byte 16
    EXPECT_EQ(linear[64], tiled[16]);   // row 1, byte 0
    EXPECT_EQ(linear[32], tiled[256]);  // row 0, byte 32
    EXPECT_EQ(linear[(7 * 64) + 63], tiled[511]);
}

// 32 x 32 RGBA8 two GOBs tall a block: across, the next block; down, the next GOB, then the next
// row of blocks. A layer's level 1 starts after its level 0.
TEST(BlockLinearTest, UntilesBlocksLevelsAndLayers) {
    const BlockLinear texture{.width = 32, .height = 32, .levels = 2, .layers = 2, .block_height = 1};
    const biwa::gpu::Layout layout = biwa::gpu::LayoutOf(texture);
    const std::vector<std::byte> tiled = Counting(layout.size);
    std::vector<std::byte> linear(std::size_t{128} * 32);
    ASSERT_TRUE(biwa::gpu::Untile(texture, layout, 0, 0, tiled, linear));
    EXPECT_EQ(linear[64], tiled[1024]);                                      // row 0, byte 64: the next block
    EXPECT_EQ(linear[std::size_t{8} * 128], tiled[512]);                     // row 8: the block's second GOB
    EXPECT_EQ(linear[std::size_t{16} * 128], tiled[std::size_t{2} * 1024]);  // row 16: the next row of blocks
    ASSERT_TRUE(biwa::gpu::Untile(texture, layout, 1, 1, tiled, linear));
    EXPECT_EQ(linear[0], tiled[layout.layer_stride + layout.levels[1].offset]);
    EXPECT_FALSE(biwa::gpu::Untile(texture, layout, 2, 0, tiled, linear));
    EXPECT_FALSE(biwa::gpu::Untile(texture, layout, 0, 0, std::vector<std::byte>(16), linear));
}

}  // namespace
