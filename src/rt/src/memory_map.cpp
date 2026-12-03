// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/memory_map.h"

#include <algorithm>
#include <array>
#include <iterator>

#include "biwa/platform/virtual_memory.h"

namespace biwa::rt {

std::uint32_t KernelState(MemoryState state) {
    // Atmosphère's KMemoryState values (kern_k_memory_block.hpp). Alias (0x07) was removed after
    // 1.0.0 and has none.
    static constexpr std::array<std::uint32_t, 0x18> kStates = {
        0x0000'0000, 0x0018'2001, 0x0004'0002, 0x04DC'7E03, 0x0FFE'BD04, 0x077E'BD05, 0x0440'2006, 0x0000'0007,
        0x04DD'7E08, 0x0FFF'BD09, 0x045C'3C0A, 0x045C'3C0B, 0x0400'000C, 0x055C'3C0D, 0x045C'380E, 0x0440'380F,
        0x0000'0010, 0x045C'3811, 0x044C'2812, 0x0000'0013, 0x0440'2214, 0x0440'2015, 0x0000'2016, 0x055C'3817,
    };
    const auto index = static_cast<std::size_t>(state);
    return index < kStates.size() ? kStates[index] : static_cast<std::uint32_t>(index);
}

MemoryMap::MemoryMap(Region space) : space_(space) { blocks_.emplace(space.base, Block{}); }

std::uint64_t MemoryMap::End(BlockTable::const_iterator block) const {
    const auto next = std::next(block);
    return next == blocks_.end() ? space_.end() : next->first;
}

MemoryInfo MemoryMap::Query(std::uint64_t address) const {
    if (!space_.Contains(address)) {
        return {.base = space_.end(), .size = 0 - space_.end(), .properties = {.state = MemoryState::kInaccessible}};
    }
    const std::scoped_lock lock(mutex_);
    const auto block = std::prev(blocks_.upper_bound(address));
    return {.base = block->first, .size = End(block) - block->first, .properties = block->second.properties};
}

MemoryMap::BlockTable::iterator MemoryMap::Split(std::uint64_t address) {
    if (address == space_.end()) {
        return blocks_.end();
    }
    const auto block = std::prev(blocks_.upper_bound(address));
    if (block->first == address) {
        return block;
    }
    return blocks_.emplace_hint(std::next(block), address, Block{.properties = block->second.properties});
}

std::optional<MemoryInfo> MemoryMap::TryQuery(std::uint64_t address) const {
    if (!space_.Contains(address)) {
        return Query(address);
    }
    const std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        return std::nullopt;
    }
    const auto block = std::prev(blocks_.upper_bound(address));
    return MemoryInfo{.base = block->first, .size = End(block) - block->first, .properties = block->second.properties};
}

Status MemoryMap::Set(std::uint64_t address, std::uint64_t size, const MemoryProperties& properties, Mapping mapping) {
    if (size == 0 || address % platform::kPageSize != 0 || size % platform::kPageSize != 0 ||
        !space_.Contains(address, size)) {
        return Failf(Errc::kInvalidArgument, "{:#x} bytes at {:#x}: not whole pages inside {:#x}..{:#x}", size, address,
                     space_.base, space_.end());
    }
    const std::scoped_lock lock(mutex_);
    const auto first = Split(address);
    const auto last = Split(address + size);
    for (auto block = first; block != last; ++block) {
        block->second.properties = properties;
        std::uint8_t& separate = block->second.separate;
        const bool head = block == first;
        switch (mapping) {
            case Mapping::kUnchanged:
                break;
            case Mapping::kMap:
                separate = static_cast<std::uint8_t>(head ? separate | kSeparateMapping : separate & ~kSeparateMapping);
                break;
            case Mapping::kUnmap:
                separate = static_cast<std::uint8_t>(separate & ~kSeparateMapping);
                break;
            case Mapping::kLock:
                separate = static_cast<std::uint8_t>(head ? separate | kSeparateLocked : separate);
                break;
            case Mapping::kUnlock:
                separate = static_cast<std::uint8_t>(separate & ~kSeparateLocked);
                break;
        }
    }
    // Join equal neighbours from the block before the range to the one after it.
    auto block = first == blocks_.begin() ? first : std::prev(first);
    for (auto next = std::next(block); next != blocks_.end() && next->first <= address + size;
         next = std::next(block)) {
        if (next->second.separate == 0 && next->second.properties == block->second.properties) {
            blocks_.erase(next);
        } else {
            block = next;
        }
    }
    return {};
}

std::optional<std::uint64_t> MemoryMap::FindFree(Region region, std::uint64_t size, std::uint64_t guard) const {
    const std::scoped_lock lock(mutex_);
    for (auto block = std::prev(blocks_.upper_bound(region.base));
         block != blocks_.end() && block->first < region.end(); ++block) {
        if (block->second.properties.state != MemoryState::kFree) {
            continue;
        }
        const std::uint64_t begin = std::max(block->first, region.base);
        const std::uint64_t end = std::min(End(block), region.end());
        if (end - begin >= size + (2 * guard) && size + (2 * guard) >= size) {
            return begin + guard;
        }
    }
    return std::nullopt;
}

std::optional<MemoryProperties> MemoryMap::Uniform(std::uint64_t address, std::uint64_t size) const {
    if (size == 0 || !space_.Contains(address, size)) {
        return std::nullopt;
    }
    const std::scoped_lock lock(mutex_);
    auto block = std::prev(blocks_.upper_bound(address));
    const MemoryProperties first = block->second.properties;
    for (; block != blocks_.end() && block->first < address + size; ++block) {
        if (!(block->second.properties == first)) {
            return std::nullopt;
        }
    }
    return first;
}

bool MemoryMap::HasPermission(std::uint64_t address, std::uint64_t size, std::uint32_t permission) const {
    if (size == 0 || !space_.Contains(address, size)) {
        return false;
    }
    const std::scoped_lock lock(mutex_);
    for (auto block = std::prev(blocks_.upper_bound(address)); block != blocks_.end() && block->first < address + size;
         ++block) {
        if ((block->second.properties.permission & permission) != permission) {
            return false;
        }
    }
    return true;
}

std::vector<MemoryInfo> MemoryMap::Blocks() const {
    const std::scoped_lock lock(mutex_);
    std::vector<MemoryInfo> blocks;
    blocks.reserve(blocks_.size());
    for (auto block = blocks_.begin(); block != blocks_.end(); ++block) {
        blocks.push_back(
            {.base = block->first, .size = End(block) - block->first, .properties = block->second.properties});
    }
    return blocks;
}

std::uint64_t MemoryMap::SizeOf(MemoryState state) const {
    const std::scoped_lock lock(mutex_);
    std::uint64_t size = 0;
    for (auto block = blocks_.begin(); block != blocks_.end(); ++block) {
        if (block->second.properties.state == state) {
            size += End(block) - block->first;
        }
    }
    return size;
}

}  // namespace biwa::rt
