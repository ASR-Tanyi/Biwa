// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "biwa/a64/a64_sem.h"

namespace biwa::test {

// A piece of guest memory (a page unless told otherwise). Guest addresses are its host addresses,
// or, in builds that reach guest memory at an offset, the code region's start.
class GuestMemory {
   public:
    explicit GuestMemory(std::size_t size = 0x1000) : bytes_(size) {
#ifdef BIWA_GUEST_OFFSET
        base_ = 0x10'0000'0000;
        biwa_guest_offset = reinterpret_cast<std::uintptr_t>(bytes_.data()) - base_;
#else
        base_ = reinterpret_cast<std::uintptr_t>(bytes_.data());
#endif
    }
    ~GuestMemory() {
#ifdef BIWA_GUEST_OFFSET
        biwa_guest_offset = 0;
#endif
    }
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;
    GuestMemory(GuestMemory&&) = delete;
    GuestMemory& operator=(GuestMemory&&) = delete;

    [[nodiscard]] std::uint64_t base() const { return base_; }
    void Code(std::uint64_t offset, std::span<const std::uint32_t> words) {
        std::memcpy(bytes_.data() + offset, words.data(), words.size_bytes());
    }

   private:
    alignas(16) std::vector<std::uint8_t> bytes_;
    std::uint64_t base_ = 0;
};

}  // namespace biwa::test
