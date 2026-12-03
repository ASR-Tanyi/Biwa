// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "biwa/a64/cpu.h"
#include "biwa/core/error.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/handles.h"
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
    std::uint32_t main_thread_priority = 0;         // 0 (highest) to 63
    std::int32_t ideal_core = 0;                    // the main thread's
    std::uint32_t handle_table_size = 0;            // 0: HandleTable::kMaxSize
    std::array<std::uint64_t, 4> random_entropy{};  // drawn once, when the process is made
    bool is_application = true;
};

// A guest thread as the kernel knows it. For now there is the main thread, which runs on the host
// thread that boots the game.
class Thread : public KernelObject {
   public:
    std::uint32_t priority = 0;
    std::int32_t ideal_core = 0;
    std::uint64_t thread_local_region = 0;  // its 0x200 bytes: TPIDRRO_EL0
    std::uint64_t stack_top = 0;
};

// Horizon's ThreadLocalRegion: where the kernel puts a thread's handle in it (after the IPC
// message's 0x100 bytes and the kernel's flags).
inline constexpr std::uint64_t kThreadLocalRegionSize = 0x200;
inline constexpr std::uint64_t kThreadLocalHandleOffset = 0x110;

class Kernel {
   public:
    // A process with nothing mapped yet: its address space (kAddressSpace) all Free, its handle
    // table empty.
    explicit Kernel(const ProcessInfo& process);

    [[nodiscard]] const ProcessInfo& process() const { return process_; }
    [[nodiscard]] MemoryMap& memory() { return memory_; }
    [[nodiscard]] const MemoryMap& memory() const { return memory_; }
    [[nodiscard]] HandleTable& handles() { return handles_; }

    // Starts the process as Horizon's KProcess::Run does, once the modules are mapped:
    // - the process-local region (svcGetInfo's UserExceptionContextAddress), the first 0x200 bytes
    //   of a thread-local page (MemoryState::kThreadLocal, RW-) in the kernel's region;
    // - the main thread's stack, the NPDM's size (MemoryState::kStack, RW-) in the stack region,
    //   with Free guard pages around it;
    // - the main thread: its zeroed thread-local region, the next 0x200 bytes, and its handle,
    //   the first in the table, which the region also holds at 0x110.
    // `c` gets its registers: pc = `entry`, x0 = 0, x1 = its handle, sp = the stack's top,
    // TPIDRRO_EL0 = its region; the rest zero. Errc::kIo when the host would not commit the pages.
    Result<std::shared_ptr<Thread>> StartMainThread(std::uint64_t entry, BiwaCpu& c);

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
    // Maps `size` bytes for the kernel in `region` between guard pages, committed read-write.
    Result<std::uint64_t> MapKernelPages(Region region, std::uint64_t size, MemoryState state);
    // A zeroed 0x200-byte thread-local region: the next free one of a thread-local page, or the
    // first of a new page.
    Result<std::uint64_t> CreateThreadLocalRegion();

    ProcessInfo process_;
    MemoryMap memory_;
    HandleTable handles_;
    mutable std::mutex mutex_;                // guards the fields below
    std::vector<std::uint64_t> local_pages_;  // thread-local pages, in the order they were mapped
    std::vector<std::uint8_t> local_used_;    // per page, a bit for each of its eight regions
    std::uint64_t process_local_region_ = 0;
};

// Makes rt_svc go to `kernel` (biwa/rt/dispatch.h, SetSupervisorCall); null for none, so SVCs stop
// the code. The kernel must outlive the guest code that calls it.
void InstallKernel(Kernel* kernel);

}  // namespace biwa::rt
