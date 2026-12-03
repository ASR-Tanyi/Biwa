// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <string_view>

// Host faults (docs/design/09-testing-and-debugging.md, "Crash reports"): access violations,
// illegal instructions and the like, as the host reports them, for the runtime to turn into guest
// data abort reports. Windows: a vectored exception handler that only looks at fault codes (C++
// exceptions, debugger events and guard pages pass through untouched), and the unhandled exception
// filter as the last chance. Linux: SIGSEGV, SIGBUS, SIGILL and SIGFPE on an alternate signal
// stack, passed on to the handler that was there before (a sanitizer's, or the default) when the
// runtime does not claim them.

namespace biwa::platform {

struct Fault {
    enum class Kind : std::uint8_t {
        kAccess,               // an access the page does not allow, or to no page
        kIllegalInstruction,   // an instruction the host does not run, or a privileged one
        kIntegerDivideByZero,  // also an integer division that overflows (x86 raises the same)
        kStackOverflow,
        kOther,
    };
    enum class Access : std::uint8_t { kUnknown, kRead, kWrite, kExecute };

    Kind kind = Kind::kOther;
    Access access = Access::kUnknown;
    bool address_known = false;  // an access fault's address (not for x86's non-canonical ones)
    std::uintptr_t address = 0;
    std::uintptr_t host_pc = 0;
    std::uint32_t code = 0;  // the signal, or the exception code
};

// What becomes of a fault.
enum class FaultAction : std::uint8_t {
    kPass,  // not the handler's: the host deals with it as it would have
    kEnd,   // the handler has reported it: the process ends with the exit code it gave
};

// `first_chance`: on Windows, before any frame's own exception handler had its turn (one may still
// handle the fault: report only what is certainly the handler's); false on the last chance, and
// always on Linux, where nothing else would handle it.
using FaultHandler = FaultAction (*)(const Fault& fault, bool first_chance, int& exit_code);

// Installs `handler` for every thread of the process. Once; later calls change the handler.
void InstallFaultHandler(FaultHandler handler);

// Gives the calling thread what a fault handler needs to run when its stack is exhausted: an
// alternate signal stack, or a stack guarantee on Windows. HostThread's threads have it; other
// threads that run guest code call it.
void PrepareThreadForFaults();

// Writes `text` to the standard error with the system's own call: no buffering or allocation, so
// fault handlers may use it.
void WriteError(std::string_view text);

// Ends the process at once with `code`, running nothing else (no atexit handlers or destructors).
[[noreturn]] void EndProcess(int code);

}  // namespace biwa::platform
