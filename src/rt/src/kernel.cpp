// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/kernel.h"

#include <atomic>
#include <optional>

#include "biwa/a64/a64_sem.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/dispatch.h"

namespace biwa::rt {
namespace {

std::atomic<Kernel*> g_kernel{nullptr};

void CallKernel(BiwaCpu& c, std::uint32_t imm) {
    Kernel* const kernel = g_kernel.load(std::memory_order_acquire);
    if (kernel == nullptr) {
        throw GuestStop(GuestStop::Kind::kSupervisorCall, imm, c.pc);
    }
    kernel->SupervisorCall(c, imm);
}

constexpr std::uint64_t kMemoryInfoSize = 0x28;  // svc::MemoryInfo

[[noreturn]] void StopForInfo(const BiwaCpu& c, std::uint32_t type) {
    throw GuestStop(GuestStop::Kind::kInfo, type, c.pc);
}

}  // namespace

Kernel::Kernel(const ProcessInfo& process) : process_(process), memory_(kAddressSpace) {}

void Kernel::SupervisorCall(BiwaCpu& c, std::uint32_t imm) {
    switch (imm) {
        case 0x06:
            QueryMemory(c);
            return;
        case 0x29:
            GetInfo(c);
            return;
        default:
            throw GuestStop(GuestStop::Kind::kSupervisorCall, imm, c.pc);
    }
}

void Kernel::QueryMemory(BiwaCpu& c) const {
    const std::uint64_t out = c.x[0];
    c.x[1] = 0;  // no page info
    // Horizon checks that the pointer is in the address space, then stores as user code: pages
    // user code could not write (Free ones too) give the same result.
    if (!memory_.HasPermission(out, kMemoryInfoSize, kPermissionWrite)) {
        c.x[0] = kResultInvalidPointer;
        return;
    }
    // The svc::MemoryState is the low byte of the kernel's state; the same holds for Biwa's.
    const MemoryInfo info = memory_.Query(c.x[2]);
    sem_write(out + 0x00, 8, info.base);
    sem_write(out + 0x08, 8, info.size);
    sem_write(out + 0x10, 4, static_cast<std::uint32_t>(info.properties.state));
    sem_write(out + 0x14, 4, info.properties.attribute);
    sem_write(out + 0x18, 4, info.properties.permission);
    sem_write(out + 0x1C, 4, info.properties.ipc_count);
    sem_write(out + 0x20, 4, info.properties.device_count);
    sem_write(out + 0x24, 4, 0);  // padding
    c.x[0] = kResultSuccess;
}

void Kernel::GetInfo(BiwaCpu& c) const {
    const auto type = static_cast<std::uint32_t>(c.x[1]);
    const auto handle = static_cast<std::uint32_t>(c.x[2]);
    const std::uint64_t subtype = c.x[3];
    std::uint64_t value = 0;

    // What the process's info types report (Horizon's GetInfoImpl); nothing for the ones Biwa does
    // not report yet.
    const auto process_value = [&]() -> std::optional<std::uint64_t> {
        switch (static_cast<InfoType>(type)) {
            case InfoType::kCoreMask:
                return process_.core_mask;
            case InfoType::kPriorityMask:
                return process_.priority_mask;
            case InfoType::kAliasRegionAddress:
                return kAliasRegion.base;
            case InfoType::kAliasRegionSize:
                return kAliasRegion.size;
            case InfoType::kHeapRegionAddress:
                return kHeapRegion.base;
            case InfoType::kHeapRegionSize:
                return kHeapRegion.size;
            case InfoType::kTotalMemorySize:
                return process_.memory_size;
            case InfoType::kUsedMemorySize:  // the code, the heap and physical memory, the main stack
                return memory_.SizeOf(MemoryState::kCode) + memory_.SizeOf(MemoryState::kCodeData) +
                       memory_.SizeOf(MemoryState::kNormal) + process_.main_stack_size;
            case InfoType::kAslrRegionAddress:
                return kAslrRegion.base;
            case InfoType::kAslrRegionSize:
                return kAslrRegion.size;
            case InfoType::kStackRegionAddress:
                return kStackRegion.base;
            case InfoType::kStackRegionSize:
                return kStackRegion.size;
            case InfoType::kProgramId:
                return process_.program_id;
            case InfoType::kIsApplication:
                return process_.is_application ? 1 : 0;
            default:
                return std::nullopt;
        }
    };

    const auto result = [&]() -> std::uint32_t {
        switch (static_cast<InfoType>(type)) {
            case InfoType::kCoreMask:
            case InfoType::kPriorityMask:
            case InfoType::kAliasRegionAddress:
            case InfoType::kAliasRegionSize:
            case InfoType::kHeapRegionAddress:
            case InfoType::kHeapRegionSize:
            case InfoType::kTotalMemorySize:
            case InfoType::kUsedMemorySize:
            case InfoType::kAslrRegionAddress:
            case InfoType::kAslrRegionSize:
            case InfoType::kStackRegionAddress:
            case InfoType::kStackRegionSize:
            case InfoType::kSystemResourceSizeTotal:
            case InfoType::kSystemResourceSizeUsed:
            case InfoType::kProgramId:
            case InfoType::kUserExceptionContextAddress:
            case InfoType::kTotalNonSystemMemorySize:
            case InfoType::kUsedNonSystemMemorySize:
            case InfoType::kIsApplication:
            case InfoType::kFreeThreadCount:
            case InfoType::kAliasRegionExtraSize:
            case InfoType::kAddressSpaceSize:
            case InfoType::kShadowStackRegionAddress:
            case InfoType::kShadowStackRegionSize: {
                if (subtype != 0) {
                    return kResultInvalidCombination;
                }
                if (handle != kCurrentProcessHandle) {  // the only process handle there is yet
                    return kResultInvalidHandle;
                }
                const std::optional<std::uint64_t> reported = process_value();
                if (!reported) {
                    StopForInfo(c, type);
                }
                value = *reported;
                return kResultSuccess;
            }
            case InfoType::kDebuggerAttached:
                if (handle != kInvalidHandle) {
                    return kResultInvalidHandle;
                }
                if (subtype != 0) {
                    return kResultInvalidCombination;
                }
                value = 0;
                return kResultSuccess;
            case InfoType::kRandomEntropy:
                if (handle != kInvalidHandle) {
                    return kResultInvalidHandle;
                }
                if (subtype >= process_.random_entropy.size()) {
                    return kResultInvalidCombination;
                }
                value = process_.random_entropy[subtype];
                return kResultSuccess;
            case InfoType::kResourceLimit:
            case InfoType::kIdleTickCount:
            case InfoType::kInitialProcessIdRange:
            case InfoType::kThreadTickCount:
            case InfoType::kIsSvcPermitted:
            case InfoType::kIoRegionHint:
            case InfoType::kTransferMemoryHint:
                StopForInfo(c, type);
            default:  // a type Atmosphère's kernel does not answer either
                return kResultInvalidEnumValue;
        }
    }();
    c.x[0] = result;
    c.x[1] = result == kResultSuccess ? value : 0;
}

void InstallKernel(Kernel* kernel) {
    g_kernel.store(kernel, std::memory_order_release);
    SetSupervisorCall(kernel != nullptr ? CallKernel : nullptr);
}

}  // namespace biwa::rt
