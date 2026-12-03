// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/kernel.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <thread>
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

constexpr std::uint64_t kMemoryInfoSize = 0x28;                 // svc::MemoryInfo
constexpr std::uint64_t kGuardSize = 4 * platform::kPageSize;   // around what the kernel maps, as in Horizon
constexpr std::uint64_t kThreadReturn = 0xFFFF'FFFF'FFFF'F000;  // where a thread's entry returns to
constexpr std::int32_t kLowestPriority = 63;
constexpr std::int32_t kCores = 4;                      // Horizon's virtual cores
constexpr std::uint32_t kResultOutOfResource = 0xCE01;  // 103
constexpr std::uint32_t kResultOutOfHandles = 0xD201;   // 105
constexpr std::int32_t kMaxWaitHandles = 64;

thread_local std::shared_ptr<Thread> t_current;  // the guest thread this host thread runs

bool ValidCore(std::int32_t core) { return core >= 0 && core < kCores; }
bool ValidPriority(std::int32_t priority, std::uint64_t mask) {
    return priority >= 0 && priority <= kLowestPriority && ((mask >> priority) & 1) != 0;
}
std::uint32_t W(std::uint64_t value) { return static_cast<std::uint32_t>(value); }
std::int32_t Signed(std::uint64_t value) { return static_cast<std::int32_t>(static_cast<std::uint32_t>(value)); }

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
    thread->id = next_thread_id_++;
    thread->entry = entry;
    thread->priority = process_.main_thread_priority;
    thread->ideal_core = process_.ideal_core;
    thread->affinity_mask = ValidCore(process_.ideal_core) ? std::uint64_t{1} << process_.ideal_core : 0;
    thread->thread_local_region = *region;
    thread->stack_top = *stack + stack_size;
    thread->state = Thread::State::kRunning;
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
    t_current = thread;
    return thread;
}

std::shared_ptr<Thread> Kernel::ThreadOf(std::uint32_t handle) const {
    return handle == kCurrentThreadHandle ? t_current : handles_.Get<Thread>(handle);
}

Kernel::~Kernel() {
    const std::scoped_lock lock(mutex_);
    for (const std::shared_ptr<Thread>& thread : threads_) {
        if (thread->state == Thread::State::kExited) {
            thread->host.Join();  // it may still be leaving RunThread
        }
    }
}

void Kernel::CreateThread(BiwaCpu& c) {
    std::int32_t core = Signed(c.x[5]);
    const std::int32_t priority = Signed(c.x[4]);
    std::uint32_t handle = 0;
    const auto result = [&]() -> std::uint32_t {
        if (core == kIdealCoreUseProcessValue) {
            core = process_.ideal_core;
        }
        if (!ValidCore(core) || ((std::uint64_t{1} << core) & process_.core_mask) == 0) {
            return kResultInvalidCoreId;
        }
        if (!ValidPriority(priority, process_.priority_mask)) {
            return kResultInvalidPriority;
        }
        const std::scoped_lock lock(mutex_);
        Result<std::uint64_t> region = CreateThreadLocalRegion();
        if (!region) {
            return kResultOutOfResource;
        }
        auto thread = std::make_shared<Thread>();
        thread->id = next_thread_id_++;
        thread->entry = c.x[1];
        thread->argument = c.x[2];
        thread->stack_top = c.x[3];
        thread->thread_local_region = *region;
        thread->priority = static_cast<std::uint32_t>(priority);
        thread->ideal_core = core;
        thread->affinity_mask = std::uint64_t{1} << core;
        const std::optional<std::uint32_t> added = handles_.Add(thread);
        if (!added) {
            return kResultOutOfHandles;
        }
        handle = *added;
        sem_write(*region + kThreadLocalHandleOffset, 4, handle);
        return kResultSuccess;
    }();
    c.x[0] = result;
    c.x[1] = handle;
}

void Kernel::StartThread(BiwaCpu& c) {
    const std::shared_ptr<Thread> thread = ThreadOf(W(c.x[0]));
    if (thread == nullptr) {
        c.x[0] = kResultInvalidHandle;
        return;
    }
    const std::scoped_lock lock(mutex_);
    if (thread->state != Thread::State::kCreated) {
        c.x[0] = kResultInvalidState;
        return;
    }
    Result<platform::HostThread> host = platform::HostThread::Start([this, thread] { RunThread(thread); });
    if (!host) {
        c.x[0] = kResultOutOfResource;
        return;
    }
    thread->host = std::move(*host);
    thread->state = Thread::State::kRunning;
    thread->started = true;
    threads_.push_back(thread);
    ++running_;
    c.x[0] = kResultSuccess;
}

