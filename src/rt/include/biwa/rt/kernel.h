// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "biwa/a64/cpu.h"
#include "biwa/core/error.h"
#include "biwa/platform/thread.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/handles.h"
#include "biwa/rt/memory_map.h"
#include "biwa/rt/system.h"

// Horizon's kernel as guest code reaches it, through SVCs (docs/design/05-runtime-os.md, "SVCs"):
// each SVC follows Horizon's rules, with Atmosphère's kernel as the reference. So far the process's
// address space and what svcQueryMemory and svcGetInfo report about it.

namespace biwa::rt {

// Results SVCs return in w0: the kernel's module (1) and a description (bits 9 and up).
inline constexpr std::uint32_t kResultSuccess = 0;
inline constexpr std::uint32_t kResultInvalidSize = 0xCA01;                 // 101
inline constexpr std::uint32_t kResultInvalidAddress = 0xCC01;              // 102
inline constexpr std::uint32_t kResultOutOfResource = 0xCE01;               // 103
inline constexpr std::uint32_t kResultOutOfMemory = 0xD001;                 // 104
inline constexpr std::uint32_t kResultOutOfHandles = 0xD201;                // 105
inline constexpr std::uint32_t kResultInvalidCurrentMemory = 0xD401;        // 106
inline constexpr std::uint32_t kResultInvalidNewMemoryPermission = 0xD801;  // 108
inline constexpr std::uint32_t kResultInvalidMemoryRegion = 0xDC01;         // 110
inline constexpr std::uint32_t kResultInvalidPriority = 0xE001;             // 112
inline constexpr std::uint32_t kResultInvalidCoreId = 0xE201;               // 113
inline constexpr std::uint32_t kResultInvalidHandle = 0xE401;               // 114
inline constexpr std::uint32_t kResultInvalidPointer = 0xE601;              // 115
inline constexpr std::uint32_t kResultInvalidCombination = 0xE801;          // 116
inline constexpr std::uint32_t kResultTimedOut = 0xEA01;                    // 117
inline constexpr std::uint32_t kResultCancelled = 0xEC01;                   // 118
inline constexpr std::uint32_t kResultOutOfRange = 0xEE01;                  // 119
inline constexpr std::uint32_t kResultInvalidEnumValue = 0xF001;            // 120
inline constexpr std::uint32_t kResultInvalidState = 0xFA01;                // 125
inline constexpr std::uint32_t kResultLimitReached = 0x10801;               // 132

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
    std::uint64_t system_resource_size = 0;         // the NPDM's; svcMapPhysicalMemory needs some
    std::array<std::uint64_t, 4> random_entropy{};  // drawn once, when the process is made
    bool is_application = true;
    // The services it may use (its NPDM's service access control), which sm: checks: a name
    // ending in '*' stands for every name with that start.
    std::vector<std::string> services{};
    // Its process ID: Horizon numbers its own processes up to 0x50, and an application started at
    // boot after its system applets comes around here.
    std::uint64_t process_id = 0x81;
    // Its work folder (docs/design/03-extract.md): its RomFS (romfs.bin) and save data (save/).
    std::filesystem::path work{};
};

class Thread;

// How often a thread's last waits (of one kind) were short, one of a few ending about when a host
// thread that slept would be awake again: whether the next is worth spinning for.
class ShortWaits {
   public:
    void Add(bool was_short) { share_ += ((was_short ? 1.0F : 0.0F) - share_) / 8.0F; }
    [[nodiscard]] bool Likely() const { return share_ >= 0.25F; }

   private:
    float share_ = 0.0F;  // the newer the more, about the last eight
};

// What svcWaitSynchronization waits for: threads (signaled once they exit) and readable events.
// Its state and its waiters are the kernel's, under its lock.
class SyncObject : public KernelObject {
   public:
    [[nodiscard]] virtual bool IsSignaled() const = 0;
    std::vector<Thread*> waiters;  // threads waiting for it, in the order they began
};

// A guest thread as the kernel knows it. Each runs on a host thread of its own
// (platform::HostThread); the main thread on the one that boots the game. Fields after `id` are
// the kernel's to change, under its lock.
class Thread : public SyncObject {
   public:
    enum class State : std::uint8_t { kCreated, kRunning, kExited };

