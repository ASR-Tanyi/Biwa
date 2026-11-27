// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "a64/cpu_state.h"
#include "a64/unicorn_cpu.h"

namespace biwa::test {

// Guest memory for the tests that load, store or branch. Guest addresses are host addresses, so
// the block is host memory that Unicorn maps at the same address.
class GuestBlock {
   public:
    static constexpr std::size_t kSize = 0x20000;
    // Where the tests put base registers (with up to 4 KiB either side) and the instructions.
    static constexpr std::uint64_t kBaseOffset = 0x9000;
    static constexpr std::uint64_t kCodeOffset = 0x10000;

    GuestBlock();  // throws std::runtime_error if the block cannot be mapped
    ~GuestBlock();
    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    [[nodiscard]] std::uint64_t Address() const;
    [[nodiscard]] std::span<std::uint8_t> Bytes() const { return {data_, kSize}; }

   private:
    std::uint8_t* data_ = nullptr;
};

// A block of random guest memory, mapped in Unicorn too.
class MemoryRig {
   public:
    explicit MemoryRig(std::mt19937_64& rng);

    // A base address: kBaseOffset into the block, up to 4 KiB either side.
    [[nodiscard]] std::uint64_t Base(std::mt19937_64& rng) const;

    // Where the instructions go: kCodeOffset into the block, up to 1 KiB after.
    [[nodiscard]] std::uint64_t Code(std::mt19937_64& rng) const;

    [[nodiscard]] std::span<std::uint8_t> Bytes() const { return block_.Bytes(); }

    // Writes `words` at in.pc in the block (Unicorn's copy gets them from Run) and runs Unicorn,
    // each instruction at most once, or up to `steps` instructions.
    UnicornCpu::Outcome Run(const CpuState& in, std::span<const std::uint32_t> words) {
        return Run(in, words, words.size());
    }
    UnicornCpu::Outcome Run(const CpuState& in, std::span<const std::uint32_t> words, std::uint64_t steps);

    // Where Biwa's block and Unicorn's differ, or "" when they do not.
    std::string MemoryDiff();

   private:
    GuestBlock block_;
    UnicornCpu unicorn_;
    std::vector<std::uint8_t> reference_ = std::vector<std::uint8_t>(GuestBlock::kSize);
};

}  // namespace biwa::test