void Kernel::RunThread(const std::shared_ptr<Thread>& thread) {
    BiwaCpu c{};
    {
        const std::scoped_lock lock(mutex_);  // StartThread has recorded the thread
        c.pc = thread->entry;
        c.x[0] = thread->argument;
        c.sp = thread->stack_top;
        c.tpidrro_el0 = thread->thread_local_region;
    }
    t_current = thread;
    c.x[30] = kThreadReturn;
    try {
        Run(c, kThreadReturn);  // a thread whose entry returns ends as with svcExitThread
    } catch (const GuestStop& stop) {
        if (stop.kind == GuestStop::Kind::kExit) {  // the game ends, all its threads with it
            std::fflush(nullptr);
            std::_Exit(0);
        }
        if (stop.kind != GuestStop::Kind::kExitThread) {
            std::fprintf(stderr, "biwa: thread %llu: %s (%#x) at %#llx\n", static_cast<unsigned long long>(thread->id),
                         stop.what(), stop.detail, static_cast<unsigned long long>(stop.pc));
            std::fflush(nullptr);
            std::_Exit(3);
        }
    }
    t_current.reset();
    const std::scoped_lock lock(mutex_);
    ThreadExited(*thread);
}

void Kernel::ThreadExited(Thread& thread) {
    thread.state = Thread::State::kExited;
    Notify(thread);
    if (thread.started) {
        --running_;
        exited_.notify_all();
    }
}

void Kernel::Notify(SyncObject& object) {
    if (!object.IsSignaled()) {
        return;
    }
    for (Thread* const waiter : object.waiters) {
        if (waiter->synced == nullptr && !waiter->cancelled) {
            waiter->synced = &object;
            waiter->wake.notify_one();
        }
    }
}

void Kernel::ExitMainThread() {
    {
        const std::scoped_lock lock(mutex_);
        if (t_current != nullptr) {
            ThreadExited(*t_current);
        }
    }
    WaitForThreads();
}

void Kernel::CloseHandle(BiwaCpu& c) { c.x[0] = handles_.Remove(W(c.x[0])) ? kResultSuccess : kResultInvalidHandle; }

void Kernel::CreateEvent(BiwaCpu& c) {
    auto event = std::make_shared<Event>();
    std::shared_ptr<ReadableEvent> readable = event->readable;
    const std::optional<std::uint32_t> write = handles_.Add(std::move(event));
    const std::optional<std::uint32_t> read = write ? handles_.Add(std::move(readable)) : std::nullopt;
    if (!read) {
        if (write) {
            handles_.Remove(*write);
        }
        c.x[0] = kResultOutOfHandles;
        c.x[1] = 0;
        c.x[2] = 0;
        return;
    }
    c.x[0] = kResultSuccess;
    c.x[1] = *write;
    c.x[2] = *read;
}

void Kernel::SignalEvent(BiwaCpu& c) {
    const std::shared_ptr<Event> event = handles_.Get<Event>(W(c.x[0]));
    if (event == nullptr) {
        c.x[0] = kResultInvalidHandle;
        return;
    }
    const std::scoped_lock lock(mutex_);
    if (!event->readable->signaled) {
        event->readable->signaled = true;
        Notify(*event->readable);
    }
    c.x[0] = kResultSuccess;
}

void Kernel::ClearEvent(BiwaCpu& c) {
    const std::uint32_t handle = W(c.x[0]);
    std::shared_ptr<ReadableEvent> readable = handles_.Get<ReadableEvent>(handle);
    if (const std::shared_ptr<Event> event = handles_.Get<Event>(handle)) {
        readable = event->readable;
    }
    if (readable == nullptr) {
        c.x[0] = kResultInvalidHandle;
        return;
    }
    const std::scoped_lock lock(mutex_);
    readable->signaled = false;
    c.x[0] = kResultSuccess;
}

void Kernel::ResetSignal(BiwaCpu& c) {
    const std::uint32_t handle = W(c.x[0]);
    const std::shared_ptr<ReadableEvent> readable = handles_.Get<ReadableEvent>(handle);
    if (readable == nullptr) {
        // The process is signaled when its state changes, which a game's own never does here.
        c.x[0] = handle == kCurrentProcessHandle ? kResultInvalidState : kResultInvalidHandle;
        return;
    }
    const std::scoped_lock lock(mutex_);
    c.x[0] = readable->signaled ? kResultSuccess : kResultInvalidState;
    readable->signaled = false;
}

