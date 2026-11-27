// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "a64/memory_rig.h"

#include <sys/mman.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <stdexcept>

namespace biwa::test {
namespace {

// Fills the block with random bytes and returns its address.
std::uint64_t Fill(const GuestBlock& block, std::mt19937_64& rng) {
    for (std::size_t i = 0; i < GuestBlock::kSize; i += 8) {
        const std::uint64_t value = rng();
        std::memcpy(&block.Bytes()[i], &value, 8);
    }
    return block.Address();
}

}  // namespace

GuestBlock::GuestBlock() {
    void* p = mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        throw std::runtime_error("mmap failed");
    }
    data_ = static_cast<std::uint8_t*>(p);
}

GuestBlock::~GuestBlock() { munmap(data_, kSize); }

std::uint64_t GuestBlock::Address() const { return reinterpret_cast<std::uintptr_t>(data_); }

MemoryRig::MemoryRig(std::mt19937_64& rng) : unicorn_(Fill(block_, rng), GuestBlock::kSize) {
    unicorn_.WriteData(0, block_.Bytes());
}

std::uint64_t MemoryRig::Base(std::mt19937_64& rng) const {
    return block_.Address() + GuestBlock::kBaseOffset + (rng() % 0x2000) - 0x1000;
}

std::uint64_t MemoryRig::Code(std::mt19937_64& rng) const {
    return block_.Address() + GuestBlock::kCodeOffset + 4 * (rng() % 0x100);
}

UnicornCpu::Outcome MemoryRig::Run(const CpuState& in, std::span<const std::uint32_t> words, std::uint64_t steps) {
    std::memcpy(&block_.Bytes()[in.pc - block_.Address()], words.data(), words.size_bytes());
    return unicorn_.Run(in, words, steps);
}

std::string MemoryRig::MemoryDiff() {
    unicorn_.ReadData(0, reference_);
    if (std::memcmp(reference_.data(), block_.Bytes().data(), GuestBlock::kSize) == 0) {
        return "";
    }
    const auto mismatch = std::ranges::mismatch(reference_, block_.Bytes());
    return std::format("memory differs at block offset {:#x}", mismatch.in1 - reference_.begin());
}

}  // namespace biwa::test
