// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Textures in GPU memory, laid out block-linear as Tegra X1's GPU reads them: GOBs of 64 bytes by
// 8 rows, stacked 2^n tall (and, for a 3D texture's slices, 2^m deep) into blocks, blocks side by
// side across a row, rows of blocks down a slice of blocks; a compressed format's rows are rows of
// its blocks. Each layer is its levels in turn; each smaller level fits its own block height (and
// depth) from level 0's. (docs/notes/nvn-abi.md)
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace biwa::gpu {

inline constexpr std::uint64_t kGobWidth = 64;  // bytes
inline constexpr std::uint64_t kGobHeight = 8;  // rows
inline constexpr std::uint64_t kGobSize = kGobWidth * kGobHeight;

struct BlockLinear {
    std::uint32_t width = 1;  // level 0's texels
    std::uint32_t height = 1;
    std::uint32_t levels = 1;
    std::uint32_t layers = 1;
    std::uint32_t block = 1;        // a format block's texels each way: 4 for BC formats
    std::uint32_t bytes = 4;        // a format block's bytes
    std::uint8_t block_height = 0;  // level 0's blocks' height in GOBs, log2
    std::uint32_t depth = 1;        // a 3D texture's slices at level 0 (its layers are 1)
    std::uint8_t block_depth = 0;   // level 0's blocks' depth in GOBs (slices), log2
    std::uint32_t block_down = 0;   // a format block's texels down, if not `block` (ASTC's 5 x 4, say)
    bool operator==(const BlockLinear&) const = default;
};

// A format block's texels down.
constexpr std::uint32_t BlockDown(const BlockLinear& texture) {
    return texture.block_down != 0 ? texture.block_down : texture.block;
}

struct LevelLayout {
    std::uint64_t offset = 0;  // from the layer's start
    std::uint64_t size = 0;
    std::uint32_t columns = 0;  // format blocks across
    std::uint32_t rows = 0;     // format blocks down
    std::uint8_t block_height = 0;
    std::uint32_t slices = 1;  // a 3D texture's
    std::uint8_t block_depth = 0;
};
struct Layout {
    std::vector<LevelLayout> levels;
    std::uint64_t layer_stride = 0;  // a whole number of level 0's blocks, with more than one layer
    std::uint64_t size = 0;          // every layer
};

// The block height (log2 GOBs) for `rows` rows of format blocks: the largest of `start`'s halvings
// that the rows more than half fill. The block depth for `slices` slices: the same, a GOB a slice.
std::uint8_t FitBlockHeight(std::uint8_t start, std::uint64_t rows);
std::uint8_t FitBlockDepth(std::uint8_t start, std::uint64_t slices);
Layout LayoutOf(const BlockLinear& texture);
// Byte (x, y) of a GOB: its offset within the GOB.
std::uint64_t GobOffset(std::uint64_t x, std::uint64_t y);
// One level of one layer, from the texture's whole storage (`tiled`, laid out as `layout`) into
// `linear`: its rows of format blocks, each `columns * bytes` bytes, one after another, slice after
// slice. False when `tiled` or `linear` is too small.
bool Untile(const BlockLinear& texture, const Layout& layout, std::uint32_t level, std::uint32_t layer,
            std::span<const std::byte> tiled, std::span<std::byte> linear);

// A box of one level of one layer, in format blocks.
struct Region {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t z = 0;  // a 3D texture's slice
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 1;
};
// The same for a region: `linear` is its rows, of `region.width * bytes` bytes. False when the
// region is past the level too.
bool Untile(const BlockLinear& texture, const Layout& layout, std::uint32_t level, std::uint32_t layer,
            const Region& region, std::span<const std::byte> tiled, std::span<std::byte> linear);
// The other way, for a region: from `linear` (its rows of `region.width * bytes` bytes, slice after
// slice) into the texture's storage. False when the region is past the level, or `tiled` or
// `linear` too small.
bool Tile(const BlockLinear& texture, const Layout& layout, std::uint32_t level, std::uint32_t layer,
          const Region& region, std::span<const std::byte> linear, std::span<std::byte> tiled);

}  // namespace biwa::gpu