void Kernel::WaitSynchronization(BiwaCpu& c) {
    const std::uint64_t array = c.x[1];
    const std::int32_t count = Signed(c.x[2]);
    const auto timeout = static_cast<std::int64_t>(c.x[3]);
    const auto finish = [&](std::uint32_t result, std::int32_t index) {
        c.x[0] = result;
        c.x[1] = static_cast<std::uint32_t>(index);
    };
    if (count < 0 || count > kMaxWaitHandles) {
        return finish(kResultOutOfRange, -1);
    }
    const auto size = static_cast<std::uint64_t>(count) * 4;
    if (count > 0 && !memory_.HasPermission(array, size, kPermissionRead)) {
        return finish(kResultInvalidPointer, -1);
    }
    // Each object is held here, so closing its handle meanwhile does not end it.
    std::vector<std::shared_ptr<SyncObject>> objects;
    objects.reserve(static_cast<std::size_t>(count));
    for (std::int32_t i = 0; i < count; ++i) {
        objects.push_back(
            handles_.Get<SyncObject>(W(sem_read(array + (std::uint64_t{4} * static_cast<std::uint64_t>(i)), 4))));
        if (objects.back() == nullptr) {
            return finish(kResultInvalidHandle, -1);
        }
    }
    const std::shared_ptr<Thread> self = t_current;
    if (self == nullptr) {
        throw GuestStop(GuestStop::Kind::kSupervisorCall, 0x18, c.pc);  // only guest threads wait
    }

    std::unique_lock lock(mutex_);
    for (std::size_t i = 0; i < objects.size(); ++i) {
        if (objects[i]->IsSignaled()) {
            return finish(kResultSuccess, static_cast<std::int32_t>(i));
        }
    }
    if (timeout == 0) {
        return finish(kResultTimedOut, -1);
    }
    if (self->cancel_pending) {
        self->cancel_pending = false;
        return finish(kResultCancelled, -1);
    }
    for (const std::shared_ptr<SyncObject>& object : objects) {
        object->waiters.push_back(self.get());
    }
    self->synced = nullptr;
    self->cancelled = false;
    self->waiting = true;
    const auto woken = [&] { return self->synced != nullptr || self->cancelled; };
    if (timeout < 0) {
        self->wake.wait(lock, woken);
    } else {
        self->wake.wait_for(lock, std::chrono::nanoseconds(timeout), woken);
    }
    self->waiting = false;
    for (const std::shared_ptr<SyncObject>& object : objects) {
        std::erase(object->waiters, self.get());
    }
    if (self->synced != nullptr) {
        const auto found =
            std::ranges::find_if(objects, [&](const auto& object) { return object.get() == self->synced; });
        return finish(kResultSuccess, static_cast<std::int32_t>(found - objects.begin()));
    }
    return finish(self->cancelled ? kResultCancelled : kResultTimedOut, -1);
}

void Kernel::CancelSynchronization(BiwaCpu& c) {
    const std::shared_ptr<Thread> thread = ThreadOf(W(c.x[0]));
    if (thread == nullptr) {
        c.x[0] = kResultInvalidHandle;
        return;
    }
    const std::scoped_lock lock(mutex_);
    if (thread->waiting && thread->synced == nullptr) {
        thread->cancelled = true;
        thread->wake.notify_one();
    } else {
        thread->cancel_pending = true;
    }
    c.x[0] = kResultSuccess;
}

void Kernel::WaitForThreads() {
    std::unique_lock lock(mutex_);
    exited_.wait(lock, [&] { return running_ == 0; });
}

std::uint32_t Kernel::RunningThreads() const {
    const std::scoped_lock lock(mutex_);
    return running_;
}

void Kernel::SleepThread(BiwaCpu& c) {
    const auto nanoseconds = static_cast<std::int64_t>(c.x[0]);
    if (nanoseconds > 0) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(nanoseconds));
    } else if (nanoseconds >= -2) {
        std::this_thread::yield();
    }
}

void Kernel::GetThreadPriority(BiwaCpu& c) const {
    const std::shared_ptr<Thread> thread = ThreadOf(W(c.x[1]));
    if (thread == nullptr) {
        c.x[0] = kResultInvalidHandle;
        c.x[1] = 0;
        return;
    }
    const std::scoped_lock lock(mutex_);
    c.x[0] = kResultSuccess;
    c.x[1] = thread->priority;
}

