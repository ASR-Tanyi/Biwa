// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <span>
#include <string>
#include <utility>

#include "biwa/a64/lifted.h"

// Dispatch between lifted code and the interpreter (docs/design/04-cpu-recompiler.md, "Dispatch"):
// rt_jump and rt_call (biwa/a64/lifted.h) map a guest address to a lifted function or a takeover,
// through a per-thread cache and then a binary search of the executable's table; where there is
// none, the interpreter runs the code, calling lifted functions again when it reaches them.

namespace biwa::rt {

// The game executable's code (biwa/a64/lifted.h, "The game executable's tables").
struct Code {
    std::span<const BiwaLiftedFunction> functions{};  // sorted by address
    std::span<const BiwaHookEntry> hooks{};           // sorted by address; the interpreter runs them too
    bool strict_fp = false;                           // lifted code's FP model: exact, or the fast path
    std::span<const BiwaResumeSite> resume_sites{};   // sorted by address
};

// Makes `code` what dispatch runs; every thread's cache starts again. Called before guest code
// runs, or between runs. With no functions, everything runs on the interpreter.
void SetCode(const Code& code);

// Host functions guest code calls at guest addresses of the runtime's (NVN's functions): slot i at
// `base` + 4 * i, null while it has none. Lookup looks there before the executable's table; a
// slot's function, once set, does not change. `slots` must outlive the code; none: no host functions.
void SetHostFunctions(std::uint64_t base, std::span<const std::atomic<BiwaLifted*>> slots);

// The lifted function, takeover or host function at `address`, or null.
BiwaLifted* Lookup(std::uint64_t address);

// Runs guest code from c.pc until it returns to `ret`, the way a call from the host into the guest
// does: X30 should hold `ret` too. Afterwards pc is `ret`. Sets the guest's FP environment for lifted code and gives
// the host's back afterwards, also when guest code stops (GuestStop).
void Run(BiwaCpu& c, std::uint64_t ret);

// Calls the guest function at `function` from host code on a guest thread (a takeover that has to
// run guest code, such as the SDK's own nn::os::SignalEvent): `arguments` in x0 onwards, its stack
// below c's stack pointer. Returns its x0; c is as it was before the call, pc included.
std::uint64_t CallGuest(BiwaCpu& c, std::uint64_t function, std::span<const std::uint64_t> arguments);

// Why guest code stopped. Thrown from rt_trap and from unhandled SVCs, through lifted code (built
// with -fexceptions) and the interpreter, to whoever started the code.
struct GuestStop : std::exception {
    enum class Kind : std::uint8_t {
        kTrap,            // rt_trap: `detail` is BIWA_TRAP_*
        kSupervisorCall,  // an SVC with no handler: `detail` is its immediate
        kResume,          // a branch to a resume site with no guarded call of its SP on this thread
        kInfo,            // svcGetInfo for something Biwa does not report yet: `detail` is the info type
        kBreak,           // svcBreak that is not only a notification: `detail` is the reason
        kIpc,             // an IPC request Biwa does not serve yet: `subject` says which
        kUnsupported,     // an SVC with arguments Biwa does not handle yet: `subject` says how
        kNvn,             // an NVN call Biwa does not handle (yet): `subject` says which
        kExit,            // svcExitProcess: the game ended
        kExitThread,      // svcExitThread: the thread ended
    };
    GuestStop() = default;
    GuestStop(Kind stop_kind, std::uint32_t stop_detail, std::uint64_t stop_pc, std::string stop_subject = {})
        : kind(stop_kind), detail(stop_detail), pc(stop_pc), subject(std::move(stop_subject)) {}
    [[nodiscard]] const char* what() const noexcept override {
        switch (kind) {
            case Kind::kTrap:
                return "guest code stopped at a trap";
            case Kind::kSupervisorCall:
                return "guest code made an SVC nothing handles";
            case Kind::kResume:
                return "guest code resumed where no call of its stack pointer can take it";
            case Kind::kInfo:
                return "guest code asked svcGetInfo for something Biwa does not report";
            case Kind::kBreak:
                return "guest code called svcBreak";
            case Kind::kIpc:
                return "guest code made an IPC request Biwa does not serve";
            case Kind::kUnsupported:
                return "guest code made an SVC Biwa does not handle that way yet";
            case Kind::kNvn:
                return "guest code called NVN in a way Biwa does not handle";
            case Kind::kExit:
                return "the game ended its process";
            case Kind::kExitThread:
                return "the thread ended";
        }
        return "guest code stopped";
    }

    Kind kind = Kind::kTrap;
    std::uint32_t detail = 0;
    std::uint64_t pc = 0;  // the instruction that stopped (for an SVC, the one after it)
    std::string subject;   // what it is about, in words (kIpc, kUnsupported, kNvn)
};

// What rt_svc does: the kernel's handler, once there is one. Without one, an SVC stops the code.
using SupervisorCall = void (*)(BiwaCpu& c, std::uint32_t imm);
void SetSupervisorCall(SupervisorCall handler);

// The calling thread's dispatch counters, for tests and reports.
struct Stats {
    std::uint64_t lookups = 0;         // Lookup calls
    std::uint64_t searches = 0;        // ... that missed the cache and searched the table
    std::uint64_t interpreted = 0;     // times the interpreter started at an address with no function
    std::uint64_t steps = 0;           // instructions it ran
    std::uint64_t resumes = 0;         // non-local resumes to a guarded call
    std::uint64_t deepest_guards = 0;  // the most guarded calls on the thread at once
};
Stats ThreadStats();
void ResetThreadStats();

}  // namespace biwa::rt
