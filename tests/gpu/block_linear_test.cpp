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

// A 3D texture's slices: within a block, a GOB apart (after the GOBs of its height); the slices of
// the next block deep a whole slice of blocks on. Smaller levels fit their own block depth.
TEST(BlockLinearTest, UntilesSlicesOf3DTextures) {
    const BlockLinear texture{.width = 16, .height = 8, .levels = 2, .depth = 4, .block_depth = 1};
    const biwa::gpu::Layout layout = biwa::gpu::LayoutOf(texture);
    ASSERT_EQ(layout.levels.size(), 2U);
    EXPECT_EQ(layout.levels[0].slices, 4U);
    EXPECT_EQ(layout.levels[0].size, 512U * 4);  // one GOB a slice, blocks 2 deep
    EXPECT_EQ(layout.levels[1].slices, 2U);
    EXPECT_EQ(layout.levels[1].block_depth, 1U);
    EXPECT_EQ(layout.levels[1].size, 512U * 2);
    const std::vector<std::byte> tiled = Counting(layout.size);
    std::vector<std::byte> linear(std::size_t{64} * 8 * 4);
    ASSERT_TRUE(biwa::gpu::Untile(texture, layout, 0, 0, tiled, linear));
    EXPECT_EQ(linear[(std::size_t{64} * 8) + 16], tiled[512 + 32]);               // slice 1: the block's second GOB
    EXPECT_EQ(linear[std::size_t{64} * 8 * 2], tiled[1024]);                      // slice 2: the next block deep
    EXPECT_EQ(linear[(std::size_t{64} * 8 * 3) + 64 + 1], tiled[1536 + 16 + 1]);  // slice 3, row 1
    // Blocks 4 GOBs tall and 2 deep: across, the next block is 4 x 2 GOBs on.
    const BlockLinear tall{.width = 32, .height = 32, .block_height = 2, .depth = 2, .block_depth = 1};
    const biwa::gpu::Layout tall_layout = biwa::gpu::LayoutOf(tall);
    const std::vector<std::byte> tall_tiled = Counting(tall_layout.size);
    std::vector<std::byte> tall_linear(std::size_t{128} * 32 * 2);
    ASSERT_TRUE(biwa::gpu::Untile(tall, tall_layout, 0, 0, tall_tiled, tall_linear));
    EXPECT_EQ(tall_linear[64], tall_tiled[std::size_t{512} * 4 * 2]);                 // row 0, byte 64
    EXPECT_EQ(tall_linear[std::size_t{128} * 32], tall_tiled[std::size_t{512} * 4]);  // slice 1
    EXPECT_EQ(tall_linear[std::size_t{8} * 128], tall_tiled[512]);                    // row 8
}

// Tiling a region then untiling the level gives the region back where it was, and the rest as
// it was.
TEST(BlockLinearTest, TilesRegions) {
    const BlockLinear texture{.width = 40, .height = 20, .levels = 2, .block_height = 1, .depth = 3, .block_depth = 1};
    const biwa::gpu::Layout layout = biwa::gpu::LayoutOf(texture);
    std::vector<std::byte> tiled(layout.size);
    const biwa::gpu::Region region{.x = 3, .y = 5, .z = 1, .width = 30, .height = 11, .depth = 2};
    const std::vector<std::byte> source = Counting(std::size_t{30} * 4 * 11 * 2);
    ASSERT_TRUE(biwa::gpu::Tile(texture, layout, 0, 0, region, source, tiled));
    std::vector<std::byte> linear(std::size_t{40} * 4 * 20 * 3);
    ASSERT_TRUE(biwa::gpu::Untile(texture, layout, 0, 0, tiled, linear));
    for (std::size_t z = 0; z < 3; ++z) {
        for (std::size_t y = 0; y < 20; ++y) {
            for (std::size_t x = 0; x < std::size_t{40} * 4; ++x) {
                const bool inside = z >= 1 && y >= 5 && y < 16 && x >= 12 && x < 132;
                const std::byte expected =
                    inside ? source[((((z - 1) * 11) + (y - 5)) * 120) + (x - 12)] : std::byte{0};
                ASSERT_EQ(linear[(((z * 20) + y) * 160) + x], expected) << x << ", " << y << ", " << z;
            }
        }
    }
    std::vector<std::byte> back(source.size());
    ASSERT_TRUE(biwa::gpu::Untile(texture, layout, 0, 0, region, tiled, back));
    EXPECT_EQ(back, source);
    EXPECT_FALSE(biwa::gpu::Untile(texture, layout, 0, 0, {.x = 11, .width = 30, .height = 1}, tiled, back));
    EXPECT_FALSE(biwa::gpu::Tile(texture, layout, 0, 0, {.x = 11, .width = 30, .height = 1}, source, tiled));
    EXPECT_FALSE(biwa::gpu::Tile(texture, layout, 1, 0, {.z = 1, .width = 1, .height = 1, .depth = 1}, source, tiled));
}

}  // namespace
