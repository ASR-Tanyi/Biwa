// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

#include "biwa/gpu/commands.h"

namespace biwa::gpu {

static_assert(std::is_nothrow_move_constructible_v<Command>);
static_assert(static_cast<std::size_t>(CpuAccess::kCached) + 1 == kCpuAccesses);

namespace {

constexpr std::uint64_t kFlushPage = 0x1000;

// The pages of a pool, given one item each in `pages`, that `size` bytes at `offset` lie in.
template <typename T>
std::span<T> Pages(std::span<T> pages, std::uint64_t offset, std::uint64_t size) {
    const std::uint64_t first = offset / kFlushPage;
    const std::uint64_t end = (offset + size + kFlushPage - 1) / kFlushPage;
    return size == 0 || end > pages.size() ? std::span<T>{} : pages.subspan(first, end - first);
}

}  // namespace

void Pool::Flush(std::uint64_t offset, std::uint64_t size) {
    if (flushed_.empty()) {
        flushed_.resize((storage_.size() + kFlushPage - 1) / kFlushPage);
    }
    ++flushes_;
    std::ranges::fill(Pages(std::span(flushed_), offset, size), flushes_);
}

bool Pool::FlushedSince(std::uint32_t flushes, std::uint64_t offset, std::uint64_t size) const {
    return std::ranges::any_of(Pages(std::span(flushed_), offset, size),
                               [&](std::uint32_t last) { return last > flushes; });
}

}  // namespace biwa::gpu
