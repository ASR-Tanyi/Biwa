// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Textures in GPU memory, laid out block-linear as Tegra X1's GPU reads them: GOBs of 64 bytes by
// 8 rows, stacked 2^n tall into blocks, blocks side by side across a row; a compressed format's rows
// are rows of its blocks. Each layer is its levels in turn; each smaller level fits its own block
// height from level 0's. (docs/notes/nvn-abi.md)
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
};

struct LevelLayout {
    std::uint64_t offset = 0;  // from the layer's start
    std::uint64_t size = 0;
    std::uint32_t columns = 0;  // format blocks across
    std::uint32_t rows = 0;     // format blocks down
    std::uint8_t block_height = 0;
};
struct Layout {
    std::vector<LevelLayout> levels;
    std::uint64_t layer_stride = 0;  // a whole number of level 0's blocks, with more than one layer
    std::uint64_t size = 0;          // every layer
};

// The block height (log2 GOBs) for `rows` rows of format blocks: the largest of `start`'s halvings
// that the rows more than half fill.
std::uint8_t FitBlockHeight(std::uint8_t start, std::uint64_t rows);
Layout LayoutOf(const BlockLinear& texture);
// Byte (x, y) of a GOB: its offset within the GOB.
std::uint64_t GobOffset(std::uint64_t x, std::uint64_t y);
// One level of one layer, from the texture's whole storage (`tiled`, laid out as `layout`) into
// `linear`: its rows of format blocks, each `columns * bytes` bytes, one after another. False when
// `tiled` or `linear` is too small.
bool Untile(const BlockLinear& texture, const Layout& layout, std::uint32_t level, std::uint32_t layer,
            std::span<const std::byte> tiled, std::span<std::byte> linear);

}  // namespace biwa::gpu
