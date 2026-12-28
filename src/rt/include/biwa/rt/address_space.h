// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "biwa/core/error.h"
#include "biwa/platform/virtual_memory.h"

// The guest's address space (docs/design/05-runtime-os.md, "Guest address space"): one window of
// 64 GiB at 0x10_0000_0000 holds everything the guest can reach, guest addresses being host
// addresses (in builds with AddressSanitizer, host = guest + biwa_guest_offset).

namespace biwa::rt {

struct Region {
    std::uint64_t base = 0;
    std::uint64_t size = 0;

    [[nodiscard]] constexpr std::uint64_t end() const { return base + size; }
    [[nodiscard]] constexpr bool Contains(std::uint64_t address, std::uint64_t length = 1) const {
        return address >= base && length <= size && address - base <= size - length;
    }
    // Whether [address, address + length) shares a byte with it (length > 0, no wrap).
    [[nodiscard]] constexpr bool Overlaps(std::uint64_t address, std::uint64_t length) const {
        return address < end() && base < address + length;
    }
};

inline constexpr std::uint64_t kGiB = std::uint64_t{1} << 30;
inline constexpr Region kWindow{0x10'0000'0000, 64 * kGiB};

// The address space Horizon gives an application with 39-bit addresses, [0, 2^39): what
// svcQueryMemory covers. The guest sees the pages outside the window as Free; nothing maps them,
// since every region lies inside the window.
inline constexpr Region kAddressSpace{0, std::uint64_t{1} << 39};

// The window's regions. svcGetInfo reports Horizon's four: the ASLR region (the whole window,
// where code and everything else may go), and inside it the heap, alias and stack regions, which
// do not overlap.
inline constexpr Region kCodeRegion{kWindow.base, 4 * kGiB};                   // the modules, in load order
inline constexpr Region kNroRegion{kWindow.base + (4 * kGiB), 4 * kGiB};       // NROs at slots from their build IDs
inline constexpr Region kHeapRegion{kWindow.base + (8 * kGiB), 8 * kGiB};      // svcSetHeapSize
inline constexpr Region kAliasRegion{kWindow.base + (16 * kGiB), 16 * kGiB};   // svcMapMemory, svcMapPhysicalMemory
inline constexpr Region kStackRegion{kWindow.base + (32 * kGiB), 2 * kGiB};    // thread stacks the SDK maps
inline constexpr Region kKernelRegion{kWindow.base + (34 * kGiB), 30 * kGiB};  // TLS, shared memory, the runtime's
inline constexpr Region kAslrRegion = kWindow;

// The window, reserved with no page committed: the host address of kWindow.base. On Windows the
// executable's first TLS callback reserves it, before the C runtime starts and before any other
// thread or injected DLL could take the range; elsewhere the first call does. Errc::kIo when the
// system would not give the range (or, with AddressSanitizer, any 64 GiB).
//
// The TLS callback lives beside this function, so an executable that calls it keeps the callback:
// a static library's object nobody refers to would be left out, callback and all.
Result<std::byte*> GuestWindow();

// Whether the TLS callback reserved the window (Windows), rather than a later call.
bool WindowReservedBeforeMain();

// Commits, decommits or protects whole pages of guest addresses inside the window.
Status CommitGuest(std::uint64_t address, std::uint64_t size, platform::Protection protection);
Status DecommitGuest(std::uint64_t address, std::uint64_t size);
Status ProtectGuest(std::uint64_t address, std::uint64_t size, platform::Protection protection);

// The heap's blocks that the GPU has whole (gpu::Device::ImportAhead).
inline constexpr std::uint64_t kHeapBlock = std::uint64_t{64} << 20U;
// Commits the block of the heap region that [address, address + size) lies in, what the game has
// not mapped of it too, and keeps its pages from now on: the GPU goes on seeing those it was given.
// Decommitting them clears them, and protecting them does nothing. None when the range is not in
// one block, or the memory cannot be had.
std::optional<Region> HoldHeap(std::uint64_t address, std::uint64_t size);

}  // namespace biwa::rt
