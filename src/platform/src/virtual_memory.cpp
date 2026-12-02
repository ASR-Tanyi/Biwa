// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/platform/virtual_memory.h"

#include <cerrno>
#include <format>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace biwa::platform {
namespace {

bool Aligned(const void* at, std::size_t size) {
    return reinterpret_cast<std::uintptr_t>(at) % kPageSize == 0 && size % kPageSize == 0 && size != 0;
}

std::unexpected<Error> Unaligned(std::string_view what, const void* at, std::size_t size) {
    return Failf(Errc::kInvalidArgument, "{} {:#x} bytes at {}: not whole pages", what, size, at);
}

#ifdef _WIN32

std::unexpected<Error> SystemError(std::string_view what, const void* at, std::size_t size) {
    return Failf(Errc::kIo, "{} {:#x} bytes at {}: Windows error {}", what, size, at, GetLastError());
}

DWORD PageProtection(Protection protection) {
    switch (protection) {
        case Protection::kRead:
            return PAGE_READONLY;
        case Protection::kReadWrite:
            return PAGE_READWRITE;
        default:
            return PAGE_NOACCESS;
    }
}

#else

std::unexpected<Error> SystemError(std::string_view what, const void* at, std::size_t size) {
    const int code = errno;
    return Failf(Errc::kIo, "{} {:#x} bytes at {}: {} (errno {})", what, size, at,
                 std::generic_category().message(code), code);
}

int PageProtection(Protection protection) {
    switch (protection) {
        case Protection::kRead:
            return PROT_READ;
        case Protection::kReadWrite:
            return PROT_READ | PROT_WRITE;
        default:
            return PROT_NONE;
    }
}

// Fresh reserved pages over [at, at + size): no access, no backing until committed.
void* MapReserved(void* at, std::size_t size, int fixed) {
    void* p = mmap(at, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | fixed, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}

#endif

}  // namespace

Result<std::byte*> Reserve(void* at, std::size_t size) {
    if (!Aligned(at, size)) {
        return Unaligned("reserving", at, size);
    }
#ifdef _WIN32
    void* p = VirtualAlloc(at, size, MEM_RESERVE, PAGE_NOACCESS);
#else
    void* p = MapReserved(at, size, at != nullptr ? MAP_FIXED_NOREPLACE : 0);
#endif
    if (p == nullptr) {
        return SystemError("reserving", at, size);
    }
    if (at != nullptr && p != at) {  // an old kernel took MAP_FIXED_NOREPLACE as a hint
        const Status released = Release(static_cast<std::byte*>(p), size);  // what it was is all there is to say
        (void)released;
        return Failf(Errc::kIo, "reserving {:#x} bytes at {}: the system gave {}", size, at, p);
    }
    return static_cast<std::byte*>(p);
}

Status Release(std::byte* base, std::size_t size) {
    if (!Aligned(base, size)) {
        return Unaligned("releasing", base, size);
    }
#ifdef _WIN32
    if (VirtualFree(base, 0, MEM_RELEASE) == 0) {
#else
    if (munmap(base, size) != 0) {
#endif
        return SystemError("releasing", base, size);
    }
    return {};
}

Status Commit(std::byte* at, std::size_t size, Protection protection) {
    if (!Aligned(at, size)) {
        return Unaligned("committing", at, size);
    }
#ifdef _WIN32
    const bool done = VirtualAlloc(at, size, MEM_COMMIT, PageProtection(protection)) == at;
#else
    const bool done = mprotect(at, size, PageProtection(protection)) == 0;
#endif
    if (!done) {
        return SystemError("committing", at, size);
    }
    return {};
}

Status Decommit(std::byte* at, std::size_t size) {
    if (!Aligned(at, size)) {
        return Unaligned("decommitting", at, size);
    }
#ifdef _WIN32
    const bool done = VirtualFree(at, size, MEM_DECOMMIT) != 0;  // never MEM_RELEASE on part of it
#else
    const bool done = MapReserved(at, size, MAP_FIXED) == at;  // new pages: the old contents are gone
#endif
    if (!done) {
        return SystemError("decommitting", at, size);
    }
    return {};
}

Status Protect(std::byte* at, std::size_t size, Protection protection) {
    if (!Aligned(at, size)) {
        return Unaligned("protecting", at, size);
    }
#ifdef _WIN32
    DWORD old = 0;
    const bool done = VirtualProtect(at, size, PageProtection(protection), &old) != 0;
#else
    const bool done = mprotect(at, size, PageProtection(protection)) == 0;
#endif
    if (!done) {
        return SystemError("protecting", at, size);
    }
    return {};
}

}  // namespace biwa::platform
