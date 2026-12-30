// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <random>
#include <span>
#include <tuple>
#include <utility>

// ASTC blocks for tests.

namespace biwa::test {

using AstcBlock = std::array<std::uint8_t, 16>;

// ASTC's 2D block sizes, across x down.
inline constexpr auto kAstcBlockSizes = std::to_array<std::pair<std::uint32_t, std::uint32_t>>({{4, 4},
                                                                                                {5, 4},
                                                                                                {5, 5},
                                                                                                {6, 5},
                                                                                                {6, 6},
                                                                                                {8, 5},
                                                                                                {8, 6},
                                                                                                {8, 8},
                                                                                                {10, 5},
                                                                                                {10, 6},
                                                                                                {10, 8},
                                                                                                {10, 10},
                                                                                                {12, 10},
                                                                                                {12, 12}});

// Bits `at` and up of a block, `count` of them.
inline std::uint32_t BlockBits(const AstcBlock& block, std::uint32_t at, std::uint32_t count) {
    std::uint32_t value = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        value |= ((block.at((at + i) / 8) >> ((at + i) % 8)) & 1U) << i;
    }
    return value;
}

// Whether a block is one the low dynamic range profile has (the ASTC specification, "Illegal
// Encodings"): the CPU decoder reads others in ways of its own.
inline bool ValidAstc(const AstcBlock& block, std::uint32_t across, std::uint32_t down) {
    const std::uint32_t mode = BlockBits(block, 0, 11);
    if ((mode & 0x1FF) == 0x1FC) {  // void extent: its two reserved bits 1, and not of half floats
        return BlockBits(block, 9, 3) == 0b110;
    }
    const std::uint32_t a = (mode >> 5) & 3;
    const std::uint32_t b = (mode >> 7) & 3;
    bool dual = ((mode >> 10) & 1) != 0;
    bool precise = ((mode >> 9) & 1) != 0;
    std::uint32_t range = (mode >> 4) & 1;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    if ((mode & 3) != 0) {
        range |= (mode & 3) << 1;
        const std::array<std::pair<std::uint32_t, std::uint32_t>, 4> grids = {
            std::pair{b + 4, a + 2}, {b + 8, a + 2}, {a + 2, b + 8}, {a + 2, (b & 1) + 6}};
        std::tie(width, height) = grids.at((mode >> 2) & 3);
        if ((mode & 0x10C) == 0x10C) {
            std::tie(width, height) = std::pair{(b & 1) + 2, a + 2};
        }
    } else {
        range |= ((mode >> 2) & 3) << 1;
        if (range < 2 || (mode & 0x1C0) == 0x1C0) {
            return false;
        }
        const std::array<std::pair<std::uint32_t, std::uint32_t>, 4> grids = {
            std::pair{12, a + 2},
            {a + 2, 12},
            {a + 6, ((mode >> 9) & 3) + 6},
            a == 0 ? std::pair{6, 10} : std::pair{10, 6}};
        std::tie(width, height) = grids.at(b);
        if (b == 2) {
            dual = precise = false;
        }
    }
    const std::uint32_t weights = width * height * (dual ? 2 : 1);
    // The weights' bits: of each range, the plain bits of a weight, and the trits or quints in fives or threes.
    struct Range {
        std::uint32_t bits, trits, quints;
    };
    constexpr std::array<Range, 12> kRanges = {{{1, 0, 0},
                                                {0, 1, 0},
                                                {2, 0, 0},
                                                {0, 0, 1},
                                                {1, 1, 0},
                                                {3, 0, 0},
                                                {1, 0, 1},
                                                {2, 1, 0},
                                                {4, 0, 0},
                                                {2, 0, 1},
                                                {3, 1, 0},
                                                {5, 0, 0}}};
    const Range& each = kRanges.at(range - 2 + (precise ? 6 : 0));
    const std::uint32_t weight_bits =
        (each.bits * weights) + (((each.trits * 8 * weights) + 4) / 5) + (((each.quints * 7 * weights) + 2) / 3);
    const std::uint32_t partitions = BlockBits(block, 11, 2) + 1;
    if (width > across || height > down || weights > 64 || weight_bits < 24 || weight_bits > 96 ||
        (dual && partitions == 4)) {
        return false;
    }
    std::array<std::uint32_t, 4> modes{};  // the partitions' color endpoint modes
    std::uint32_t taken = weight_bits + (dual ? 2 : 0) + 17;
    if (partitions == 1) {
        modes[0] = BlockBits(block, 13, 4);
    } else {
        taken += 12;
        const std::uint32_t kind = BlockBits(block, 23, 2);
        modes.fill(BlockBits(block, 25, 4));
        if (kind != 0) {  // a bit of each one's class, then two bits of each one's mode in it
            const std::uint32_t more = (3 * partitions) - 4;
            const std::uint32_t bits =
                BlockBits(block, 25, 4) | (BlockBits(block, 128 - weight_bits - more, more) << 4);
            taken += more;
            for (std::uint32_t i = 0; i < partitions; ++i) {
                modes.at(i) = ((kind - 1 + ((bits >> i) & 1)) << 2) | ((bits >> (partitions + (2 * i))) & 3);
            }
        }
    }
    std::uint32_t values = 0;
    for (const std::uint32_t endpoints : std::span(modes).first(partitions)) {
        if (std::ranges::contains(std::to_array<std::uint32_t>({2, 3, 7, 11, 14, 15}), endpoints)) {
            return false;  // of a high dynamic range
        }
        values += ((endpoints / 4) + 1) * 2;
    }
    return values <= 18 && taken + (((13 * values) + 4) / 5) <= 128;
}

// A block with the profile's bits anything, one of eight a void extent.
inline AstcBlock RandomAstcBlock(std::mt19937_64& random, std::uint32_t across, std::uint32_t down) {
    AstcBlock block{};
    do {
        std::array<std::uint64_t, 2> words = {random(), random()};
        if (words[1] % 8 == 0) {
            words[0] = (words[0] & ~std::uint64_t{0xFFF}) | 0xDFC;
        }
        std::memcpy(block.data(), words.data(), sizeof words);
    } while (!ValidAstc(block, across, down));
    return block;
}

}  // namespace biwa::test
