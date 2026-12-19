// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "biwa/a64/lifted.h"
#include "biwa/platform/fault.h"
#include "biwa/rt/dispatch.h"

// Stop and crash reports (docs/design/09-testing-and-debugging.md, "Debugging tools"): what stopped
// the guest and where, its registers, a backtrace from its frame records and the SVCs its thread
// made last. A guest stop is reported where the thread catches it; a host fault in guest code (a
// data abort, as the console would raise it) from the fault handler, on the faulting thread. Both
// build the report in a fixed buffer and write it with the system's own call, since a fault
// handler must not allocate or take locks it might already hold.

namespace biwa::rt {

// Horizon's name of SVC `imm` ("SetHeapSize"), or null when there is none.
[[nodiscard]] const char* SvcName(std::uint32_t imm);

// One SVC a thread made: rt_svc records each, on the thread, with no lock.
struct SvcRecord {
    std::uint64_t pc = 0;                      // after the SVC
    std::array<std::uint64_t, 6> arguments{};  // x0-x5 at the call
    std::uint64_t result = 0;                  // x0 afterwards
    std::uint32_t imm = 0;
    bool returned = false;  // false: it stopped the code (or another SVC came first: a nested run)
};
inline constexpr std::size_t kRecentSvcs = 16;
void RecordSvcStart(const BiwaCpu& c, std::uint32_t imm);
void RecordSvcEnd(const BiwaCpu& c);
// The calling thread's last SVCs, oldest first; returns how many there are.
std::size_t RecentSvcs(std::span<SvcRecord, kRecentSvcs> out);
void ForgetRecentSvcs();

// The guest CPU the calling thread runs, while it runs guest code (Run sets it), for fault reports.
class RunningGuest {
   public:
    explicit RunningGuest(BiwaCpu& c);
    ~RunningGuest();
    RunningGuest(const RunningGuest&) = delete;
    RunningGuest& operator=(const RunningGuest&) = delete;
    RunningGuest(RunningGuest&&) = delete;
    RunningGuest& operator=(RunningGuest&&) = delete;

   private:
    BiwaCpu* outer_;
};
[[nodiscard]] BiwaCpu* RunningCpu();

// Text in a fixed buffer, for fault handlers: no allocation. What does not fit is cut off.
class ReportText {
   public:
    ReportText& Add(std::string_view text);
    ReportText& Hex(std::uint64_t value);                      // 0x1a4
    ReportText& Hex(std::uint64_t value, int digits);          // fixed width, no 0x: 00000000000001a4
    ReportText& Decimal(std::uint64_t value, int digits = 0);  // at least `digits`, zero-padded
    void Clear() { size_ = 0; }
    [[nodiscard]] std::string_view view() const { return {buffer_.data(), size_}; }

   private:
    std::array<char, std::size_t{16} * 1024> buffer_{};
    std::size_t size_ = 0;
};

// The game the reports describe: its modules, its lifted functions and the modules' function
// symbols (the executable's tables, which outlive the run). Sorts the functions by their host
// address once, so that a fault report finds the guest function of a host pc without allocating.
void SetReportGame(std::span<const BiwaModule> modules, std::span<const BiwaLiftedFunction> functions,
                   std::span<const BiwaSymbol> symbols = {});

// The guest address of the game's function symbol `name` (as the module spells it), 0 when no module
// has one by that name.
[[nodiscard]] std::uint64_t FunctionSymbol(std::string_view name);

// The guest function (its entry) whose lifted code holds host address `pc`, or 0 when `pc` is not
// in lifted code. Lifted functions are in their own section (BIWA_LIFTED_CODE, biwa/a64/lifted.h),
// so the nearest function below `pc` there is the one.
[[nodiscard]] std::uint64_t LiftedFunctionAt(std::uintptr_t pc);

// "main+0x1a4" for a guest address in a module, else the address; then, when a symbol's function
// holds it, " [_ZN2nn2os4WaitEv+0x24]" (the name as the module spells it). Returns whether a symbol
// named it.
bool AddWhere(ReportText& text, std::uint64_t address);

// The guest backtrace: `pc`, then the return addresses of the frame records chained from c's x29
// (and x30 first when the function at `pc` has not saved it yet). A record is read only where the
// memory map says the guest may read it, at an aligned address above the one before, up to `out`'s
// size: a corrupt chain ends the backtrace rather than faulting again. Returns the frames.
std::size_t Backtrace(const BiwaCpu& c, std::uint64_t pc, std::span<std::uint64_t> out);

// svc::BreakReason's names, and its flag for breaks that only notify a debugger.
inline constexpr std::uint32_t kBreakNotificationOnly = 0x8000'0000;
[[nodiscard]] const char* BreakReasonName(std::uint32_t reason);  // without the flag; null for none

// The line svcBreak logs for a notification (c's x0-x2 are the reason, address and size).
void WriteBreakNotification(ReportText& text, const BiwaCpu& c, std::uint64_t thread);

// The line svcOutputDebugString logs: the guest's text (x0, x1 bytes; at most 4 KiB of it), with
// bytes below 0x20 but tabs and newlines escaped, or what kept it from being read.
void WriteDebugString(ReportText& text, const BiwaCpu& c, std::uint64_t thread);

// A guest stop's report, for thread `thread` (its svcGetThreadId; 0 for none): what stopped and
// where, then the registers, the backtrace and the recent SVCs. A break shows its reason, address
// and size, and the nn::Result there when the size is 4 (where the SDK's aborts put it), else up
// to 32 bytes of what is there.
void WriteStopReport(ReportText& text, const GuestStop& stop, const BiwaCpu& c, std::uint64_t thread);

// Reports host faults of guest code (platform::InstallFaultHandler): an access from guest code to a
// guest address, or any fault in lifted code, is a guest data abort, reported with the address's
// memory block, the guest context and exit code 3. Other faults on a thread running guest code get
// the guest context printed, then the host deals with them as it would have.
void InstallFaultReports();

// The handler InstallFaultReports installs, for tests.
platform::FaultAction ReportFault(const platform::Fault& fault, bool first_chance, int& exit_code);

}  // namespace biwa::rt
