// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// Zeroed memory that starts and ends on page boundaries, as a game's memory pools do: a device
// that imports host memory uses such pools as its own (gpu::DeviceOptions::import_pools).
class PageMemory {
   public:
    static constexpr std::size_t kPage = 0x1000;
    explicit PageMemory(std::size_t size) : bytes_(size + kPage) {
        const auto start = reinterpret_cast<std::uintptr_t>(bytes_.data());
        const std::size_t skip = (kPage - (start % kPage)) % kPage;
        span_ = std::span(bytes_).subspan(skip, size);
    }
    [[nodiscard]] std::span<std::byte> span() const { return span_; }

   private:
    std::vector<std::byte> bytes_;
    std::span<std::byte> span_;
};