    [[nodiscard]] bool IsSignaled() const override { return state == State::kExited; }

    std::uint64_t id = 0;  // svcGetThreadId
    std::uint64_t entry = 0;
    std::uint64_t argument = 0;
    std::uint64_t stack_top = 0;
    std::uint64_t thread_local_region = 0;  // its 0x200 bytes: TPIDRRO_EL0
    std::uint32_t priority = 0;
    std::int32_t ideal_core = 0;  // or -1: any
    std::uint64_t affinity_mask = 0;
    State state = State::kCreated;
    bool started = false;  // by svcStartThread (not the main thread)
    platform::HostThread host;

    // Locks it holds that others wait for (guest mutexes): address -> the waiters, highest
    // priority first, in the order they came among equals.
    std::map<std::uint64_t, std::vector<Thread*>> held_locks;
    // A wait for a guest mutex (svcArbitrateLock) or condition variable (svcWaitProcessWideKeyAtomic).
    Thread* lock_owner = nullptr;    // the thread whose lock it waits for
    std::uint64_t lock_address = 0;  // that mutex
    std::uint32_t lock_tag = 0;      // what the mutex holds once it is this thread's
    std::uint64_t condition = 0;     // the condition variable it waits on, or 0
    bool lock_done = false;          // the wait ended, with lock_result
    std::uint32_t lock_result = 0;
    // A wait in the address arbiter (svcWaitForAddress), on its own queue: no priority inheritance.
    bool arbiter_waiting = false;
    std::uint64_t arbiter_address = 0;

    // What ends any of its waits, and the same for one that has not gone to sleep yet but spins,
    // without the kernel's lock: whether it was woken since the wait began.
    std::condition_variable wake;
    std::atomic<bool> woken = false;
    enum class WaitKind : std::uint8_t { kObjects, kMutex, kCondition, kAddress };
    std::array<ShortWaits, 4> short_waits{};  // of each kind
    // svcWaitSynchronization's state.
    SyncObject* synced = nullptr;  // the object that ended its wait
    bool waiting = false;          // in svcWaitSynchronization, so svcCancelSynchronization ends it
    bool cancelled = false;        // svcCancelSynchronization ended its wait
    bool cancel_pending = false;   // svcCancelSynchronization came while it was not waiting

    // For --stats (Waited): the signal or the time that ended its last wait, and when it ran again;
    // of a signal, the guest thread that gave it (its id; 0: none) and these two of that thread's.
    std::chrono::steady_clock::time_point signalled{};
    std::chrono::steady_clock::time_point ran{};
    std::uint64_t signaller = 0;
    std::chrono::steady_clock::time_point signaller_signalled{};
    std::chrono::steady_clock::time_point signaller_ran{};
};

// An event's readable end (Horizon's KReadableEvent): what threads wait for. Manual reset: waking
// threads does not clear it.
class ReadableEvent : public SyncObject {
   public:
    [[nodiscard]] bool IsSignaled() const override { return signaled; }
    bool signaled = false;
};

// An event (Horizon's KEvent), named by its writable handle: it signals and clears its readable end.
class Event : public KernelObject {
   public:
    std::shared_ptr<ReadableEvent> readable = std::make_shared<ReadableEvent>();
};

// The process itself (Horizon's KProcess) as an object: what the current process's pseudo-handle
// names when a request copies it to a service.
class Process : public KernelObject {};

// A block of memory a service shares with the process (Horizon's KSharedMemory). Biwa keeps one
// copy of its bytes: here while it is not mapped, in the guest's pages while it is, so the process
// has it mapped at one address at a time. Its fields are the kernel's, under its lock.
class SharedMemory : public KernelObject {
   public:
    SharedMemory(std::size_t size, std::uint32_t map_permission) : bytes(size), permission(map_permission) {}
    std::vector<std::byte> bytes;  // its contents while it is not mapped
    std::uint32_t permission;      // what the process maps it with: svc::MemoryPermission R or RW
    std::uint64_t mapped_at = 0;   // where the process has it, or 0
};

class Kernel;

