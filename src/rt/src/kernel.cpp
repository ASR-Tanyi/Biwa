// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/kernel.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "before_exit.h"
#include "biwa/a64/a64_sem.h"
#include "biwa/platform/fault.h"
#include "biwa/platform/virtual_memory.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/dispatch.h"
#include "biwa/rt/ipc.h"
#include "biwa/rt/report.h"
#include "call_times.h"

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
constexpr std::int32_t kCores = 4;  // Horizon's virtual cores
constexpr std::int32_t kMaxWaitHandles = 64;
constexpr std::uint32_t kHandleWaitMask = 0x4000'0000;               // a mutex word's "others wait"
constexpr std::uint64_t kKernelAddressBase = 0xFFFF'FF80'0000'0000;  // Horizon's kernel addresses

bool IsKernelAddress(std::uint64_t address) { return address >= kKernelAddressBase; }

// A guest mutex or condition variable word, for host atomics.
std::uint32_t* Word(std::uint64_t address) { return static_cast<std::uint32_t*>(sem_host(address)); }

// A thread's priority with what it inherits from the threads waiting for its mutexes (a cycle of
// waits, a guest bug, stops at a depth).
std::uint32_t Priority(const Thread& thread, int depth = 0) {
    std::uint32_t priority = thread.priority;
    if (depth < 16) {
        for (const auto& [address, waiters] : thread.held_locks) {
            for (const Thread* waiter : waiters) {
                priority = std::min(priority, Priority(*waiter, depth + 1));
            }
        }
    }
    return priority;
}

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

// Wakes a thread whose wait is over (under the kernel's lock).
void WakeUp(Thread& waiter) {
    if (CallTimes::Get().on()) {
        waiter.signalled = std::chrono::steady_clock::now();
        const Thread* const by = t_current.get();
        waiter.signaller = by != nullptr ? by->id : 0;
        waiter.signaller_signalled = by != nullptr ? by->signalled : std::chrono::steady_clock::time_point{};
        waiter.signaller_ran = by != nullptr ? by->ran : std::chrono::steady_clock::time_point{};
    }
    waiter.woken.store(true, std::memory_order_release);
    waiter.wake.notify_one();
}

void Pause() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#else
    std::this_thread::yield();
#endif
}

// How long a wait may be to count as short, and a thread to spin for its end. A host thread that
// sleeps runs again some 10 us after its signal, more on a core that slept too, and the signaller
// takes a few to wake it: with a retail game's hundreds of waits a frame, most of a guest mutex held for
// a moment or of jobs handed from thread to thread, that adds up to milliseconds of it.
constexpr std::chrono::microseconds kShortWait{100};
std::atomic<int> g_spinning{0};

// Spins, without the kernel's lock, until `self` is woken or `until`, unless enough threads do.
void Spin(const Thread& self, std::unique_lock<std::mutex>& lock, std::chrono::steady_clock::time_point until) {
    // Not all at once: the others have work for the host's cores.
    static const int most = std::max(1, static_cast<int>(std::thread::hardware_concurrency() / 3));
    if (g_spinning.fetch_add(1, std::memory_order_relaxed) < most) {
        lock.unlock();
        const auto woken = [&] { return self.woken.load(std::memory_order_acquire); };
        constexpr int kPausesPerLook = 16;  // at the clock
        for (int pauses = 0; !woken(); ++pauses) {
            if (pauses % kPausesPerLook == 0 && std::chrono::steady_clock::now() >= until) {
                break;
            }
            Pause();
        }
        // The thread that woke this one lets go of the lock in a moment.
        constexpr int kTries = 64;
        for (int tries = 0; tries < kTries && !lock.try_lock(); ++tries) {
            Pause();
        }
        if (!lock.owns_lock()) {
            lock.lock();
        }
    }
    g_spinning.fetch_sub(1, std::memory_order_relaxed);
}

