// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/address_space.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>

#include "biwa/a64/a64_sem.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace biwa::rt {
namespace {

static_assert(kAddressSpace.Contains(kWindow.base, kWindow.size), "a Switch application's address space has 39 bits");
static_assert(kHeapRegion.end() <= kAliasRegion.base && kAliasRegion.end() <= kStackRegion.base,
              "the heap, alias and stack regions do not overlap");
static_assert(kAslrRegion.Contains(kHeapRegion.base, kHeapRegion.size) &&
              kAslrRegion.Contains(kAliasRegion.base, kAliasRegion.size) &&
              kAslrRegion.Contains(kStackRegion.base, kStackRegion.size));
static_assert(kKernelRegion.end() == kWindow.end());

// Set by the TLS callback before the C runtime starts (plain data only), or by GuestWindow.
std::byte* g_window = nullptr;
bool g_reserved_before_main = false;
std::mutex g_mutex;
// The heap's blocks that are held (HoldHeap), and what keeps pages from going while one is made so.
std::mutex g_held_mutex;
std::array<bool, kHeapRegion.size / kHeapBlock> g_held{};
static_assert(kHeapRegion.base % kHeapBlock == 0);

#ifdef _WIN32

void NTAPI ReserveOnLoad(PVOID /*module*/, DWORD reason, PVOID /*reserved*/) {
#ifndef BIWA_GUEST_OFFSET
    if (reason == DLL_PROCESS_ATTACH && g_window == nullptr) {
        void* const at = reinterpret_cast<void*>(kWindow.base);  // NOLINT(performance-no-int-to-ptr): its address
        g_window = static_cast<std::byte*>(VirtualAlloc(at, kWindow.size, MEM_RESERVE, PAGE_NOACCESS));
        g_reserved_before_main = g_window != nullptr;
    }
#else
    (void)reason;
#endif
}

#endif

// The host address of a guest range inside the window, or an error.
Result<std::byte*> Host(std::uint64_t address, std::uint64_t size) {
    if (!kWindow.Contains(address, size)) {
        return Failf(Errc::kInvalidArgument, "{:#x} bytes at {:#x}: outside the guest window", size, address);
    }
    Result<std::byte*> window = GuestWindow();
    if (!window) {
        return window;
    }
    return *window + (address - kWindow.base);
}

// Calls `held` for the parts of the range in blocks of the heap that are held, and `other` for the
// rest, in order, until one fails; under their mutex.
template <class Held, class Other>
Status ByBlock(std::uint64_t address, std::uint64_t size, const Held& held, const Other& other) {
    const std::uint64_t end = address + size;
    const auto block_held = [](std::uint64_t at) {
        return kHeapRegion.Contains(at) && g_held.at((at - kHeapRegion.base) / kHeapBlock);
    };
    while (address < end) {
        const bool here = block_held(address);
        std::uint64_t next = address;
        do {
            next = kHeapRegion.Contains(next) ? (next / kHeapBlock * kHeapBlock) + kHeapBlock
                   : next < kHeapRegion.base  ? kHeapRegion.base
                                              : end;
        } while (next < end && block_held(next) == here);
        next = std::min(next, end);
        BIWA_RETURN_IF_ERROR(here ? held(address, next - address) : other(address, next - address));
        address = next;
    }
    return {};
}

}  // namespace

}  // namespace biwa::rt

#ifdef _WIN32
// The executable's TLS callbacks run in .CRT$XLA..XLZ order before its entry point.
extern "C" __attribute__((section(".CRT$XLB"), used)) const PIMAGE_TLS_CALLBACK biwa_reserve_guest_window =
    biwa::rt::ReserveOnLoad;
#endif

namespace biwa::rt {

Result<std::byte*> GuestWindow() {
    const std::scoped_lock lock(g_mutex);
    if (g_window == nullptr) {
#ifdef BIWA_GUEST_OFFSET
        void* const at = nullptr;  // anywhere; accesses add the difference
#else
        void* const at = reinterpret_cast<void*>(kWindow.base);  // NOLINT(performance-no-int-to-ptr): its address
#endif
        Result<std::byte*> reserved = platform::Reserve(at, kWindow.size);
        if (!reserved) {
            return std::unexpected(std::move(reserved).error().WithContext("the guest window"));
        }
        g_window = *reserved;
#ifdef BIWA_GUEST_OFFSET
        biwa_guest_offset = reinterpret_cast<std::uintptr_t>(g_window) - kWindow.base;
#endif
    }
    return g_window;
}

bool WindowReservedBeforeMain() { return g_reserved_before_main; }

Status CommitGuest(std::uint64_t address, std::uint64_t size, platform::Protection protection) {
    Result<std::byte*> host = Host(address, size);
    if (!host) {
        return std::unexpected(std::move(host).error());
    }
    return platform::Commit(*host, size, protection);
}

Status DecommitGuest(std::uint64_t address, std::uint64_t size) {
    Result<std::byte*> host = Host(address, size);
    if (!host) {
        return std::unexpected(std::move(host).error());
    }
    const std::scoped_lock lock(g_held_mutex);
    const auto at = [&](std::uint64_t part) { return *host + (part - address); };
    return ByBlock(
        address, size,
        [&](std::uint64_t part, std::uint64_t length) {
            std::memset(at(part), 0, length);
            return Status{};
        },
        [&](std::uint64_t part, std::uint64_t length) { return platform::Decommit(at(part), length); });
}

Status ProtectGuest(std::uint64_t address, std::uint64_t size, platform::Protection protection) {
    Result<std::byte*> host = Host(address, size);
    if (!host) {
        return std::unexpected(std::move(host).error());
    }
    const std::scoped_lock lock(g_held_mutex);
    return ByBlock(
        address, size, [](std::uint64_t, std::uint64_t) { return Status{}; },
        [&](std::uint64_t part, std::uint64_t length) {
            return platform::Protect(*host + (part - address), length, protection);
        });
}

std::optional<Region> HoldHeap(std::uint64_t address, std::uint64_t size) {
    if (size == 0 || !kHeapRegion.Contains(address, size)) {
        return std::nullopt;
    }
    const Region block{address / kHeapBlock * kHeapBlock, kHeapBlock};
    if (!block.Contains(address, size)) {
        return std::nullopt;
    }
    const std::scoped_lock lock(g_held_mutex);
    bool& held = g_held.at((block.base - kHeapRegion.base) / kHeapBlock);
    if (!held) {
        if (!CommitGuest(block.base, block.size, platform::Protection::kReadWrite)) {
            return std::nullopt;
        }
        held = true;
    }
    return block;
}

}  // namespace biwa::rt
