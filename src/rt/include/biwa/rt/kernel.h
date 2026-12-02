// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstdint>

#include "biwa/a64/cpu.h"
#include "biwa/rt/memory_map.h"

// Horizon's kernel as guest code reaches it, through SVCs (docs/design/05-runtime-os.md, "SVCs"):
// each SVC follows Horizon's rules, with Atmosphère's kernel as the reference. So far the process's
// address space and what svcQueryMemory and svcGetInfo report about it.

namespace biwa::rt {

// Results SVCs return in w0: the kernel's module (1) and a description (bits 9 and up).
inline constexpr std::uint32_t kResultSuccess = 0;
inline constexpr std::uint32_t kResultInvalidHandle = 0xE401;       // 114
inline constexpr std::uint32_t kResultInvalidPointer = 0xE601;      // 115
inline constexpr std::uint32_t kResultInvalidCombination = 0xE801;  // 116
inline constexpr std::uint32_t kResultInvalidEnumValue = 0xF001;    // 120

inline constexpr std::uint32_t kInvalidHandle = 0;
inline constexpr std::uint32_t kCurrentProcessHandle = 0xFFFF8001;  // a pseudo-handle

// svcGetInfo's info types (svc::InfoType).
enum class InfoType : std::uint32_t {  // NOLINT(performance-enum-size): the SVC takes a u32 and casts it
    kCoreMask = 0,
    kPriorityMask = 1,
    kAliasRegionAddress = 2,
    kAliasRegionSize = 3,
    kHeapRegionAddress = 4,
    kHeapRegionSize = 5,
    kTotalMemorySize = 6,
    kUsedMemorySize = 7,
    kDebuggerAttached = 8,
    kResourceLimit = 9,
    kIdleTickCount = 10,
    kRandomEntropy = 11,
    kAslrRegionAddress = 12,
    kAslrRegionSize = 13,
    kStackRegionAddress = 14,
    kStackRegionSize = 15,
    kSystemResourceSizeTotal = 16,
    kSystemResourceSizeUsed = 17,
    kProgramId = 18,
    kInitialProcessIdRange = 19,
    kUserExceptionContextAddress = 20,
    kTotalNonSystemMemorySize = 21,
    kUsedNonSystemMemorySize = 22,
    kIsApplication = 23,
    kFreeThreadCount = 24,
    kThreadTickCount = 25,
    kIsSvcPermitted = 26,
    kIoRegionHint = 27,
    kAliasRegionExtraSize = 28,
    kRemoteRegionAddress = 29,
    kRemoteRegionSize = 30,
    kRemoteMemorySize = 31,
    kRemoteMemoryUsageMax = 32,
    kAllocateAlignment = 33,
    kTransferMemoryHint = 34,
    kAddressSpaceSize = 36,
    kShadowStackRegionAddress = 37,
    kShadowStackRegionSize = 38,
};

// The process: from its NPDM and the system Biwa reports (the loader fills it in).
struct ProcessInfo {
    std::uint64_t program_id = 0;
    std::uint64_t core_mask = 0;                    // the cores its threads may use, a bit each
    std::uint64_t priority_mask = 0;                // the thread priorities it may use, a bit each
    std::uint64_t memory_size = 0;                  // the memory it may use (TotalMemorySize)
    std::uint64_t main_stack_size = 0;              // counted as used memory, as Horizon counts it
    std::array<std::uint64_t, 4> random_entropy{};  // drawn once, when the process is made
    bool is_application = true;
};

class Kernel {
   public:
    // A process with nothing mapped yet: its address space is the guest window, all Free.
    explicit Kernel(const ProcessInfo& process);

    [[nodiscard]] const ProcessInfo& process() const { return process_; }
    [[nodiscard]] MemoryMap& memory() { return memory_; }
    [[nodiscard]] const MemoryMap& memory() const { return memory_; }

    // Guest code's `svc #imm` on the thread `c`: arguments and results in c's registers. An SVC
    // the kernel does not have stops the code (GuestStop::Kind::kSupervisorCall).
    void SupervisorCall(BiwaCpu& c, std::uint32_t imm);

    // svcQueryMemory (0x06): x0 = where to write the 0x28-byte svc::MemoryInfo, x2 = the address.
    // Returns w0 = the result, w1 = the page info (always 0).
    void QueryMemory(BiwaCpu& c) const;

    // svcGetInfo (0x29): w1 = the info type, w2 = a handle, x3 = the subtype. Returns w0 = the
    // result, x1 = the value. Info types Horizon has that Biwa does not report yet stop the code
    // (GuestStop::Kind::kInfo); others are an invalid enum value, as Atmosphère's kernel answers.
    void GetInfo(BiwaCpu& c) const;

   private:
    ProcessInfo process_;
    MemoryMap memory_;
};

// Makes rt_svc go to `kernel` (biwa/rt/dispatch.h, SetSupervisorCall); null for none, so SVCs stop
// the code. The kernel must outlive the guest code that calls it.
void InstallKernel(Kernel* kernel);

}  // namespace biwa::rt
