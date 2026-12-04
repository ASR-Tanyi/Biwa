// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/handles.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace biwa::rt {
namespace {

constexpr std::uint32_t kIndexBits = 15;
constexpr std::uint32_t kIndexMask = (1U << kIndexBits) - 1;
constexpr std::uint16_t kMaxSerial = (1U << 15) - 1;

}  // namespace

HandleTable::HandleTable(std::uint32_t size) : entries_(size == 0 ? kMaxSize : std::min(size, kMaxSize)) {
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        entries_[i].next_free = static_cast<std::int32_t>(i) - 1;
        free_head_ = static_cast<std::int32_t>(i);
    }
}

std::optional<std::uint32_t> HandleTable::Add(std::shared_ptr<KernelObject> object) {
    const std::scoped_lock lock(mutex_);
    if (free_head_ < 0) {
        return std::nullopt;
    }
    const std::int32_t index = free_head_;
    Entry& entry = entries_[static_cast<std::size_t>(index)];
    free_head_ = entry.next_free;
    entry.object = std::move(object);
    entry.serial = next_serial_;
    next_serial_ = next_serial_ == kMaxSerial ? 1 : static_cast<std::uint16_t>(next_serial_ + 1);
    ++count_;
    return (std::uint32_t{entry.serial} << kIndexBits) | static_cast<std::uint32_t>(index);
}

std::int32_t HandleTable::Find(std::uint32_t handle) const {
    const std::uint32_t index = handle & kIndexMask;
    const std::uint32_t serial = (handle >> kIndexBits) & kIndexMask;  // bits 30-31 are not looked at
    if (serial == 0 || index >= entries_.size()) {
        return -1;
    }
    const Entry& entry = entries_[index];
    return entry.object != nullptr && entry.serial == serial ? static_cast<std::int32_t>(index) : -1;
}

std::shared_ptr<KernelObject> HandleTable::Get(std::uint32_t handle) const {
    const std::scoped_lock lock(mutex_);
    const std::int32_t index = Find(handle);
    return index < 0 ? nullptr : entries_[static_cast<std::size_t>(index)].object;
}

bool HandleTable::Remove(std::uint32_t handle) {
    if ((handle >> 30) != 0) {  // pseudo-handles too: Horizon closes only handles without those bits
        return false;
    }
    std::shared_ptr<KernelObject> closed;  // released after the lock, in case its end takes others
    const std::scoped_lock lock(mutex_);
    const std::int32_t index = Find(handle);
    if (index < 0) {
        return false;
    }
    Entry& entry = entries_[static_cast<std::size_t>(index)];
    closed = std::move(entry.object);
    entry.next_free = free_head_;
    free_head_ = index;
    --count_;
    return true;
}

void HandleTable::Clear() {
    std::vector<std::shared_ptr<KernelObject>> closed;  // released after the lock
    const std::scoped_lock lock(mutex_);
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        Entry& entry = entries_[i];
        if (entry.object != nullptr) {
            closed.push_back(std::move(entry.object));
            entry.next_free = free_head_;
            free_head_ = static_cast<std::int32_t>(i);
        }
    }
    count_ = 0;
}

std::uint32_t HandleTable::count() const {
    const std::scoped_lock lock(mutex_);
    return count_;
}

}  // namespace biwa::rt
