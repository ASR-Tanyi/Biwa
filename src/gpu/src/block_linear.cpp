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

std::uint8_t FitBlockHeight(std::uint8_t start, std::uint64_t rows) {
    const std::uint64_t gobs = (rows + kGobHeight - 1) / kGobHeight;
    std::uint8_t height = start;
    while (height > 0 && gobs <= (std::uint64_t{1} << (height - 1))) {
        --height;
    }
    return height;
}

Layout LayoutOf(const BlockLinear& texture) {
    Layout layout;
    std::uint64_t layer = 0;
    for (std::uint32_t level = 0; level < std::max(texture.levels, 1U); ++level) {
        const std::uint64_t columns = Blocks(std::max<std::uint64_t>(texture.width >> level, 1), texture.block);
        const std::uint64_t rows = Blocks(std::max<std::uint64_t>(texture.height >> level, 1), texture.block);
        const std::uint8_t block_height =
            level == 0 ? texture.block_height : FitBlockHeight(texture.block_height, rows);
        const std::uint64_t size =
            AlignUp(columns * texture.bytes, kGobWidth) * AlignUp(rows, kGobHeight << block_height);
        layout.levels.push_back({.offset = layer,
                                 .size = size,
                                 .columns = static_cast<std::uint32_t>(columns),
                                 .rows = static_cast<std::uint32_t>(rows),
                                 .block_height = block_height});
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

bool Untile(const BlockLinear& texture, const Layout& layout, std::uint32_t level, std::uint32_t layer,
            std::span<const std::byte> tiled, std::span<std::byte> linear) {
    if (level >= layout.levels.size() || layer >= std::max(texture.layers, 1U)) {
        return false;
    }
    const LevelLayout& at = layout.levels[level];
    const std::uint64_t row_bytes = std::uint64_t{at.columns} * texture.bytes;
    const std::uint64_t base = (layout.layer_stride * layer) + at.offset;
    if (linear.size() < row_bytes * at.rows || tiled.size() < base + at.size) {
        return false;
    }
    const std::uint64_t gobs_across = (row_bytes + kGobWidth - 1) / kGobWidth;
    const std::uint64_t block_gobs = std::uint64_t{1} << at.block_height;
    const std::uint64_t block_size = kGobSize * block_gobs;
    for (std::uint64_t y = 0; y < at.rows; ++y) {
        const std::uint64_t row = base + (y / (kGobHeight * block_gobs) * gobs_across * block_size) +
                                  ((y / kGobHeight) % block_gobs * kGobSize);
        for (std::uint64_t x = 0; x < row_bytes;) {
            const std::uint64_t run = std::min<std::uint64_t>(16 - (x % 16), row_bytes - x);
            const std::uint64_t from = row + (x / kGobWidth * block_size) + GobOffset(x, y);
            std::memcpy(linear.data() + (y * row_bytes) + x, tiled.data() + from, run);
            x += run;
        }
    }
    return true;
}

}  // namespace biwa::gpu
