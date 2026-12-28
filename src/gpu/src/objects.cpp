// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <type_traits>

#include "biwa/gpu/commands.h"

namespace biwa::gpu {

static_assert(std::is_nothrow_move_constructible_v<Command>);

namespace {

constexpr std::uint64_t kPage = 0x1000;

}  // namespace

void Pool::Written(std::uint64_t offset, std::uint64_t size) {
    if (cpu_access_ != CpuAccess::kNone || size == 0 || offset >= storage_.size()) {
        return;
    }
    const std::scoped_lock lock(written_mutex_);
    if (written_.empty()) {
        written_.resize((storage_.size() + kPage - 1) / kPage);
    }
    const std::uint64_t last = std::min<std::uint64_t>(size - 1, storage_.size() - 1 - offset) + offset;
    for (std::uint64_t page = offset / kPage; page <= last / kPage; ++page) {
        written_[page] = true;
    }
}

bool Pool::Constant(std::uint64_t offset, std::uint64_t size) const {
    if (cpu_access_ != CpuAccess::kNone) {
        return false;
    }
    const std::scoped_lock lock(written_mutex_);
    if (written_.empty() || size == 0) {
        return true;
    }
    for (std::uint64_t page = offset / kPage; page <= (offset + size - 1) / kPage; ++page) {
        if (page >= written_.size() || written_[page]) {
            return false;
        }
    }
    return true;
}

}  // namespace biwa::gpu
