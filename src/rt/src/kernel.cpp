// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/kernel.h"

#include <atomic>
#include <bit>
#include <cstring>
#include <optional>
#include <utility>

#include "biwa/a64/a64_sem.h"
#include "biwa/platform/virtual_memory.h"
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

constexpr std::uint64_t kMemoryInfoSize = 0x28;                // svc::MemoryInfo
constexpr std::uint64_t kGuardSize = 4 * platform::kPageSize;  // around what the kernel maps, as in Horizon

[[noreturn]] void StopForInfo(const BiwaCpu& c, std::uint32_t type) {
    throw GuestStop(GuestStop::Kind::kInfo, type, c.pc);
}

}  // namespace

Kernel::Kernel(const ProcessInfo& process)
    : process_(process), memory_(kAddressSpace), handles_(process.handle_table_size) {}

Result<std::uint64_t> Kernel::MapKernelPages(Region region, std::uint64_t size, MemoryState state) {
    const std::optional<std::uint64_t> address = memory_.FindFree(region, size, kGuardSize);
    if (!address) {
        return Failf(Errc::kIo, "no room for {:#x} bytes in {:#x}..{:#x}", size, region.base, region.end());
    }
    BIWA_RETURN_IF_ERROR(CommitGuest(*address, size, platform::Protection::kReadWrite));
    BIWA_RETURN_IF_ERROR(
        memory_.Set(*address, size, {.state = state, .permission = kPermissionRead | kPermissionWrite}, Mapping::kMap));
    return *address;
}

Result<std::uint64_t> Kernel::CreateThreadLocalRegion() {
    constexpr unsigned kPerPage = platform::kPageSize / kThreadLocalRegionSize;
    std::size_t page = 0;
    while (page < local_pages_.size() && local_used_[page] == (1U << kPerPage) - 1) {
        ++page;
    }
    if (page == local_pages_.size()) {
        Result<std::uint64_t> mapped = MapKernelPages(kKernelRegion, platform::kPageSize, MemoryState::kThreadLocal);
        if (!mapped) {
            return mapped;
        }
        local_pages_.push_back(*mapped);
        local_used_.push_back(0);
    }
    const auto slot = static_cast<unsigned>(std::countr_one(local_used_[page]));
    local_used_[page] = static_cast<std::uint8_t>(local_used_[page] | (1U << slot));
    const std::uint64_t region = local_pages_[page] + (slot * kThreadLocalRegionSize);
    std::memset(sem_host(region), 0, kThreadLocalRegionSize);
    return region;
}

Result<std::shared_ptr<Thread>> Kernel::StartMainThread(std::uint64_t entry, BiwaCpu& c) {
    const std::scoped_lock lock(mutex_);
    const std::uint64_t stack_size = process_.main_stack_size;
    if (stack_size == 0 || stack_size % platform::kPageSize != 0) {
        return Failf(Errc::kInvalidArgument, "the main thread's stack size {:#x} is not whole pages", stack_size);
    }
    if (process_local_region_ == 0) {
        Result<std::uint64_t> region = CreateThreadLocalRegion();
        if (!region) {
            return std::unexpected(std::move(region).error());
        }
        process_local_region_ = *region;
    }
    Result<std::uint64_t> stack = MapKernelPages(kStackRegion, stack_size, MemoryState::kStack);
    if (!stack) {
        return std::unexpected(std::move(stack).error());
    }
    Result<std::uint64_t> region = CreateThreadLocalRegion();
    if (!region) {
        return std::unexpected(std::move(region).error());
    }
    auto thread = std::make_shared<Thread>();
    thread->priority = process_.main_thread_priority;
    thread->ideal_core = process_.ideal_core;
    thread->thread_local_region = *region;
    thread->stack_top = *stack + stack_size;
    const std::optional<std::uint32_t> handle = handles_.Add(thread);
    if (!handle) {
        return Fail(Errc::kInvalidArgument, "the handle table has no room for the main thread");
    }
    sem_write(*region + kThreadLocalHandleOffset, 4, *handle);
    c = BiwaCpu{};
    c.pc = entry;
    c.x[1] = *handle;
    c.sp = thread->stack_top;
    c.tpidrro_el0 = thread->thread_local_region;
    return thread;
}

void Kernel::SupervisorCall(BiwaCpu& c, std::uint32_t imm) {
    switch (imm) {
        case 0x06:
            QueryMemory(c);
            return;
        case 0x07:  // ExitProcess
            throw GuestStop(GuestStop::Kind::kExit, 0, c.pc);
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
            case InfoType::kUserExceptionContextAddress: {
                const std::scoped_lock lock(mutex_);
                return process_local_region_;
            }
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