// This thread waits, letting go of the kernel's lock, until `ended` (which goes with a WakeUp) or for
// `timeout` ns (less than 0: for good): spinning at first, if its waits of this kind tend to be short.
// For --stats, tells where the time went.
template <class Ended>
void Block(Thread& self, Thread::WaitKind kind, std::unique_lock<std::mutex>& lock, std::int64_t timeout,
           const Ended& ended) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point began = Clock::now();
    ShortWaits& short_waits = self.short_waits.at(static_cast<std::size_t>(kind));
    self.woken.store(false, std::memory_order_relaxed);
    if (short_waits.Likely()) {
        const Clock::duration most = timeout < 0
                                         ? Clock::duration(kShortWait)
                                         : std::min<Clock::duration>(std::chrono::nanoseconds(timeout), kShortWait);
        Spin(self, lock, began + most);
    }
    if (timeout < 0) {
        self.wake.wait(lock, ended);
    } else {
        const Clock::duration waited = Clock::now() - began;
        self.wake.wait_for(lock, std::max<Clock::duration>(std::chrono::nanoseconds(timeout) - waited, {}), ended);
    }
    const Clock::time_point now = Clock::now();
    short_waits.Add(now - began <= kShortWait);
    if (!CallTimes::Get().on()) {
        return;
    }
    self.ran = now;
    Waited waited;
    if (!ended()) {
        self.signalled = began + std::chrono::nanoseconds(timeout);
        waited = {
            .timed = static_cast<std::uint64_t>(timeout), .late = Waited::Ns(self.ran - self.signalled), .times = 1};
    } else {
        waited = self.signaller != 0 ? Waited::Until(self.signalled, began, self.signaller, self.signaller_signalled,
                                                     self.signaller_ran)
                                     : Waited{.biwa = Waited::Ns(self.signalled - began), .signals = 1};
        waited.woken = Waited::Ns(self.ran - self.signalled);
    }
    CallTimes::Wait(waited);
}

}  // namespace

// StartVsync's thread, which signals the event at each vsync until it is stopped.
struct Kernel::VsyncThread {
    VsyncThread(Kernel& kernel, std::shared_ptr<Event> event)
        : thread([this, &kernel, event = std::move(event)] {
              std::unique_lock lock(mutex);
              auto next = VsyncAtOrAfter(std::chrono::steady_clock::now());
              while (!wake.wait_until(lock, next, [this] { return stopping; })) {
                  kernel.Signal(*event);
                  // The next vsync, or the first still to come where the host slept through some
                  // (the event cannot count them).
                  next = VsyncAtOrAfter(std::max(next + kVsyncPeriod, std::chrono::steady_clock::now()));
              }
          }) {}
    ~VsyncThread() {
        {
            const std::scoped_lock lock(mutex);
            stopping = true;
        }
        wake.notify_one();
        thread.join();
    }
    VsyncThread(const VsyncThread&) = delete;
    VsyncThread& operator=(const VsyncThread&) = delete;
    VsyncThread(VsyncThread&&) = delete;
    VsyncThread& operator=(VsyncThread&&) = delete;

    std::mutex mutex;
    std::condition_variable wake;
    bool stopping = false;
    std::thread thread;  // last: started once the rest is made
};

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

Result<std::uint64_t> Kernel::MapRuntimeData(std::uint64_t size) {
    const std::uint64_t pages = ((size + platform::kPageSize - 1) / platform::kPageSize) * platform::kPageSize;
    const std::scoped_lock lock(mutex_);
    return MapKernelPages(kKernelRegion, pages == 0 ? platform::kPageSize : pages, MemoryState::kStatic);
}