// Pages the process lends in place to whoever it gives a handle (Horizon's KTransferMemory): while
// the memory lasts they are Locked, with the permission the process keeps (the host's protection
// too); when its last reference goes, the process's handles and any a service keeps, they are the
// process's again, read-write. The kernel must not drop that reference under its lock.
class TransferMemory : public KernelObject {
   public:
    TransferMemory(Kernel& kernel, std::uint64_t address, std::uint64_t size, std::uint32_t permission)
        : kernel_(&kernel), address_(address), size_(size), permission_(permission) {}
    ~TransferMemory() override;
    TransferMemory(const TransferMemory&) = delete;
    TransferMemory& operator=(const TransferMemory&) = delete;
    TransferMemory(TransferMemory&&) = delete;
    TransferMemory& operator=(TransferMemory&&) = delete;

    [[nodiscard]] std::uint64_t address() const { return address_; }
    [[nodiscard]] std::uint64_t size() const { return size_; }
    // What the process keeps while it lasts: svc::MemoryPermission None, R or RW.
    [[nodiscard]] std::uint32_t permission() const { return permission_; }

   private:
    Kernel* kernel_;
    std::uint64_t address_;
    std::uint64_t size_;
    std::uint32_t permission_;
};

// svcCreateThread's and svcSetThreadCoreMask's special cores.
inline constexpr std::int32_t kIdealCoreDontCare = -1;
inline constexpr std::int32_t kIdealCoreUseProcessValue = -2;
inline constexpr std::int32_t kIdealCoreNoUpdate = -3;

// Horizon's ThreadLocalRegion: where the kernel puts a thread's handle in it (after the IPC
// message's 0x100 bytes and the kernel's flags).
inline constexpr std::uint64_t kThreadLocalRegionSize = 0x200;
inline constexpr std::uint64_t kThreadLocalHandleOffset = 0x110;

class Kernel {
   public:
    // A process with nothing mapped yet: its address space (kAddressSpace) all Free, its handle
    // table empty.
    explicit Kernel(const ProcessInfo& process);
    ~Kernel();
    Kernel(const Kernel&) = delete;
    Kernel& operator=(const Kernel&) = delete;
    Kernel(Kernel&&) = delete;
    Kernel& operator=(Kernel&&) = delete;

    [[nodiscard]] const ProcessInfo& process() const { return process_; }
    [[nodiscard]] MemoryMap& memory() { return memory_; }
    [[nodiscard]] const MemoryMap& memory() const { return memory_; }
    [[nodiscard]] HandleTable& handles() { return handles_; }
    // What the console reports about itself, which services share.
    [[nodiscard]] SystemState& system() { return system_; }
    // The object a request's handle names as the kernel takes it for IPC: the current thread's and
    // process's pseudo-handles name their objects. Null when it names nothing.
    [[nodiscard]] std::shared_ptr<KernelObject> ObjectForIpc(std::uint32_t handle) const;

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

    // The threads' SVCs, as Horizon's (Atmosphère's kernel is the reference). A thread's handle may
    // be the current thread's pseudo-handle wherever Horizon takes one.
    // svcCreateThread (0x08): x1 = entry, x2 = argument, x3 = stack top, w4 = priority, w5 = core
    // (-2: the process's ideal core). The thread waits, created, for svcStartThread, with its own
    // thread-local region holding its handle at 0x110. Returns w0, w1 = its handle.
    void CreateThread(BiwaCpu& c);
    // svcStartThread (0x09): w0 = the thread, which runs from its entry with x0 = its argument,
    // sp = its stack top. InvalidState if it already ran.
    void StartThread(BiwaCpu& c);
    // svcSleepThread (0x0B): x0 = nanoseconds; 0, -1 and -2 yield.
    static void SleepThread(BiwaCpu& c);
    // svcGetThreadPriority (0x0C): w1 = the thread; w0, w1 = its priority, raised to that of the
    // highest-priority thread waiting for a mutex it holds (Horizon's priority inheritance).
    void GetThreadPriority(BiwaCpu& c) const;
    // svcSetThreadPriority (0x0D): w0 = the thread, w1 = the priority (0 to 63, in the NPDM's).
    void SetThreadPriority(BiwaCpu& c);
    // svcGetThreadCoreMask (0x0E): w2 = the thread; w0, w1 = its ideal core, x2 = its affinity.
    void GetThreadCoreMask(BiwaCpu& c) const;
    // svcSetThreadCoreMask (0x0F): w0 = the thread, w1 = the ideal core (-1 any, -2 the process's,
    // -3 unchanged), x2 = the affinity mask (inside the process's).
    void SetThreadCoreMask(BiwaCpu& c);
    // svcGetCurrentProcessorNumber (0x10): w0 = a core of the thread's (its ideal one, as the
    // host's scheduler places threads where it likes).
    void GetCurrentProcessorNumber(BiwaCpu& c) const;
    // svcGetThreadId (0x25): w1 = the thread; w0, x1 = its ID.
    void GetThreadId(BiwaCpu& c) const;

