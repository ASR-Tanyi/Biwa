// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/rt/address_space.h"

// What each page of the guest's address space is, as Horizon's kernel keeps it in memory blocks
// (docs/design/05-runtime-os.md, "Guest address space"): the answer svcQueryMemory gives, and what
// the memory SVCs check and change. Only bookkeeping; committing host pages is the caller's part.

namespace biwa::rt {

// svc::MemoryState: what svcQueryMemory reports. The kernel's own states add capability bits
// above these (which SVCs may use the pages); they follow from the state, and svcQueryMemory
// masks them off (KMemoryState_Mask, 0xFF).
enum class MemoryState : std::uint8_t {
    kFree = 0x00,
    kIo = 0x01,
    kStatic = 0x02,
    kCode = 0x03,
    kCodeData = 0x04,
    kNormal = 0x05,
    kShared = 0x06,
    kAlias = 0x07,
    kAliasCode = 0x08,
    kAliasCodeData = 0x09,
    kIpc = 0x0A,
    kStack = 0x0B,
    kThreadLocal = 0x0C,
    kTransfered = 0x0D,
    kSharedTransfered = 0x0E,
    kSharedCode = 0x0F,
    kInaccessible = 0x10,
    kNonSecureIpc = 0x11,
    kNonDeviceIpc = 0x12,
    kKernel = 0x13,
    kGeneratedCode = 0x14,
    kCodeOut = 0x15,
    kCoverage = 0x16,
    kInsecure = 0x17,
};

// What the kernel lets the SVCs do with pages of a state: the capability bits Horizon's own
// states carry above the svc::MemoryState (KMemoryState).
inline constexpr std::uint32_t kStateCanReprotect = 1U << 8;
inline constexpr std::uint32_t kStateCanAlias = 1U << 15;
inline constexpr std::uint32_t kStateCanTransfer = 1U << 17;
inline constexpr std::uint32_t kStateCanChangeAttribute = 1U << 24;
inline constexpr std::uint32_t kStateCanPermissionLock = 1U << 27;

// The kernel's state for an svc::MemoryState: its value and capability bits, as Horizon has them.
[[nodiscard]] std::uint32_t KernelState(MemoryState state);

// svc::MemoryPermission bits.
inline constexpr std::uint32_t kPermissionNone = 0;
inline constexpr std::uint32_t kPermissionRead = 1;
inline constexpr std::uint32_t kPermissionWrite = 2;
inline constexpr std::uint32_t kPermissionExecute = 4;

// svc::MemoryAttribute bits.
inline constexpr std::uint32_t kAttributeLocked = 1;
inline constexpr std::uint32_t kAttributeIpcLocked = 2;
inline constexpr std::uint32_t kAttributeDeviceShared = 4;
inline constexpr std::uint32_t kAttributeUncached = 8;
inline constexpr std::uint32_t kAttributePermissionLocked = 0x10;

// What a block's pages are. Neighbouring blocks with equal properties are one block.
struct MemoryProperties {
    MemoryState state = MemoryState::kFree;
    std::uint32_t permission = kPermissionNone;
    std::uint32_t attribute = 0;
    std::uint16_t ipc_count = 0;     // IPC mappings of the pages
    std::uint16_t device_count = 0;  // device mappings of the pages

    friend bool operator==(const MemoryProperties&, const MemoryProperties&) = default;
};

struct MemoryInfo {
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    MemoryProperties properties;

    friend bool operator==(const MemoryInfo&, const MemoryInfo&) = default;
};

// What a change of properties does to the mappings in its range (Horizon's
// KMemoryBlockDisableMergeAttribute_Normal): pages a mapping starts never join the block before
// them, even with equal properties, so two mappings next to each other stay two blocks.
enum class Mapping : std::uint8_t {
    kUnchanged,  // the same mappings, other properties (permissions, attributes)
    kMap,        // a new mapping starts at the range
    kUnmap,      // the range is mapped no longer and joins its neighbours like any pages
    kLock,       // pages lent by svcMapMemory start at the range (KMemoryBlockDisableMergeAttribute_Locked)
    kUnlock,     // the range is lent no longer
};

class MemoryMap {
   public:
    // All of `space` Free, in one block.
    explicit MemoryMap(Region space);

    [[nodiscard]] Region space() const { return space_; }

    // The block holding `address`. Outside the space, Horizon's answer: an Inaccessible block from
    // the end of the space to the end of the 64-bit range (base = end, size = 0 - end).
    [[nodiscard]] MemoryInfo Query(std::uint64_t address) const;

    // Query, unless another thread is changing the map just then (nothing): for fault reports, whose
    // thread may be the one changing it.
    [[nodiscard]] std::optional<MemoryInfo> TryQuery(std::uint64_t address) const;

    // Gives whole pages [address, address + size) `properties`: blocks are split at both ends,
    // then blocks with equal properties join, except where a mapping starts. Errc::kInvalidArgument
    // for a range that is empty, not page-aligned or not inside the space.
    Status Set(std::uint64_t address, std::uint64_t size, const MemoryProperties& properties,
               Mapping mapping = Mapping::kUnchanged);

    // The lowest address in `region` where `size` bytes of Free pages fit with `guard` Free bytes
    // before and after them, as Horizon's kernel finds room for what it maps (FindFreeArea, without
    // its random placement); nothing when they fit nowhere.
    [[nodiscard]] std::optional<std::uint64_t> FindFree(Region region, std::uint64_t size, std::uint64_t guard) const;

    // Whether every page of [address, address + size) has all of `permission`.
    [[nodiscard]] bool HasPermission(std::uint64_t address, std::uint64_t size, std::uint32_t permission) const;

    // The properties every page of [address, address + size) shares, or nothing when the range
    // spans blocks that differ (or leaves the space).
    [[nodiscard]] std::optional<MemoryProperties> Uniform(std::uint64_t address, std::uint64_t size) const;

    // Every block, in address order.
    [[nodiscard]] std::vector<MemoryInfo> Blocks() const;

    // The bytes in blocks of `state`.
    [[nodiscard]] std::uint64_t SizeOf(MemoryState state) const;

   private:
    static constexpr std::uint8_t kSeparateMapping = 1;  // KMemoryBlockDisableMergeAttribute_Normal
    static constexpr std::uint8_t kSeparateLocked = 2;   // KMemoryBlockDisableMergeAttribute_Locked

    struct Block {
        MemoryProperties properties;
        std::uint8_t separate = 0;  // starts a mapping or lent pages (kSeparate*): never joins the block before it
    };
    using BlockTable = std::map<std::uint64_t, Block>;  // by base; a block ends where the next starts

    // Makes `address` (inside the space, or its end) the base of a block; returns that block.
    BlockTable::iterator Split(std::uint64_t address);
    [[nodiscard]] std::uint64_t End(BlockTable::const_iterator block) const;

    Region space_;
    mutable std::mutex mutex_;
    BlockTable blocks_;  // guarded by mutex_
};

}  // namespace biwa::rt