Result<std::uint64_t> Kernel::MapRuntimeCode(std::span<const std::uint32_t> words) {
    const std::uint64_t size =
        ((words.size_bytes() + platform::kPageSize - 1) / platform::kPageSize) * platform::kPageSize;
    const std::scoped_lock lock(mutex_);
    // Static, not Code: rtld takes every Code block for a module of the game's.
    Result<std::uint64_t> address = MapKernelPages(kKernelRegion, size, MemoryState::kStatic);
    if (!address) {
        return address;
    }
    std::memcpy(sem_host(*address), words.data(), words.size_bytes());
    if (!ProtectGuest(*address, size, platform::Protection::kRead) ||
        !memory_.Set(*address, size,
                     {.state = MemoryState::kStatic, .permission = kPermissionRead | kPermissionExecute},
                     Mapping::kUnchanged)) {
        return Failf(Errc::kIo, "cannot make {:#x} bytes at {:#x} code", size, *address);
    }
    return address;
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

std::shared_ptr<KernelObject> Kernel::ObjectForIpc(std::uint32_t handle) const {
    if (handle == kCurrentThreadHandle) {
        return t_current;
    }
    if (handle == kCurrentProcessHandle) {
        return process_object_;
    }
    return handles_.Get(handle);
}

Kernel::~Kernel() {
    vsync_.reset();  // stopped before what it signals goes
    {
        const std::scoped_lock lock(mutex_);
        for (const std::shared_ptr<Thread>& thread : threads_) {
            if (thread->state == Thread::State::kExited) {
                thread->host.Join();  // it may still be leaving RunThread
            }
        }
    }
    handles_.Clear();  // while the kernel is whole: a transfer memory's end changes its memory map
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
            BeforeExit();
            std::fflush(nullptr);
            std::_Exit(0);
        }
        if (stop.kind != GuestStop::Kind::kExitThread) {
            ReportText text;
            WriteStopReport(text, stop, c, thread->id);
            std::fflush(nullptr);
            platform::WriteError(text.view());
            BeforeExit();
            std::_Exit(3);
        }
    }
    t_current.reset();
    const std::scoped_lock lock(mutex_);
    ThreadExited(*thread);
}