    // Handles and synchronisation, as Horizon's.
    // svcCloseHandle (0x16): w0 = a handle in the table (not a pseudo-handle).
    void CloseHandle(BiwaCpu& c);
    // svcCreateEvent (0x45): w0, w1 = the writable handle (the event), w2 = the readable one.
    void CreateEvent(BiwaCpu& c);
    // svcSignalEvent (0x11): w0 = a writable handle.
    void SignalEvent(BiwaCpu& c);
    // Signals and clears `event` as svcSignalEvent and svcClearEvent do, for services.
    void Signal(Event& event);
    // Signals `event` at each of the display's vsyncs from now on (VsyncAtOrAfter), on a host
    // thread, as the console's display does whether or not anything is presented: the display's
    // vsync event, once a client asks for it. Once; the kernel stops it as it ends.
    void StartVsync(std::shared_ptr<Event> event);
    void Clear(Event& event);
    // svcClearEvent (0x12): w0 = either handle of an event; clearing a clear event succeeds.
    void ClearEvent(BiwaCpu& c);
    // svcResetSignal (0x17): w0 = a readable handle (or the process's, never signaled here);
    // InvalidState when it was not signaled.
    void ResetSignal(BiwaCpu& c);
    // svcWaitSynchronization (0x18): x1 = the handles (0 to 64; duplicates allowed), w2 = how many,
    // x3 = the timeout in nanoseconds (0: poll, negative: none). Returns w0, w1 = the index of the
    // object that ended the wait: one already signaled (the lowest), else the first to signal.
    // Order as Horizon's: signaled objects, then a zero timeout (TimedOut), then a cancellation
    // pending since the thread last waited (Cancelled, and the cancellation is spent).
    void WaitSynchronization(BiwaCpu& c);
    // svcCancelSynchronization (0x19): w0 = a thread: ends its svcWaitSynchronization with
    // Cancelled, or, when it is not in one, makes its next one end so.
    void CancelSynchronization(BiwaCpu& c);

    // Guest mutexes and condition variables, as Horizon's (KConditionVariable). A mutex is a word
    // in guest memory: 0, or its owner's handle with 0x40000000 while others wait; the guest takes
    // and gives it with exclusives and calls the kernel only when others wait. The kernel's reads
    // and writes of these words are host atomics, as the guest's exclusives are.
    // svcArbitrateLock (0x1A): w0 = the owner's handle, x1 = the mutex, w2 = this thread's tag.
    // Waits until the owner hands the mutex over, unless the mutex no longer holds that owner with
    // waiters (then it returns at once, and the guest tries again). Not cancellable, no timeout.
    void ArbitrateLock(BiwaCpu& c);
    // svcArbitrateUnlock (0x1B): x0 = the mutex. Hands it to its highest-priority waiter (the
    // mutex then holds that waiter's tag, with 0x40000000 if others still wait), or writes 0.
    void ArbitrateUnlock(BiwaCpu& c);
    // svcWaitProcessWideKeyAtomic (0x1C): x0 = the mutex (this thread's), x1 = the condition
    // variable, w2 = this thread's tag, x3 = the timeout in nanoseconds (0: none at all, negative:
    // no limit). Releases the mutex as svcArbitrateUnlock and sets the condition variable's word
    // to 1 (waiters), then waits. A signal makes the thread the mutex's owner, or its waiter, so it
    // returns holding it. A timeout returns TimedOut without it, as Horizon does: the SDK takes it
    // back itself.
    void WaitProcessWideKeyAtomic(BiwaCpu& c);
    // svcSignalProcessWideKey (0x1D): x0 = the condition variable, w1 = how many waiters to wake
    // (0 or less: all), highest priority first. The word becomes 0 when none is left. No result.
    void SignalProcessWideKey(BiwaCpu& c);

