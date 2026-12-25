// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/gpu/block_linear.h"

#include <algorithm>
#include <cstring>

namespace biwa::gpu {
namespace {

std::uint64_t AlignUp(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}
std::uint64_t Blocks(std::uint64_t texels, std::uint32_t block) { return (texels + block - 1) / block; }

}  // namespace

std::uint8_t FitBlockDepth(std::uint8_t start, std::uint64_t slices) {
    std::uint8_t depth = start;
    while (depth > 0 && slices <= (std::uint64_t{1} << (depth - 1))) {
        --depth;
    }
    return depth;
}
std::uint8_t FitBlockHeight(std::uint8_t start, std::uint64_t rows) {
    return FitBlockDepth(start, (rows + kGobHeight - 1) / kGobHeight);
}

Layout LayoutOf(const BlockLinear& texture) {
    Layout layout;
    std::uint64_t layer = 0;
    for (std::uint32_t level = 0; level < std::max(texture.levels, 1U); ++level) {
        const std::uint64_t columns = Blocks(std::max<std::uint64_t>(texture.width >> level, 1), texture.block);
        const std::uint64_t rows = Blocks(std::max<std::uint64_t>(texture.height >> level, 1), BlockDown(texture));
        const std::uint64_t slices = std::max<std::uint64_t>(texture.depth >> level, 1);
        const std::uint8_t block_height =
            level == 0 ? texture.block_height : FitBlockHeight(texture.block_height, rows);
        const std::uint8_t block_depth = level == 0 ? texture.block_depth : FitBlockDepth(texture.block_depth, slices);
        const std::uint64_t size = AlignUp(columns * texture.bytes, kGobWidth) *
                                   AlignUp(rows, kGobHeight << block_height) *
                                   AlignUp(slices, std::uint64_t{1} << block_depth);
        layout.levels.push_back({.offset = layer,
                                 .size = size,
                                 .columns = static_cast<std::uint32_t>(columns),
                                 .rows = static_cast<std::uint32_t>(rows),
                                 .block_height = block_height,
                                 .slices = static_cast<std::uint32_t>(slices),
                                 .block_depth = block_depth});
        layer += size;
    }
    const std::uint64_t layers = std::max(texture.layers, 1U);
    layout.layer_stride = layers > 1 ? AlignUp(layer, kGobSize << texture.block_height) : layer;
    layout.size = layout.layer_stride * layers;
    return layout;
}

// Within a GOB: 32-byte halves of each row are 256 bytes apart; pairs of rows 64; 16-byte quarters
// of a half 32; the two rows of a pair 16.
std::uint64_t GobOffset(std::uint64_t x, std::uint64_t y) {
    return ((x % 64) / 32 * 256) + ((y % 8) / 2 * 64) + ((x % 32) / 16 * 32) + ((y % 2) * 16) + (x % 16);
}

namespace {

// Copies `region` of one level of one layer between `tiled` and `linear`, whichever way.
template <bool kToTiled>
bool Copy(const BlockLinear& texture, const Layout& layout, std::uint32_t level, std::uint32_t layer,
          const Region& region, std::span<const std::byte> from, std::span<std::byte> to) {
    if (level >= layout.levels.size() || layer >= std::max(texture.layers, 1U)) {
        return false;
    }
    const LevelLayout& at = layout.levels[level];
    if (region.x > at.columns || region.width > at.columns - region.x || region.y > at.rows ||
        region.height > at.rows - region.y || region.z > at.slices || region.depth > at.slices - region.z) {
        return false;
    }
    const std::uint64_t level_row_bytes = std::uint64_t{at.columns} * texture.bytes;
    const std::uint64_t row_bytes = std::uint64_t{region.width} * texture.bytes;
    const std::uint64_t base = (layout.layer_stride * layer) + at.offset;
    const std::uint64_t linear_size = row_bytes * region.height * region.depth;
    const std::uint64_t tiled_size = kToTiled ? to.size() : from.size();
    if ((kToTiled ? from.size() : to.size()) < linear_size || tiled_size < base + at.size) {
        return false;
    }
    const std::uint64_t gobs_across = (level_row_bytes + kGobWidth - 1) / kGobWidth;
    const std::uint64_t block_gobs = std::uint64_t{1} << at.block_height;
    const std::uint64_t block_slices = std::uint64_t{1} << at.block_depth;
    const std::uint64_t block_size = kGobSize * block_gobs * block_slices;
    const std::uint64_t slice_size = (at.rows + (kGobHeight * block_gobs) - 1) / (kGobHeight * block_gobs) *
                                     gobs_across * block_size;  // a slice of blocks
    for (std::uint64_t z = region.z; z < std::uint64_t{region.z} + region.depth; ++z) {
        const std::uint64_t slice = base + (z / block_slices * slice_size) + (z % block_slices * kGobSize * block_gobs);
        for (std::uint64_t y = region.y; y < std::uint64_t{region.y} + region.height; ++y) {
            const std::uint64_t row = slice + (y / (kGobHeight * block_gobs) * gobs_across * block_size) +
                                      ((y / kGobHeight) % block_gobs * kGobSize);
            const std::uint64_t linear_row = (((z - region.z) * region.height) + (y - region.y)) * row_bytes;
            const std::uint64_t first = std::uint64_t{region.x} * texture.bytes;
            for (std::uint64_t x = first; x < first + row_bytes;) {
                const std::uint64_t run = std::min<std::uint64_t>(16 - (x % 16), first + row_bytes - x);
                const std::uint64_t tiled_at = row + (x / kGobWidth * block_size) + GobOffset(x, y);
                const std::uint64_t linear_at = linear_row + (x - first);
                if constexpr (kToTiled) {
                    std::memcpy(to.data() + tiled_at, from.data() + linear_at, run);
                } else {
                    std::memcpy(to.data() + linear_at, from.data() + tiled_at, run);
                }
                x += run;
            }
        }
    }
    return true;
}

}  // namespace

bool Untile(const BlockLinear& texture, const Layout& layout, std::uint32_t level, std::uint32_t layer,
            std::span<const std::byte> tiled, std::span<std::byte> linear) {
    if (level >= layout.levels.size()) {
        return false;
    }
    const LevelLayout& at = layout.levels[level];
    return Copy<false>(texture, layout, level, layer, {.width = at.columns, .height = at.rows, .depth = at.slices},
                       tiled, linear);
}

bool Untile(const BlockLinear& texture, const Layout& layout, std::uint32_t level, std::uint32_t layer,
            const Region& region, std::span<const std::byte> tiled, std::span<std::byte> linear) {
    return Copy<false>(texture, layout, level, layer, region, tiled, linear);
}

bool Tile(const BlockLinear& texture, const Layout& layout, std::uint32_t level, std::uint32_t layer,
          const Region& region, std::span<const std::byte> linear, std::span<std::byte> tiled) {
    return Copy<true>(texture, layout, level, layer, region, linear, tiled);
}

}  // namespace biwa::gpu