void Kernel::ThreadExited(Thread& thread) {
    if (!thread.held_locks.empty()) {
        // Horizon ends those waits with InvalidState once the thread is gone; no game should rely
        // on it, so stop and say so rather than leave the waiters stuck.
        std::fprintf(stderr, "biwa: thread %llu exited holding a mutex at %#llx that other threads wait for\n",
                     static_cast<unsigned long long>(thread.id),
                     static_cast<unsigned long long>(thread.held_locks.begin()->first));
        std::fflush(nullptr);
        std::_Exit(3);
    }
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
            WakeUp(*waiter);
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

void Kernel::Signal(Event& event) {
    const std::scoped_lock lock(mutex_);
    if (!event.readable->signaled) {
        event.readable->signaled = true;
        Notify(*event.readable);
    }
}

void Kernel::StartVsync(std::shared_ptr<Event> event) {
    const std::scoped_lock lock(mutex_);
    if (!vsync_) {
        vsync_ = std::make_unique<VsyncThread>(*this, std::move(event));
    }
}

void Kernel::Clear(Event& event) {
    const std::scoped_lock lock(mutex_);
    event.readable->signaled = false;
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
    Block(*self, Thread::WaitKind::kObjects, lock, timeout, woken);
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

void Kernel::AddLockWaiter(Thread& owner, Thread& waiter) {
    std::vector<Thread*>& waiters = owner.held_locks[waiter.lock_address];
    const std::uint32_t priority = Priority(waiter);
    const auto after = std::ranges::find_if(waiters, [&](const Thread* other) { return Priority(*other) > priority; });
    waiters.insert(after, &waiter);
    waiter.lock_owner = &owner;
}

Thread* Kernel::TakeLockWaiter(Thread& owner, std::uint64_t address, bool& more) {
    const auto held = owner.held_locks.find(address);
    more = false;
    if (held == owner.held_locks.end()) {
        return nullptr;
    }
    std::vector<Thread*> waiters = std::move(held->second);
    owner.held_locks.erase(held);
    Thread* const next = waiters.front();
    next->lock_owner = nullptr;
    waiters.erase(waiters.begin());
    if (!waiters.empty()) {
        more = true;
        for (Thread* const waiter : waiters) {
            waiter->lock_owner = next;
        }
        next->held_locks[address] = std::move(waiters);
    }
    return next;
}

void Kernel::EndLockWait(Thread& thread, std::uint32_t result) {
    thread.lock_done = true;
    thread.lock_result = result;
    WakeUp(thread);
}

void Kernel::ArbitrateLock(BiwaCpu& c) {
    const std::uint32_t owner_handle = W(c.x[0]);
    const std::uint64_t address = c.x[1];
    const std::uint32_t tag = W(c.x[2]);
    if (IsKernelAddress(address)) {
        c.x[0] = kResultInvalidCurrentMemory;
        return;
    }
    if (address % 4 != 0) {
        c.x[0] = kResultInvalidAddress;
        return;
    }
    const std::shared_ptr<Thread> self = t_current;
    std::unique_lock lock(mutex_);
    if (!memory_.HasPermission(address, 4, kPermissionRead | kPermissionWrite)) {
        c.x[0] = kResultInvalidCurrentMemory;
        return;
    }
    if (__atomic_load_n(Word(address), __ATOMIC_SEQ_CST) != (owner_handle | kHandleWaitMask)) {
        c.x[0] = kResultSuccess;  // the owner let go meanwhile: the guest tries again
        return;
    }
    const std::shared_ptr<Thread> owner = handles_.Get<Thread>(owner_handle);
    if (owner == nullptr || self == nullptr) {
        c.x[0] = kResultInvalidHandle;
        return;
    }
    self->lock_address = address;
    self->lock_tag = tag;
    self->lock_done = false;
    AddLockWaiter(*owner, *self);
    Block(*self, Thread::WaitKind::kMutex, lock, -1, [&] { return self->lock_done; });
    c.x[0] = self->lock_result;
}

void Kernel::ArbitrateUnlock(BiwaCpu& c) {
    const std::uint64_t address = c.x[0];
    if (IsKernelAddress(address)) {
        c.x[0] = kResultInvalidCurrentMemory;
        return;
    }
    if (address % 4 != 0) {
        c.x[0] = kResultInvalidAddress;
        return;
    }
    const std::shared_ptr<Thread> self = t_current;
    const std::scoped_lock lock(mutex_);
    bool more = false;
    Thread* const next = self != nullptr ? TakeLockWaiter(*self, address, more) : nullptr;
    const std::uint32_t value = next == nullptr ? 0 : next->lock_tag | (more ? kHandleWaitMask : 0);
    std::uint32_t result = kResultInvalidCurrentMemory;
    if (memory_.HasPermission(address, 4, kPermissionRead | kPermissionWrite)) {
        __atomic_store_n(Word(address), value, __ATOMIC_SEQ_CST);
        result = kResultSuccess;
    }
    if (next != nullptr) {
        EndLockWait(*next, result);
    }
    c.x[0] = result;
}

void Kernel::WaitProcessWideKeyAtomic(BiwaCpu& c) {
    const std::uint64_t address = c.x[0];
    const std::uint64_t key = c.x[1] & ~std::uint64_t{3};
    const std::uint32_t tag = W(c.x[2]);
    const auto timeout = static_cast<std::int64_t>(c.x[3]);
    if (IsKernelAddress(address)) {
        c.x[0] = kResultInvalidPointer;
        return;
    }
    if (address % 4 != 0) {
        c.x[0] = kResultInvalidAddress;
        return;
    }
    const std::shared_ptr<Thread> self = t_current;
    if (self == nullptr) {
        throw GuestStop(GuestStop::Kind::kSupervisorCall, 0x1C, c.pc);  // only guest threads wait
    }
    std::unique_lock lock(mutex_);
    // Release the mutex as svcArbitrateUnlock does, and note the condition variable has waiters.
    bool more = false;
    Thread* const next = TakeLockWaiter(*self, address, more);
    const std::uint32_t value = next == nullptr ? 0 : next->lock_tag | (more ? kHandleWaitMask : 0);
    if (next != nullptr) {
        EndLockWait(*next, kResultSuccess);
    }
    if (memory_.HasPermission(key, 4, kPermissionRead | kPermissionWrite)) {
        __atomic_store_n(Word(key), 1, __ATOMIC_SEQ_CST);
    }
    if (!memory_.HasPermission(address, 4, kPermissionRead | kPermissionWrite)) {
        c.x[0] = kResultInvalidCurrentMemory;
        return;
    }
    __atomic_store_n(Word(address), value, __ATOMIC_SEQ_CST);
    if (timeout == 0) {
        c.x[0] = kResultTimedOut;
        return;
    }
    self->condition = key;
    self->lock_address = address;
    self->lock_tag = tag;
    self->lock_done = false;
    const std::uint32_t priority = Priority(*self);
    const auto after = std::ranges::find_if(condition_waiters_, [&](const Thread* other) {
        return other->condition > key || (other->condition == key && Priority(*other) > priority);
    });
    condition_waiters_.insert(after, self.get());
    const auto ended = [&] { return self->lock_done; };
    Block(*self, Thread::WaitKind::kCondition, lock, timeout, ended);
    if (self->lock_done) {
        c.x[0] = self->lock_result;
        return;
    }
    // Timed out: no longer waiting, for the signal or for the mutex a signal led it to.
    if (Thread* const owner = self->lock_owner) {
        const auto held = owner->held_locks.find(address);
        if (held != owner->held_locks.end()) {
            std::erase(held->second, self.get());
            if (held->second.empty()) {
                owner->held_locks.erase(held);
            }
        }
        self->lock_owner = nullptr;
    }
    std::erase(condition_waiters_, self.get());
    self->condition = 0;
    c.x[0] = kResultTimedOut;
}

void Kernel::SignalWaiter(Thread& thread) {
    const std::uint64_t address = thread.lock_address;
    if (!memory_.HasPermission(address, 4, kPermissionRead | kPermissionWrite)) {
        EndLockWait(thread, kResultInvalidCurrentMemory);
        return;
    }
    // Take the mutex if it is free; otherwise mark that others wait and queue for it.
    std::uint32_t previous = __atomic_load_n(Word(address), __ATOMIC_SEQ_CST);
    while (!__atomic_compare_exchange_n(Word(address), &previous,
                                        previous == 0 ? thread.lock_tag : previous | kHandleWaitMask, false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
    }
    if (previous == 0) {
        EndLockWait(thread, kResultSuccess);
    } else if (const std::shared_ptr<Thread> owner = handles_.Get<Thread>(previous & ~kHandleWaitMask)) {
        AddLockWaiter(*owner, thread);
    } else {
        EndLockWait(thread, kResultInvalidState);  // a tag of no thread
    }
}

void Kernel::SignalProcessWideKey(BiwaCpu& c) {
    const std::uint64_t key = c.x[0] & ~std::uint64_t{3};
    const std::int32_t count = Signed(c.x[1]);
    const std::scoped_lock lock(mutex_);
    std::int32_t woken = 0;
    auto waiter =
        std::ranges::find_if(condition_waiters_, [&](const Thread* thread) { return thread->condition == key; });
    while (waiter != condition_waiters_.end() && (*waiter)->condition == key && (count <= 0 || woken < count)) {
        Thread* const thread = *waiter;
        waiter = condition_waiters_.erase(waiter);
        thread->condition = 0;
        SignalWaiter(*thread);
        ++woken;
    }
    if ((waiter == condition_waiters_.end() || (*waiter)->condition != key) &&
        memory_.HasPermission(key, 4, kPermissionRead | kPermissionWrite)) {
        __atomic_store_n(Word(key), 0, __ATOMIC_SEQ_CST);  // no waiters left
    }
}

void Kernel::WakeArbiterWaiters(std::uint64_t address, std::int32_t count) {
    std::int32_t woken = 0;
    auto waiter = std::ranges::find_if(arbiter_waiters_,
                                       [&](const Thread* thread) { return thread->arbiter_address == address; });
    while (waiter != arbiter_waiters_.end() && (*waiter)->arbiter_address == address && (count <= 0 || woken < count)) {
        Thread* const thread = *waiter;
        waiter = arbiter_waiters_.erase(waiter);
        thread->arbiter_waiting = false;
        EndLockWait(*thread, kResultSuccess);
        ++woken;
    }
}

void Kernel::WaitForAddress(BiwaCpu& c) {
    const std::uint64_t address = c.x[0];
    const std::uint32_t type = W(c.x[1]);
    const std::uint64_t value = c.x[2];
    const auto timeout = static_cast<std::int64_t>(c.x[3]);
    const std::uint64_t size = type == 3 ? 8 : 4;
    if (IsKernelAddress(address)) {
        c.x[0] = kResultInvalidCurrentMemory;
        return;
    }
    if (address % size != 0) {
        c.x[0] = kResultInvalidAddress;
        return;
    }
    if (type > 3) {
        c.x[0] = kResultInvalidEnumValue;
        return;
    }
    const std::shared_ptr<Thread> self = t_current;
    if (self == nullptr) {
        throw GuestStop(GuestStop::Kind::kSupervisorCall, 0x34, c.pc);  // only guest threads wait
    }
    std::unique_lock lock(mutex_);
    if (!memory_.HasPermission(address, size, kPermissionRead | (type == 1 ? kPermissionWrite : 0))) {
        c.x[0] = kResultInvalidCurrentMemory;
        return;
    }
    const auto expected = static_cast<std::int32_t>(static_cast<std::uint32_t>(value));
    bool waits = false;
    switch (type) {
        case 0:  // WaitIfLessThan
            waits = static_cast<std::int32_t>(__atomic_load_n(Word(address), __ATOMIC_SEQ_CST)) < expected;
            break;
        case 1: {  // DecrementAndWaitIfLessThan: the decrement and the comparison are one atomic step
            std::uint32_t seen = __atomic_load_n(Word(address), __ATOMIC_SEQ_CST);
            while (static_cast<std::int32_t>(seen) < expected &&
                   !__atomic_compare_exchange_n(Word(address), &seen, seen - 1, false, __ATOMIC_SEQ_CST,
                                                __ATOMIC_SEQ_CST)) {
            }
            waits = static_cast<std::int32_t>(seen) < expected;
            break;
        }
        case 2:  // WaitIfEqual
            waits = static_cast<std::int32_t>(__atomic_load_n(Word(address), __ATOMIC_SEQ_CST)) == expected;
            break;
        default:  // WaitIfEqual64
            waits = __atomic_load_n(static_cast<std::uint64_t*>(sem_host(address)), __ATOMIC_SEQ_CST) == value;
            break;
    }
    if (!waits) {
        c.x[0] = kResultInvalidState;
        return;
    }
    if (timeout == 0) {
        c.x[0] = kResultTimedOut;
        return;
    }
    const std::uint32_t priority = Priority(*self);
    const auto after = std::ranges::find_if(arbiter_waiters_, [&](const Thread* other) {
        return other->arbiter_address > address || (other->arbiter_address == address && Priority(*other) > priority);
    });
    arbiter_waiters_.insert(after, self.get());
    self->arbiter_waiting = true;
    self->arbiter_address = address;
    self->lock_done = false;
    const auto ended = [&] { return self->lock_done; };
    Block(*self, Thread::WaitKind::kAddress, lock, timeout, ended);
    if (!self->lock_done) {
        std::erase(arbiter_waiters_, self.get());
        self->arbiter_waiting = false;
        c.x[0] = kResultTimedOut;
        return;
    }
    c.x[0] = self->lock_result;
}

void Kernel::SignalToAddress(BiwaCpu& c) {
    const std::uint64_t address = c.x[0];
    const std::uint32_t type = W(c.x[1]);
    const std::uint32_t value = W(c.x[2]);
    const std::int32_t count = Signed(c.x[3]);
    if (IsKernelAddress(address)) {
        c.x[0] = kResultInvalidCurrentMemory;
        return;
    }
    if (address % 4 != 0) {
        c.x[0] = kResultInvalidAddress;
        return;
    }
    if (type > 2) {
        c.x[0] = kResultInvalidEnumValue;
        return;
    }
    const std::scoped_lock lock(mutex_);
    if (type != 0) {
        // The new value (unsigned arithmetic, so the ends of the int32 range wrap as on the console).
        std::uint32_t next = value + 1;
        if (type == 2) {
            const auto waiting = std::ranges::count_if(
                arbiter_waiters_, [&](const Thread* thread) { return thread->arbiter_address == address; });
            if (waiting > 0) {
                next = count <= 0 || waiting <= count ? value - 1 : value;  // all woken, or some stay
            }
        }
        if (!memory_.HasPermission(address, 4, kPermissionRead | (next != value ? kPermissionWrite : 0))) {
            c.x[0] = kResultInvalidCurrentMemory;
            return;
        }
        std::uint32_t seen = value;
        if (next != value) {
            __atomic_compare_exchange_n(Word(address), &seen, next, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        } else {
            seen = __atomic_load_n(Word(address), __ATOMIC_SEQ_CST);
        }
        if (seen != value) {
            c.x[0] = kResultInvalidState;
            return;
        }
    }
    WakeArbiterWaiters(address, count);
    c.x[0] = kResultSuccess;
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
        WakeUp(*thread);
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
        const bool told = CallTimes::Get().on() && t_current != nullptr;
        const auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds(nanoseconds);
        std::this_thread::sleep_for(std::chrono::nanoseconds(nanoseconds));
        if (told) {
            const auto now = std::chrono::steady_clock::now();
            CallTimes::Wait(
                {.timed = static_cast<std::uint64_t>(nanoseconds), .late = Waited::Ns(now - until), .times = 1});
            t_current->signalled = until;  // no one signals a thread that is not in Block
            t_current->ran = now;
        }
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
    c.x[1] = Priority(*thread);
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
        case 0x01:
            SetHeapSize(c);
            return;
        case 0x02:
            SetMemoryPermission(c);
            return;
        case 0x03:
            SetMemoryAttribute(c);
            return;
        case 0x04:
            MapMemory(c);
            return;
        case 0x05:
            UnmapMemory(c);
            return;
        case 0x06:
            QueryMemory(c);
            return;
        case 0x2C:
            MapPhysicalMemory(c);
            return;
        case 0x2D:
            UnmapPhysicalMemory(c);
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
        case 0x13:
            MapSharedMemory(c);
            return;
        case 0x14:
            UnmapSharedMemory(c);
            return;
        case 0x15:
            CreateTransferMemory(c);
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
        case 0x1A:
            ArbitrateLock(c);
            return;
        case 0x1B:
            ArbitrateUnlock(c);
            return;
        case 0x1C:
            WaitProcessWideKeyAtomic(c);
            return;
        case 0x1D:
            SignalProcessWideKey(c);
            return;
        case 0x1F:
            ConnectToNamedPort(c);
            return;
        case 0x21:
            SendSyncRequest(c);
            return;
        case 0x22:
            SendSyncRequestWithUserBuffer(c);
            return;
        case 0x25:
            GetThreadId(c);
            return;
        case 0x26:
            Break(c);
            return;
        case 0x27:
            OutputDebugString(c);
            return;
        case 0x34:
            WaitForAddress(c);
            return;
        case 0x35:
            SignalToAddress(c);
            return;
        case 0x29:
            GetInfo(c);
            return;
        default:
            throw GuestStop(GuestStop::Kind::kSupervisorCall, imm, c.pc);
    }
}

void Kernel::ConnectToNamedPort(BiwaCpu& c) {
    constexpr std::size_t kNameMax = 12;  // with its zero
    const std::uint64_t address = c.x[1];
    std::string name;
    for (std::size_t i = 0; i < kNameMax; ++i) {
        if (!memory_.HasPermission(address + i, 1, kPermissionRead)) {
            c.x[0] = kResultInvalidPointer;
            return;
        }
        const auto character = static_cast<char>(sem_read(address + i, 1));
        if (character == '\0') {
            break;
        }
        name += character;
    }
    if (name.size() == kNameMax) {
        c.x[0] = kResultOutOfRange;
        return;
    }
    std::shared_ptr<ServiceObject> port = OpenNamedPort(name);
    if (port == nullptr) {
        throw GuestStop(GuestStop::Kind::kIpc, 0, c.pc, std::format("named port \"{}\" is not implemented", name));
    }
    const std::optional<std::uint32_t> handle = handles_.Add(std::make_shared<Session>(std::move(port)));
    c.x[0] = handle ? kResultSuccess : kResultOutOfHandles;
    c.x[1] = handle.value_or(0);
}

void Kernel::SendSyncRequest(BiwaCpu& c) {
    const std::shared_ptr<Session> session = handles_.Get<Session>(W(c.x[0]));
    if (session == nullptr) {
        c.x[0] = kResultInvalidHandle;
        return;
    }
    std::array<std::byte, hipc::kTlsMessageSize> message{};
    std::memcpy(message.data(), sem_host(c.tpidrro_el0), message.size());
    c.x[0] = Serve(*this, *session, message, c.tpidrro_el0, process_.process_id);
    std::memcpy(sem_host(c.tpidrro_el0), message.data(), message.size());
}

void Kernel::SendSyncRequestWithUserBuffer(BiwaCpu& c) {
    const std::uint64_t address = c.x[0];
    const std::uint64_t size = c.x[1];
    if (address % platform::kPageSize != 0) {
        c.x[0] = kResultInvalidAddress;
        return;
    }
    if (size == 0 || size % platform::kPageSize != 0) {
        c.x[0] = kResultInvalidSize;
        return;
    }
    if (address + size < address || !memory_.HasPermission(address, size, kPermissionRead | kPermissionWrite)) {
        c.x[0] = kResultInvalidCurrentMemory;
        return;
    }
    const std::shared_ptr<Session> session = handles_.Get<Session>(W(c.x[2]));
    if (session == nullptr) {
        c.x[0] = kResultInvalidHandle;
        return;
    }
    std::vector<std::byte> message(size);
    std::memcpy(message.data(), sem_host(address), message.size());
    c.x[0] = Serve(*this, *session, message, address, process_.process_id);
    std::memcpy(sem_host(address), message.data(), message.size());
}

void Kernel::Break(BiwaCpu& c) {
    const auto reason = static_cast<std::uint32_t>(c.x[0]);
    if ((reason & kBreakNotificationOnly) == 0) {
        throw GuestStop(GuestStop::Kind::kBreak, reason, c.pc);
    }
    ReportText text;
    WriteBreakNotification(text, c, CurrentThreadId());
    platform::WriteError(text.view());
}

void Kernel::OutputDebugString(BiwaCpu& c) {
    if (c.x[1] != 0) {
        ReportText text;
        WriteDebugString(text, c, CurrentThreadId());
        platform::WriteError(text.view());
    }
    c.x[0] = kResultSuccess;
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
            case InfoType::kUsedMemorySize: {
                const std::scoped_lock lock(mutex_);
                return UsedMemory();
            }
            case InfoType::kAslrRegionAddress:
                return kAslrRegion.base;
            case InfoType::kAslrRegionSize:
                return kAslrRegion.size;
            case InfoType::kStackRegionAddress:
                return kStackRegion.base;
            case InfoType::kStackRegionSize:
                return kStackRegion.size;
            case InfoType::kSystemResourceSizeTotal:
                return process_.system_resource_size;
            case InfoType::kTotalNonSystemMemorySize:  // the system resource is reserved from it
                return process_.memory_size - std::min(process_.system_resource_size, process_.memory_size);
            case InfoType::kUsedNonSystemMemorySize: {
                const std::scoped_lock lock(mutex_);
                return UsedNonSystemMemory();
            }
            case InfoType::kAliasRegionExtraSize:  // only processes made for the address sanitizer have one
                return 0;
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

Kernel* InstalledKernel() { return g_kernel.load(std::memory_order_acquire); }

std::uint64_t CurrentThreadId() { return t_current != nullptr ? t_current->id : 0; }

}  // namespace biwa::rt