    // The address arbiter, as Horizon's (KAddressArbiter): waits on words in guest memory that
    // the guest changes itself, compared as signed 32-bit values (a 64-bit one for WaitIfEqual64).
    // svcWaitForAddress (0x34): x0 = the address, w1 = the type (0 wait if less than, 1 decrement
    // and wait if less than, 2 wait if equal, 3 wait if equal, 64-bit), x2 = the value, x3 = the
    // timeout. When the comparison does not hold, InvalidState and nothing changes; type 1
    // decrements atomically when it holds, before a zero timeout returns TimedOut.
    void WaitForAddress(BiwaCpu& c);
    // svcSignalToAddress (0x35): x0 = the address, w1 = the type (0 signal, 1 signal and increment
    // if equal, 2 signal and modify by the waiting count if equal), w2 = the value, w3 = how many
    // to wake (0 or less: all), highest priority first. Type 2 writes value - 1 when the signal
    // wakes every waiter there is, value when some stay, value + 1 when none waits.
    void SignalToAddress(BiwaCpu& c);

    // The memory SVCs, as Horizon's (KPageTableBase). Ranges are whole pages; the checks and their
    // results follow Atmosphère's kernel, and a range must be one kind of memory throughout. Host
    // pages follow: committed, decommitted and protected with the guest's.
    // svcSetHeapSize (0x01): x1 = the size (2 MiB steps, below 8 GiB). Grows the heap from the
    // heap region's start with zeroed pages (Normal, RW-) or shrinks it (pages Normal, RW-, no
    // attribute), within the region and the memory the process may use. w0, x1 = the heap.
    void SetHeapSize(BiwaCpu& c);
    // svcSetMemoryPermission (0x02): x0, x1 = the range, w2 = None, R or RW; for memory that may
    // be reprotected (heap, data) and has no attribute.
    void SetMemoryPermission(BiwaCpu& c);
    // svcSetMemoryAttribute (0x03): x0, x1 = the range, w2 = the mask, w3 = the value: Uncached
    // where the state allows it; PermissionLocked can only be set.
    void SetMemoryAttribute(BiwaCpu& c);
    // svcMapMemory (0x04): x0 = the destination in the stack region (Free), x1 = the source (RW-
    // memory that may be aliased, no attribute), x2 = the size. Horizon maps the same pages twice;
    // Biwa moves them: the bytes go to the destination (Stack, RW-), and the source, Locked with no
    // permission, is decommitted until unmapped.
    void MapMemory(BiwaCpu& c);
    // svcUnmapMemory (0x05): the same arguments, for pages one svcMapMemory mapped from those very
    // pages of the source (InvalidMemoryRegion otherwise). The bytes move back to the source.
    void UnmapMemory(BiwaCpu& c);
    // svcMapPhysicalMemory (0x2C): x0, x1 = a range of the alias region; its Free pages become
    // zeroed memory (Normal, RW-), counted as used. Needs a system resource (InvalidState).
    void MapPhysicalMemory(BiwaCpu& c);
    // svcUnmapPhysicalMemory (0x2D): its pages must be such memory or Free; they become Free.
    void UnmapPhysicalMemory(BiwaCpu& c);
    // svcMapSharedMemory (0x13): w0 = a shared memory's handle, x1, x2 = Free pages of its size in the
    // ASLR region, outside the heap and alias regions, w3 = the permission (R or RW, and the one the
    // memory allows). The pages become Shared, with its bytes; closing its handles leaves them so. A
    // second mapping of a memory that is mapped already stops the code (GuestStop::Kind::kUnsupported).
    void MapSharedMemory(BiwaCpu& c);
    // svcUnmapSharedMemory (0x14): w0, x1, x2 as above, for where that memory is mapped
    // (InvalidMemoryRegion for other Shared pages). The pages become Free; their bytes go back to it.
    void UnmapSharedMemory(BiwaCpu& c);
    // Maps `words` as code guest code may call (the runtime's NVN functions): pages of the kernel
    // region, between guard pages, Static (rtld takes every Code block for a module) and
    // read-execute. Returns their address.
    Result<std::uint64_t> MapRuntimeCode(std::span<const std::uint32_t> words);
    // Maps `size` zeroed bytes (whole pages) the runtime gives the guest to read and write (the movie
    // decoders' input buffers): pages of the kernel region, between guard pages, Static and
    // read-write, kept for the run. Returns their address.
    Result<std::uint64_t> MapRuntimeData(std::uint64_t size);
    // Lets a service change its shared memory where its bytes are: the guest's pages while it is
    // mapped (writable to the host for the moment), else the memory's own copy. Under the lock.
    void UpdateSharedMemory(SharedMemory& memory, const std::function<void(std::span<std::byte>)>& update);
    // svcCreateTransferMemory (0x15): x1, x2 = pages that may be transferred (Normal, CodeData,
    // AliasCodeData), read-write with no attribute; w3 = what the process keeps of them (None, R or
    // RW). Out: w1 = a TransferMemory's handle; the pages are Locked with that permission until it
    // ends.
    void CreateTransferMemory(BiwaCpu& c);