void Kernel::SetThreadPriority(BiwaCpu& c) {
    const std::shared_ptr<Thread> thread = ThreadOf(W(c.x[0]));
    const std::int32_t priority = Signed(c.x[1]);
    if (thread == nullptr) {
        c.x[0] = kResultInvalidHandle;
    } else if (!ValidPriority(priority, process_.priority_mask)) {
        c.x[0] = kResultInvalidPriority;
    } else {
        const std::scoped_lock lock(mutex_);
        thread->priority = static_cast<std::uint32_t>(priority);
        c.x[0] = kResultSuccess;
    }
}

void Kernel::GetThreadCoreMask(BiwaCpu& c) const {
    const std::shared_ptr<Thread> thread = ThreadOf(W(c.x[2]));
    if (thread == nullptr) {
        c.x[0] = kResultInvalidHandle;
        c.x[1] = 0;
        c.x[2] = 0;
        return;
    }
    const std::scoped_lock lock(mutex_);
    c.x[0] = kResultSuccess;
    c.x[1] = static_cast<std::uint32_t>(thread->ideal_core);
    c.x[2] = thread->affinity_mask;
}

void Kernel::SetThreadCoreMask(BiwaCpu& c) {
    const std::shared_ptr<Thread> thread = ThreadOf(W(c.x[0]));
    std::int32_t core = Signed(c.x[1]);
    std::uint64_t mask = c.x[2];
    const auto result = [&]() -> std::uint32_t {
        if (thread == nullptr) {
            return kResultInvalidHandle;
        }
        if (core == kIdealCoreUseProcessValue) {
            core = process_.ideal_core;
            mask = std::uint64_t{1} << core;
        } else {
            if ((mask | process_.core_mask) != process_.core_mask) {
                return kResultInvalidCoreId;
            }
            if (mask == 0) {
                return kResultInvalidCombination;
            }
            if (ValidCore(core)) {
                if (((std::uint64_t{1} << core) & mask) == 0) {
                    return kResultInvalidCombination;
                }
            } else if (core != kIdealCoreNoUpdate && core != kIdealCoreDontCare) {
                return kResultInvalidCoreId;
            }
        }
        const std::scoped_lock lock(mutex_);
        if (core == kIdealCoreNoUpdate) {
            core = thread->ideal_core;
            if (ValidCore(core) && ((std::uint64_t{1} << core) & mask) == 0) {
                return kResultInvalidCombination;
            }
        }
        thread->ideal_core = core;
        thread->affinity_mask = mask;
        return kResultSuccess;
    }();
    c.x[0] = result;
}

void Kernel::GetCurrentProcessorNumber(BiwaCpu& c) const {
    std::int32_t core = 0;
    if (t_current != nullptr) {
        const std::scoped_lock lock(mutex_);
        core = ValidCore(t_current->ideal_core) ? t_current->ideal_core
                                                : static_cast<std::int32_t>(std::countr_zero(t_current->affinity_mask));
    }
    c.x[0] = static_cast<std::uint32_t>(core);
}

void Kernel::GetThreadId(BiwaCpu& c) const {
    const std::shared_ptr<Thread> thread = ThreadOf(W(c.x[1]));
    c.x[0] = thread == nullptr ? kResultInvalidHandle : kResultSuccess;
    c.x[1] = thread == nullptr ? 0 : thread->id;
}

void Kernel::SupervisorCall(BiwaCpu& c, std::uint32_t imm) {
    switch (imm) {
        case 0x06:
            QueryMemory(c);
            return;
        case 0x07:  // ExitProcess
            throw GuestStop(GuestStop::Kind::kExit, 0, c.pc);
        case 0x08:
            CreateThread(c);
            return;
        case 0x09:
            StartThread(c);
            return;
        case 0x0A:  // ExitThread
            throw GuestStop(GuestStop::Kind::kExitThread, 0, c.pc);
        case 0x11:
            SignalEvent(c);
            return;
        case 0x12:
            ClearEvent(c);
            return;
        case 0x16:
            CloseHandle(c);
            return;
        case 0x17:
            ResetSignal(c);
            return;
        case 0x18:
            WaitSynchronization(c);
            return;
        case 0x19:
            CancelSynchronization(c);
            return;
        case 0x45:
            CreateEvent(c);
            return;
        case 0x0B:
            SleepThread(c);
            return;
        case 0x0C:
            GetThreadPriority(c);
            return;
        case 0x0D:
            SetThreadPriority(c);
            return;
        case 0x0E:
            GetThreadCoreMask(c);
            return;
        case 0x0F:
            SetThreadCoreMask(c);
            return;
        case 0x10:
            GetCurrentProcessorNumber(c);
            return;
        case 0x25:
            GetThreadId(c);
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
