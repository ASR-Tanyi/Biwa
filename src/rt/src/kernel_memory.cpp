// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The kernel's memory SVCs (biwa/rt/kernel.h), with Atmosphère's KPageTableBase as the reference.

#include <algorithm>
#include <cstring>
#include <format>
#include <iterator>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/platform/virtual_memory.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/dispatch.h"
#include "biwa/rt/kernel.h"

namespace biwa::rt {
namespace {

constexpr std::uint64_t kPage = platform::kPageSize;
constexpr std::uint64_t kHeapSizeAlignment = 0x20'0000;
constexpr std::uint64_t kMainMemorySizeMax = 8 * kGiB;
constexpr std::uint32_t kReadWrite = kPermissionRead | kPermissionWrite;

bool PageAligned(std::uint64_t value) { return value % kPage == 0; }

platform::Protection HostProtection(std::uint32_t permission) {
    if ((permission & kPermissionWrite) != 0) {
        return platform::Protection::kReadWrite;
    }
    return (permission & kPermissionRead) != 0 ? platform::Protection::kRead : platform::Protection::kNone;
}

// The checks every range SVC starts with: InvalidAddress, InvalidSize, then `overflow` when the
// range wraps; 0 when they pass.
std::uint32_t CheckPages(std::uint64_t address, std::uint64_t size, std::uint32_t overflow) {
    if (!PageAligned(address)) {
        return kResultInvalidAddress;
    }
    if (size == 0 || !PageAligned(size)) {
        return kResultInvalidSize;
    }
    return address + size < address ? overflow : kResultSuccess;
}

// Whether shared memory may be mapped at [address, address + size): Horizon's CanContain for
// KMemoryState_Shared, inside the ASLR region (its alias code region) and outside the heap and
// alias regions.
bool SharedMemoryMayGo(std::uint64_t address, std::uint64_t size) {
    return kAslrRegion.Contains(address, size) && !kHeapRegion.Overlaps(address, size) &&
           !kAliasRegion.Overlaps(address, size);
}

// The blocks [address, address + size) spans, cut to the range.
std::vector<MemoryInfo> Pieces(const MemoryMap& memory, std::uint64_t address, std::uint64_t size) {
    std::vector<MemoryInfo> pieces;
    for (const MemoryInfo& block : memory.Blocks()) {
        const std::uint64_t begin = std::max(block.base, address);
        const std::uint64_t end = std::min(block.base + block.size, address + size);
        if (begin < end) {
            pieces.push_back({.base = begin, .size = end - begin, .properties = block.properties});
        }
    }
    return pieces;
}

}  // namespace

std::uint64_t Kernel::UsedNonSystemMemory() const {
    return memory_.SizeOf(MemoryState::kCode) + memory_.SizeOf(MemoryState::kCodeData) +
           memory_.SizeOf(MemoryState::kNormal) + process_.main_stack_size;
}

std::uint64_t Kernel::UsedMemory() const { return UsedNonSystemMemory() + process_.system_resource_size; }

std::optional<MemoryProperties> Kernel::CheckRange(std::uint64_t address, std::uint64_t size, std::uint32_t state_flags,
                                                   std::optional<std::uint32_t> permission,
                                                   std::uint32_t attribute_ignored) const {
    const std::optional<MemoryProperties> properties = memory_.Uniform(address, size);
    if (!properties || (KernelState(properties->state) & state_flags) != state_flags ||
        (permission && properties->permission != *permission) || (properties->attribute & ~attribute_ignored) != 0) {
        return std::nullopt;
    }
    return properties;
}

void Kernel::SetHeapSize(BiwaCpu& c) {
    const std::uint64_t size = c.x[1];
    const auto finish = [&](std::uint32_t result) {
        c.x[0] = result;
        c.x[1] = result == kResultSuccess ? kHeapRegion.base : 0;
    };
    if (size % kHeapSizeAlignment != 0 || size >= kMainMemorySizeMax) {
        return finish(kResultInvalidSize);
    }
    const std::scoped_lock lock(mutex_);
    const std::uint64_t fixed = memory_.SizeOf(MemoryState::kCode) + memory_.SizeOf(MemoryState::kCodeData) +
                                process_.main_stack_size;  // what the heap may not take
    if (size > kHeapRegion.size || fixed > process_.memory_size || size > process_.memory_size - fixed) {
        return finish(kResultOutOfMemory);
    }
    if (size < heap_size_) {
        const std::uint64_t start = kHeapRegion.base + size;
        const std::uint64_t length = heap_size_ - size;
        const std::optional<MemoryProperties> freed = CheckRange(start, length, 0, kReadWrite, 0);
        if (!freed || freed->state != MemoryState::kNormal) {
            return finish(kResultInvalidCurrentMemory);
        }
        if (!DecommitGuest(start, length) || !memory_.Set(start, length, {}, Mapping::kUnmap)) {
            return finish(kResultInvalidCurrentMemory);
        }
        heap_size_ = size;
        return finish(kResultSuccess);
    }
    if (size == heap_size_) {
        return finish(kResultSuccess);
    }
    const std::uint64_t start = kHeapRegion.base + heap_size_;
    const std::uint64_t length = size - heap_size_;
    if (UsedMemory() + length > process_.memory_size) {
        return finish(kResultLimitReached);
    }
    const std::optional<MemoryProperties> free = memory_.Uniform(start, length);
    if (!free || free->state != MemoryState::kFree) {
        return finish(kResultInvalidCurrentMemory);
    }
    if (!CommitGuest(start, length, platform::Protection::kReadWrite) ||
        !memory_.Set(start, length, {.state = MemoryState::kNormal, .permission = kReadWrite},
                     heap_size_ == 0 ? Mapping::kMap : Mapping::kUnchanged)) {
        return finish(kResultOutOfMemory);
    }
    heap_size_ = size;
    finish(kResultSuccess);
}

void Kernel::SetMemoryPermission(BiwaCpu& c) {
    const std::uint64_t address = c.x[0];
    const std::uint64_t size = c.x[1];
    const auto permission = static_cast<std::uint32_t>(c.x[2]);
    if (const std::uint32_t refused = CheckPages(address, size, kResultInvalidCurrentMemory)) {
        c.x[0] = refused;
        return;
    }
    if (permission != kPermissionNone && permission != kPermissionRead && permission != kReadWrite) {
        c.x[0] = kResultInvalidNewMemoryPermission;
        return;
    }
    if (!kAddressSpace.Contains(address, size)) {
        c.x[0] = kResultInvalidCurrentMemory;
        return;
    }
    const std::scoped_lock lock(mutex_);
    std::optional<MemoryProperties> properties = CheckRange(address, size, kStateCanReprotect, std::nullopt, 0);
    if (!properties) {
        c.x[0] = kResultInvalidCurrentMemory;
        return;
    }
    if (properties->permission != permission) {
        properties->permission = permission;
        if (!ProtectGuest(address, size, HostProtection(permission)) || !memory_.Set(address, size, *properties)) {
            c.x[0] = kResultInvalidCurrentMemory;
            return;
        }
    }
    c.x[0] = kResultSuccess;
}

void Kernel::SetMemoryAttribute(BiwaCpu& c) {
    const std::uint64_t address = c.x[0];
    const std::uint64_t size = c.x[1];
    const auto mask = static_cast<std::uint32_t>(c.x[2]);
    const auto attribute = static_cast<std::uint32_t>(c.x[3]);
    constexpr std::uint32_t kSupported = kAttributeUncached | kAttributePermissionLocked;
    if (const std::uint32_t refused = CheckPages(address, size, kResultInvalidCurrentMemory)) {
        c.x[0] = refused;
        return;
    }
    if ((mask | attribute) != mask || (mask | attribute | kSupported) != kSupported ||
        (mask & kAttributePermissionLocked) != (attribute & kAttributePermissionLocked)) {
        c.x[0] = kResultInvalidCombination;  // PermissionLocked can only be set
        return;
    }
    if (!kAddressSpace.Contains(address, size)) {
        c.x[0] = kResultInvalidCurrentMemory;
        return;
    }
    const std::uint32_t state_flags = ((mask & kAttributeUncached) != 0 ? kStateCanChangeAttribute : 0) |
                                      ((mask & kAttributePermissionLocked) != 0 ? kStateCanPermissionLock : 0);
    constexpr std::uint32_t kIgnored = kSupported | kAttributeDeviceShared;  // may differ between the blocks
    const std::scoped_lock lock(mutex_);
    const std::vector<MemoryInfo> pieces = Pieces(memory_, address, size);
    const MemoryProperties& first = pieces.front().properties;
    for (const MemoryInfo& piece : pieces) {
        const MemoryProperties& properties = piece.properties;
        if (properties.state != first.state || properties.permission != first.permission ||
            (properties.attribute | kIgnored) != (first.attribute | kIgnored) ||
            (KernelState(properties.state) & state_flags) != state_flags || (properties.attribute & ~kIgnored) != 0) {
            c.x[0] = kResultInvalidCurrentMemory;
            return;
        }
    }
    for (MemoryInfo piece : pieces) {
        piece.properties.attribute = (piece.properties.attribute & ~mask) | (attribute & mask);
        if (!memory_.Set(piece.base, piece.size, piece.properties)) {
            c.x[0] = kResultInvalidCurrentMemory;
            return;
        }
    }
    c.x[0] = kResultSuccess;
}

void Kernel::MapMemory(BiwaCpu& c) {
    const std::uint64_t destination = c.x[0];
    const std::uint64_t source = c.x[1];
    const std::uint64_t size = c.x[2];
    const auto finish = [&](std::uint32_t result) { c.x[0] = result; };
    if (!PageAligned(destination) || !PageAligned(source)) {
        return finish(kResultInvalidAddress);
    }
    if (size == 0 || !PageAligned(size)) {
        return finish(kResultInvalidSize);
    }
    if (source + size < source || destination + size < destination || !kAddressSpace.Contains(source, size)) {
        return finish(kResultInvalidCurrentMemory);
    }
    if (!kStackRegion.Contains(destination, size)) {
        return finish(kResultInvalidMemoryRegion);
    }
    const std::scoped_lock lock(mutex_);
    const std::optional<MemoryProperties> from = CheckRange(source, size, kStateCanAlias, kReadWrite, 0);
    const std::optional<MemoryProperties> to = memory_.Uniform(destination, size);
    if (!from || !to || to->state != MemoryState::kFree) {
        return finish(kResultInvalidCurrentMemory);
    }
    // Move the bytes; the source has no access while they are away.
    if (!CommitGuest(destination, size, platform::Protection::kReadWrite)) {
        return finish(kResultOutOfMemory);
    }
    std::memcpy(sem_host(destination), sem_host(source), size);
    if (!DecommitGuest(source, size)) {
        return finish(kResultInvalidCurrentMemory);
    }
    const MemoryProperties locked{.state = from->state, .permission = kPermissionNone, .attribute = kAttributeLocked};
    if (!memory_.Set(source, size, locked, Mapping::kLock) ||
        !memory_.Set(destination, size, {.state = MemoryState::kStack, .permission = kReadWrite}, Mapping::kMap)) {
        return finish(kResultInvalidCurrentMemory);
    }
    moved_.push_back({.destination = destination, .source = source, .size = size});
    finish(kResultSuccess);
}

void Kernel::UnmapMemory(BiwaCpu& c) {
    const std::uint64_t destination = c.x[0];
    const std::uint64_t source = c.x[1];
    const std::uint64_t size = c.x[2];
    const auto finish = [&](std::uint32_t result) { c.x[0] = result; };
    if (!PageAligned(destination) || !PageAligned(source)) {
        return finish(kResultInvalidAddress);
    }
    if (size == 0 || !PageAligned(size)) {
        return finish(kResultInvalidSize);
    }
    if (source + size < source || destination + size < destination || !kAddressSpace.Contains(source, size)) {
        return finish(kResultInvalidCurrentMemory);
    }
    if (!kStackRegion.Contains(destination, size)) {
        return finish(kResultInvalidMemoryRegion);
    }
    const std::scoped_lock lock(mutex_);
    const std::optional<MemoryProperties> from = memory_.Uniform(source, size);
    const std::optional<MemoryProperties> to = memory_.Uniform(destination, size);
    if (!from || (KernelState(from->state) & kStateCanAlias) == 0 || from->permission != kPermissionNone ||
        from->attribute != kAttributeLocked || !to || to->state != MemoryState::kStack || to->attribute != 0) {
        return finish(kResultInvalidCurrentMemory);
    }
    // Every page must have come from that page of the source (Horizon compares the physical pages).
    for (std::uint64_t offset = 0; offset < size;) {
        const auto move = std::ranges::find_if(moved_, [&](const Moved& m) {
            return destination + offset >= m.destination && destination + offset - m.destination < m.size &&
                   m.source + (destination + offset - m.destination) == source + offset;
        });
        if (move == moved_.end()) {
            return finish(kResultInvalidMemoryRegion);
        }
        offset = move->destination + move->size - destination;
    }
    if (!CommitGuest(source, size, platform::Protection::kReadWrite)) {
        return finish(kResultOutOfMemory);
    }
    std::memcpy(sem_host(source), sem_host(destination), size);
    if (!DecommitGuest(destination, size) ||
        !memory_.Set(source, size, {.state = from->state, .permission = kReadWrite}, Mapping::kUnlock) ||
        !memory_.Set(destination, size, {}, Mapping::kUnmap)) {
        return finish(kResultInvalidCurrentMemory);
    }
    // What stays of the moves: the parts before and after the unmapped pages.
    std::vector<Moved> kept;
    for (const Moved& m : moved_) {
        const std::uint64_t end = m.destination + m.size;
        if (end <= destination || m.destination >= destination + size) {
            kept.push_back(m);
            continue;
        }
        if (m.destination < destination) {
            kept.push_back({.destination = m.destination, .source = m.source, .size = destination - m.destination});
        }
        if (end > destination + size) {
            const std::uint64_t skip = destination + size - m.destination;
            kept.push_back({.destination = destination + size, .source = m.source + skip, .size = m.size - skip});
        }
    }
    moved_ = std::move(kept);
    finish(kResultSuccess);
}

void Kernel::MapPhysicalMemory(BiwaCpu& c) {
    const std::uint64_t address = c.x[0];
    const std::uint64_t size = c.x[1];
    if (const std::uint32_t refused = CheckPages(address, size, kResultInvalidMemoryRegion)) {
        c.x[0] = refused;
        return;
    }
    if (process_.system_resource_size == 0) {
        c.x[0] = kResultInvalidState;
        return;
    }
    if (!kAliasRegion.Contains(address, size)) {
        c.x[0] = kResultInvalidMemoryRegion;
        return;
    }
    const std::scoped_lock lock(mutex_);
    std::vector<MemoryInfo> free;  // the Free pieces of the range
    std::uint64_t free_size = 0;
    for (const MemoryInfo& piece : Pieces(memory_, address, size)) {
        if (piece.properties.state == MemoryState::kFree) {
            free.push_back(piece);
            free_size += piece.size;
        }
    }
    if (free_size == 0) {
        c.x[0] = kResultSuccess;
        return;
    }
    if (UsedMemory() + free_size > process_.memory_size) {
        c.x[0] = kResultLimitReached;
        return;
    }
    for (const MemoryInfo& piece : free) {
        if (!CommitGuest(piece.base, piece.size, platform::Protection::kReadWrite) ||
            !memory_.Set(piece.base, piece.size, {.state = MemoryState::kNormal, .permission = kReadWrite},
                         piece.base == kAliasRegion.base ? Mapping::kMap : Mapping::kUnchanged)) {
            c.x[0] = kResultOutOfMemory;
            return;
        }
    }
    c.x[0] = kResultSuccess;
}

void Kernel::UnmapPhysicalMemory(BiwaCpu& c) {
    const std::uint64_t address = c.x[0];
    const std::uint64_t size = c.x[1];
    if (const std::uint32_t refused = CheckPages(address, size, kResultInvalidMemoryRegion)) {
        c.x[0] = refused;
        return;
    }
    if (process_.system_resource_size == 0) {
        c.x[0] = kResultInvalidState;
        return;
    }
    if (!kAliasRegion.Contains(address, size)) {
        c.x[0] = kResultInvalidMemoryRegion;
        return;
    }
    const std::scoped_lock lock(mutex_);
    const std::vector<MemoryInfo> pieces = Pieces(memory_, address, size);
    const auto normal = [](const MemoryInfo& piece) {
        return piece.properties.state == MemoryState::kNormal && piece.properties.attribute == 0;
    };
    if (!std::ranges::all_of(pieces, [&](const MemoryInfo& piece) {
            return normal(piece) || piece.properties.state == MemoryState::kFree;
        })) {
        c.x[0] = kResultInvalidCurrentMemory;
        return;
    }
    std::vector<MemoryInfo> mapped;
    std::ranges::copy_if(pieces, std::back_inserter(mapped), normal);
    for (const MemoryInfo& piece : mapped) {
        if (!DecommitGuest(piece.base, piece.size) || !memory_.Set(piece.base, piece.size, {}, Mapping::kUnmap)) {
            c.x[0] = kResultInvalidCurrentMemory;
            return;
        }
    }
    c.x[0] = kResultSuccess;
}

void Kernel::UpdateSharedMemory(SharedMemory& memory, const std::function<void(std::span<std::byte>)>& update) {
    const std::scoped_lock lock(mutex_);
    const std::uint64_t at = memory.mapped_at;
    if (at == 0) {
        update(memory.bytes);
        return;
    }
    const std::uint64_t size = memory.bytes.size();
    const bool read_only = (memory.permission & kPermissionWrite) == 0;
    if (read_only && !ProtectGuest(at, size, platform::Protection::kReadWrite)) {
        return;  // mapped pages can be reprotected; nothing gets here
    }
    update({static_cast<std::byte*>(sem_host(at)), size});
    if (read_only && !ProtectGuest(at, size, HostProtection(memory.permission))) {
        return;
    }
}

void Kernel::CreateTransferMemory(BiwaCpu& c) {
    const std::uint64_t address = c.x[1];
    const std::uint64_t size = c.x[2];
    const auto permission = static_cast<std::uint32_t>(c.x[3]);
    const auto finish = [&](std::uint32_t result, std::uint32_t handle) {
        c.x[0] = result;
        c.x[1] = handle;
    };
    if (const std::uint32_t checked = CheckPages(address, size, kResultInvalidCurrentMemory); checked != 0) {
        return finish(checked, 0);
    }
    if (permission != kPermissionNone && permission != kPermissionRead && permission != kReadWrite) {
        return finish(kResultInvalidNewMemoryPermission, 0);
    }
    if (!kAddressSpace.Contains(address, size)) {
        return finish(kResultInvalidCurrentMemory, 0);
    }
    std::shared_ptr<TransferMemory> memory;  // declared before the lock: a failed Add ends it after
    {
        const std::scoped_lock lock(mutex_);
        const std::optional<MemoryProperties> lent = CheckRange(address, size, kStateCanTransfer, kReadWrite, 0);
        if (!lent || !ProtectGuest(address, size, HostProtection(permission))) {
            return finish(kResultInvalidCurrentMemory, 0);
        }
        const MemoryProperties locked{.state = lent->state, .permission = permission, .attribute = kAttributeLocked};
        if (!memory_.Set(address, size, locked, Mapping::kLock)) {
            return finish(kResultInvalidCurrentMemory, 0);
        }
        memory = std::make_shared<TransferMemory>(*this, address, size, permission);
    }
    const std::optional<std::uint32_t> handle = handles_.Add(memory);
    finish(handle ? kResultSuccess : kResultOutOfHandles, handle.value_or(0));
}

void Kernel::UnlockTransferMemory(const TransferMemory& memory) {
    const std::uint64_t address = memory.address();
    const std::uint64_t size = memory.size();
    const std::scoped_lock lock(mutex_);
    // Nothing else changes Locked pages, so none of this fails; Horizon aborts if it does.
    const std::optional<MemoryProperties> locked = memory_.Uniform(address, size);
    if (!locked || !ProtectGuest(address, size, platform::Protection::kReadWrite)) {
        return;
    }
    const MemoryProperties unlocked{
        .state = locked->state, .permission = kReadWrite, .attribute = locked->attribute & ~kAttributeLocked};
    if (!memory_.Set(address, size, unlocked, Mapping::kUnlock)) {
        return;
    }
}

TransferMemory::~TransferMemory() { kernel_->UnlockTransferMemory(*this); }

void Kernel::MapSharedMemory(BiwaCpu& c) {
    const auto handle = static_cast<std::uint32_t>(c.x[0]);
    const std::uint64_t address = c.x[1];
    const std::uint64_t size = c.x[2];
    const auto permission = static_cast<std::uint32_t>(c.x[3]);
    const auto finish = [&](std::uint32_t result) { c.x[0] = result; };
    if (const std::uint32_t checked = CheckPages(address, size, kResultInvalidCurrentMemory); checked != 0) {
        return finish(checked);
    }
    if (permission != kPermissionRead && permission != kReadWrite) {
        return finish(kResultInvalidNewMemoryPermission);
    }
    const std::shared_ptr<SharedMemory> memory = handles_.Get<SharedMemory>(handle);
    if (memory == nullptr) {
        return finish(kResultInvalidHandle);
    }
    if (!SharedMemoryMayGo(address, size)) {
        return finish(kResultInvalidMemoryRegion);
    }
    const std::scoped_lock lock(mutex_);
    if (size != memory->bytes.size()) {
        return finish(kResultInvalidSize);
    }
    if (permission != memory->permission) {
        return finish(kResultInvalidNewMemoryPermission);
    }
    const std::optional<MemoryProperties> to = memory_.Uniform(address, size);
    if (!to || to->state != MemoryState::kFree) {
        return finish(kResultInvalidCurrentMemory);
    }
    if (memory->mapped_at != 0) {
        throw GuestStop(GuestStop::Kind::kUnsupported, 0, c.pc,
                        std::format("svcMapSharedMemory: shared memory mapped at {:#x} mapped again at {:#x} "
                                    "(Biwa maps each at one address at a time)",
                                    memory->mapped_at, address));
    }
    if (!CommitGuest(address, size, platform::Protection::kReadWrite)) {
        return finish(kResultOutOfMemory);
    }
    std::memcpy(sem_host(address), memory->bytes.data(), size);
    if (!ProtectGuest(address, size, HostProtection(permission)) ||
        !memory_.Set(address, size, {.state = MemoryState::kShared, .permission = permission}, Mapping::kMap)) {
        return finish(kResultInvalidCurrentMemory);
    }
    memory->mapped_at = address;
    finish(kResultSuccess);
}

void Kernel::UnmapSharedMemory(BiwaCpu& c) {
    const auto handle = static_cast<std::uint32_t>(c.x[0]);
    const std::uint64_t address = c.x[1];
    const std::uint64_t size = c.x[2];
    const auto finish = [&](std::uint32_t result) { c.x[0] = result; };
    if (const std::uint32_t checked = CheckPages(address, size, kResultInvalidCurrentMemory); checked != 0) {
        return finish(checked);
    }
    const std::shared_ptr<SharedMemory> memory = handles_.Get<SharedMemory>(handle);
    if (memory == nullptr) {
        return finish(kResultInvalidHandle);
    }
    if (!SharedMemoryMayGo(address, size)) {
        return finish(kResultInvalidMemoryRegion);
    }
    const std::scoped_lock lock(mutex_);
    if (size != memory->bytes.size()) {
        return finish(kResultInvalidSize);
    }
    const std::optional<MemoryProperties> at = memory_.Uniform(address, size);
    if (!at || at->state != MemoryState::kShared || at->attribute != 0) {
        return finish(kResultInvalidCurrentMemory);
    }
    if (memory->mapped_at != address) {  // Shared pages of another memory
        return finish(kResultInvalidMemoryRegion);
    }
    std::memcpy(memory->bytes.data(), sem_host(address), size);
    if (!DecommitGuest(address, size) || !memory_.Set(address, size, {}, Mapping::kUnmap)) {
        return finish(kResultInvalidCurrentMemory);
    }
    memory->mapped_at = 0;
    finish(kResultSuccess);
}

}  // namespace biwa::rt