    // Waits until every thread the game started has exited.
    void WaitForThreads();
    // The current thread (the main one) has called svcExitThread: marks it exited, then waits as
    // WaitForThreads.
    void ExitMainThread();
    [[nodiscard]] std::uint32_t RunningThreads() const;

    // svcQueryMemory (0x06): x0 = where to write the 0x28-byte svc::MemoryInfo, x2 = the address.
    // Returns w0 = the result, w1 = the page info (always 0).
    void QueryMemory(BiwaCpu& c) const;

    // IPC (biwa/rt/ipc.h), served on the calling thread.
    // svcConnectToNamedPort (0x1F): x1 = the port's name (up to 11 characters and a zero). Returns
    // w0, w1 = a session to it. OutOfRange for a longer name, InvalidPointer when the guest may not
    // read it; a port Biwa does not have stops the code.
    void ConnectToNamedPort(BiwaCpu& c);
    // svcSendSyncRequest (0x21): w0 = a session; the message is in the thread-local region's first
    // 0x100 bytes, and the reply replaces it.
    void SendSyncRequest(BiwaCpu& c);
    // svcSendSyncRequestWithUserBuffer (0x22): x0, x1 = the message's buffer (whole pages the guest
    // may read and write), w2 = a session.
    void SendSyncRequestWithUserBuffer(BiwaCpu& c);

    // svcBreak (0x26): w0 = the reason (svc::BreakReason), x1 = an address, x2 = a size. A break
    // that is only a notification for a debugger (bit 31: an NRO loaded or unloaded) is logged and
    // returns, with the registers as they were, as Horizon's does when no debugger is attached;
    // any other ends the process, so it stops the code (GuestStop::Kind::kBreak) with a report.
    static void Break(BiwaCpu& c);

    // svcOutputDebugString (0x27): x0 = the text, x1 = its size. Logs the text (as much of it as
    // the guest may read) and returns w0 = success, as a retail console does.
    static void OutputDebugString(BiwaCpu& c);

    // svcGetInfo (0x29): w1 = the info type, w2 = a handle, x3 = the subtype. Returns w0 = the
    // result, x1 = the value. Info types Horizon has that Biwa does not report yet stop the code
    // (GuestStop::Kind::kInfo); others are an invalid enum value, as Atmosphère's kernel answers.
    void GetInfo(BiwaCpu& c) const;

