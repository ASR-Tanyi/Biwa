// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>

#include "biwa/core/error.h"

// Address space reserved once, then pages committed, decommitted and protected inside it
// (docs/design/05-runtime-os.md, "Guest address space"): VirtualAlloc and VirtualFree on Windows,
// mmap and mprotect elsewhere. Sizes and addresses are multiples of kPageSize; a reservation is
// only ever released whole.

namespace biwa::platform {

inline constexpr std::size_t kPageSize = 0x1000;

enum class Protection : std::uint8_t {
    kNone,
    kRead,
    kReadWrite,
};

// Reserves `size` bytes at `at`, or anywhere when `at` is null, committing none. A reservation
// elsewhere than `at`, or none, is Errc::kIo naming the system's error.
Result<std::byte*> Reserve(void* at, std::size_t size);

// Gives a whole reservation back.
Status Release(std::byte* base, std::size_t size);

// Commits pages inside a reservation with `protection`. Pages committed for the first time, or
// again after Decommit, read as zero; pages already committed keep their contents and get
// `protection`.
Status Commit(std::byte* at, std::size_t size, Protection protection);

// Returns pages to reserved: their contents are gone, and the address space stays reserved.
Status Decommit(std::byte* at, std::size_t size);

// Changes the protection of committed pages.
Status Protect(std::byte* at, std::size_t size, Protection protection);

}  // namespace biwa::platform