   private:
    friend class TransferMemory;
    // The pages of a transfer memory that ends: read-write and unlocked again (takes the lock).
    void UnlockTransferMemory(const TransferMemory& memory);
    // The thread a handle names (the current thread's pseudo-handle too), or null.
    [[nodiscard]] std::shared_ptr<Thread> ThreadOf(std::uint32_t handle) const;
    // Runs a started thread on its host thread until it exits.
    void RunThread(const std::shared_ptr<Thread>& thread);
    // Marks a thread exited and wakes those waiting for it (under the lock).
    void ThreadExited(Thread& thread);
    // Ends the waits `object` signals (under the lock).
    static void Notify(SyncObject& object);
    // The guest-mutex helpers (under the lock): queue a waiter on an owner's lock; take a lock's
    // highest-priority waiter as its next owner, the others moving to it; end a waiter's wait;
    // signal one condition variable waiter.
    static void AddLockWaiter(Thread& owner, Thread& waiter);
    static Thread* TakeLockWaiter(Thread& owner, std::uint64_t address, bool& more);
    static void EndLockWait(Thread& thread, std::uint32_t result);
    void SignalWaiter(Thread& thread);
    // Memory the process uses, as its memory limit counts it and svcGetInfo reports it: code, heap
    // and physical memory, the main stack, and the system resource the NPDM reserves (Horizon's
    // GetUsedUserPhysicalMemorySize); without that resource (UsedNonSystemMemory). Under the lock.
    [[nodiscard]] std::uint64_t UsedMemory() const;
    [[nodiscard]] std::uint64_t UsedNonSystemMemory() const;
    // The properties every page of a range shares when they include `state_flags` (KernelState),
    // the permission when one is given, and no attribute outside `attribute_ignored`; nothing
    // otherwise (Horizon's CheckMemoryState).
    [[nodiscard]] std::optional<MemoryProperties> CheckRange(std::uint64_t address, std::uint64_t size,
                                                             std::uint32_t state_flags,
                                                             std::optional<std::uint32_t> permission,
                                                             std::uint32_t attribute_ignored) const;
    // Ends the waits of up to `count` (0 or less: all) arbiter waiters on `address` (under the lock).
    void WakeArbiterWaiters(std::uint64_t address, std::int32_t count);

    // Maps `size` bytes for the kernel in `region` between guard pages, committed read-write.
    Result<std::uint64_t> MapKernelPages(Region region, std::uint64_t size, MemoryState state);
    // A zeroed 0x200-byte thread-local region: the next free one of a thread-local page, or the
    // first of a new page.
    Result<std::uint64_t> CreateThreadLocalRegion();

    ProcessInfo process_;
    std::shared_ptr<Process> process_object_ = std::make_shared<Process>();
    SystemState system_;
    MemoryMap memory_;
    HandleTable handles_;
    mutable std::mutex mutex_;                // guards the fields below
    std::vector<std::uint64_t> local_pages_;  // thread-local pages, in the order they were mapped
    std::vector<std::uint8_t> local_used_;    // per page, a bit for each of its eight regions
    std::uint64_t process_local_region_ = 0;
    std::uint64_t next_thread_id_ = 1;
    std::vector<std::shared_ptr<Thread>> threads_;  // those started, but the main one
    std::uint32_t running_ = 0;                     // of them, those that have not exited
    std::condition_variable exited_;
    std::vector<Thread*> condition_waiters_;  // by condition variable, then priority, then arrival
    std::vector<Thread*> arbiter_waiters_;    // by address, then priority, then arrival
    // svcMapMemory's moves: destination, source, size; Horizon's page aliases.
    struct Moved {
        std::uint64_t destination;
        std::uint64_t source;
        std::uint64_t size;
    };
    std::vector<Moved> moved_;
    std::uint64_t heap_size_ = 0;
    struct VsyncThread;
    std::unique_ptr<VsyncThread> vsync_;  // StartVsync's (the lock guards starting it)
};

// Makes rt_svc go to `kernel` (biwa/rt/dispatch.h, SetSupervisorCall); null for none, so SVCs stop
// the code. The kernel must outlive the guest code that calls it.
void InstallKernel(Kernel* kernel);

// The kernel InstallKernel installed, or null.
[[nodiscard]] Kernel* InstalledKernel();

// The calling thread's guest thread ID (svcGetThreadId), or 0 when it runs none.
[[nodiscard]] std::uint64_t CurrentThreadId();

}  // namespace biwa::rt
