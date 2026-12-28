// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// In the address space test program: svcQueryMemory writes into the process's guest window.

#include "biwa/rt/kernel.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/lifted.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/dispatch.h"
#include "call_times.h"

namespace {

using biwa::platform::kPageSize;
using biwa::rt::GuestStop;
using biwa::rt::InfoType;
using biwa::rt::kCurrentProcessHandle;
using biwa::rt::Kernel;
using biwa::rt::kHeapRegion;
using biwa::rt::kWindow;

constexpr std::uint64_t kAddressSpaceEnd = std::uint64_t{1} << 39;
using biwa::rt::Mapping;
using biwa::rt::MemoryProperties;
using biwa::rt::MemoryState;

constexpr MemoryProperties kHeap{.state = MemoryState::kNormal,
                                 .permission = biwa::rt::kPermissionRead | biwa::rt::kPermissionWrite};

biwa::rt::ProcessInfo Process() {
    return {.program_id = 0x0100'0000'0000'1000,
            .core_mask = 0b111,
            .priority_mask = 0xFFFF'FFFF'FFFF'FFF0,
            .memory_size = 0x1'0000'0000,
            .main_stack_size = 0x10'0000,
            .random_entropy = {11, 22, 33, 44},
            .is_application = true};
}

// A kernel with the heap's first pages mapped read-write and committed.
class KernelTest : public ::testing::Test {
   protected:
    void SetUp() override {
        ASSERT_TRUE(biwa::rt::CommitGuest(kHeapRegion.base, 2 * kPageSize, biwa::platform::Protection::kReadWrite));
        ASSERT_TRUE(kernel_.memory().Set(kHeapRegion.base, 2 * kPageSize, kHeap, Mapping::kMap));
    }
    void TearDown() override {
        EXPECT_TRUE(biwa::rt::DecommitGuest(kHeapRegion.base, 2 * kPageSize));
        EXPECT_TRUE(biwa::rt::DecommitGuest(biwa::rt::kStackRegion.base, 0x20'0000));  // the main stack
        EXPECT_TRUE(biwa::rt::DecommitGuest(biwa::rt::kKernelRegion.base, 0x1'0000));  // thread-local pages
    }

    struct Answer {
        std::uint64_t result;
        std::uint64_t value;
    };
    Answer Info(std::uint64_t type, std::uint64_t handle, std::uint64_t subtype) {
        BiwaCpu c{};
        c.x[1] = type;
        c.x[2] = handle;
        c.x[3] = subtype;
        c.x[1] |= 0xDEAD'0000'0000'0000;  // only w1 and w2 count
        c.x[2] |= 0xBEEF'0000'0000'0000;
        kernel_.GetInfo(c);
        return {c.x[0], c.x[1]};
    }
    std::uint64_t Value(InfoType type) {
        const Answer answer = Info(static_cast<std::uint32_t>(type), kCurrentProcessHandle, 0);
        EXPECT_EQ(answer.result, biwa::rt::kResultSuccess) << static_cast<std::uint32_t>(type);
        return answer.value;
    }

    Kernel kernel_{Process()};
};

// svc::MemoryInfo, as guest code reads it.
struct GuestMemoryInfo {
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    std::uint32_t state = 0;
    std::uint32_t attribute = 0;
    std::uint32_t permission = 0;
    std::uint32_t ipc_count = 0;
    std::uint32_t device_count = 0;
    std::uint32_t padding = 0;
    friend bool operator==(const GuestMemoryInfo&, const GuestMemoryInfo&) = default;
};

GuestMemoryInfo ReadInfo(std::uint64_t at) {
    return {sem_read(at, 8),
            sem_read(at + 0x08, 8),
            static_cast<std::uint32_t>(sem_read(at + 0x10, 4)),
            static_cast<std::uint32_t>(sem_read(at + 0x14, 4)),
            static_cast<std::uint32_t>(sem_read(at + 0x18, 4)),
            static_cast<std::uint32_t>(sem_read(at + 0x1C, 4)),
            static_cast<std::uint32_t>(sem_read(at + 0x20, 4)),
            static_cast<std::uint32_t>(sem_read(at + 0x24, 4))};
}

TEST_F(KernelTest, QueriesMemoryInsideAndOutsideTheAddressSpace) {
    const std::uint64_t out = kHeapRegion.base + 0x104;  // svc::MemoryInfo needs no alignment
    const auto query = [&](std::uint64_t address) {
        for (std::uint64_t i = 0; i < 0x28; i += 4) {
            sem_write(out + i, 4, 0xFFFF'FFFF);
        }
        BiwaCpu c{};
        c.x[0] = out;
        c.x[1] = 0x1234;
        c.x[2] = address;
        kernel_.QueryMemory(c);
        EXPECT_EQ(c.x[0], biwa::rt::kResultSuccess);
        EXPECT_EQ(c.x[1], 0U);  // page info
        return ReadInfo(out);
    };
    EXPECT_EQ(query(kHeapRegion.base + kPageSize + 8), (GuestMemoryInfo{kHeapRegion.base, 2 * kPageSize, 5, 0, 3}));
    // Horizon's address space is all 39 bits; outside the window it is Free.
    EXPECT_EQ(query(0), (GuestMemoryInfo{0, kHeapRegion.base, 0, 0, 0}));
    EXPECT_EQ(query(kWindow.base), (GuestMemoryInfo{0, kHeapRegion.base, 0, 0, 0}));
    const std::uint64_t free_end = kHeapRegion.base + (2 * kPageSize);
    EXPECT_EQ(query(kWindow.end()), (GuestMemoryInfo{free_end, kAddressSpaceEnd - free_end, 0, 0, 0}));
    const GuestMemoryInfo inaccessible{kAddressSpaceEnd, 0 - kAddressSpaceEnd, 0x10, 0, 0};
    EXPECT_EQ(query(kAddressSpaceEnd), inaccessible);
    EXPECT_EQ(query(~std::uint64_t{0}), inaccessible);
}

// rtld finds the modules by walking the address space with svcQueryMemory, from one block to the
// next, until the address wraps: the Inaccessible block ends exactly at 2^64.
TEST_F(KernelTest, LetsTheGuestWalkTheAddressSpace) {
    std::vector<std::uint64_t> bases;
    std::uint64_t address = 0;
    do {
        BiwaCpu c{};
        c.x[0] = kHeapRegion.base;
        c.x[2] = address;
        kernel_.QueryMemory(c);
        ASSERT_EQ(c.x[0], biwa::rt::kResultSuccess);
        const GuestMemoryInfo info = ReadInfo(kHeapRegion.base);
        bases.push_back(info.base);
        address = info.base + info.size;
    } while (address != 0 && bases.size() < 10);
    EXPECT_EQ(bases,
              (std::vector<std::uint64_t>{0, kHeapRegion.base, kHeapRegion.base + (2 * kPageSize), kAddressSpaceEnd}));
}

// Horizon writes the answer as user code would: where user code could not write it, nothing is
// written and the pointer is invalid.
TEST_F(KernelTest, QueriesMemoryOnlyIntoPagesTheGuestCanWrite) {
    MemoryProperties read_only = kHeap;
    read_only.permission = biwa::rt::kPermissionRead;
    ASSERT_TRUE(kernel_.memory().Set(kHeapRegion.base + kPageSize, kPageSize, read_only));
    for (const std::uint64_t out : {kHeapRegion.base + kPageSize, kHeapRegion.base + kPageSize - 8,
                                    kHeapRegion.base + (2 * kPageSize), std::uint64_t{0}, kAddressSpaceEnd - 8}) {
        BiwaCpu c{};
        c.x[0] = out;
        c.x[2] = kHeapRegion.base;
        kernel_.QueryMemory(c);
        EXPECT_EQ(c.x[0], biwa::rt::kResultInvalidPointer) << std::hex << out;
    }
    EXPECT_EQ(sem_read(kHeapRegion.base + kPageSize - 8, 8), 0U);
}

// The regions the SDK lays itself out in: the ASLR region is the window; heap, alias and stack
// lie inside it without overlapping.
TEST_F(KernelTest, ReportsTheRegions) {
    const std::uint64_t aslr = Value(InfoType::kAslrRegionAddress);
    const std::uint64_t aslr_end = aslr + Value(InfoType::kAslrRegionSize);
    EXPECT_EQ(aslr, kWindow.base);
    EXPECT_EQ(aslr_end, kWindow.end());
    EXPECT_LE(aslr_end, std::uint64_t{1} << 39);
    const std::array<std::array<InfoType, 2>, 3> regions = {{
        {InfoType::kHeapRegionAddress, InfoType::kHeapRegionSize},
        {InfoType::kAliasRegionAddress, InfoType::kAliasRegionSize},
        {InfoType::kStackRegionAddress, InfoType::kStackRegionSize},
    }};
    std::array<biwa::rt::Region, 3> reported{};
    for (std::size_t i = 0; i < regions.size(); ++i) {
        reported[i] = {Value(regions[i][0]), Value(regions[i][1])};
        EXPECT_GT(reported[i].size, 0U);
        EXPECT_TRUE(biwa::rt::kAslrRegion.Contains(reported[i].base, reported[i].size));
        for (std::size_t j = 0; j < i; ++j) {
            EXPECT_TRUE(reported[i].end() <= reported[j].base || reported[j].end() <= reported[i].base) << i << j;
        }
    }
    EXPECT_EQ(reported[0].base, kHeapRegion.base);
    EXPECT_EQ(reported[1].base, biwa::rt::kAliasRegion.base);
    EXPECT_EQ(reported[2].base, biwa::rt::kStackRegion.base);
}

// Used memory counts the code, the heap and the main thread's stack.
TEST_F(KernelTest, ReportsTheProcess) {
    EXPECT_EQ(Value(InfoType::kCoreMask), 0b111U);
    EXPECT_EQ(Value(InfoType::kPriorityMask), 0xFFFF'FFFF'FFFF'FFF0U);
    EXPECT_EQ(Value(InfoType::kProgramId), 0x0100'0000'0000'1000U);
    EXPECT_EQ(Value(InfoType::kIsApplication), 1U);
    EXPECT_EQ(Value(InfoType::kTotalMemorySize), 0x1'0000'0000U);
    EXPECT_EQ(Value(InfoType::kUsedMemorySize), (2 * kPageSize) + 0x10'0000);
    ASSERT_TRUE(kernel_.memory().Set(kWindow.base, 3 * kPageSize, {.state = MemoryState::kCode}, Mapping::kMap));
    ASSERT_TRUE(kernel_.memory().Set(kWindow.base + (3 * kPageSize), kPageSize, {.state = MemoryState::kCodeData}));
    ASSERT_TRUE(kernel_.memory().Set(biwa::rt::kStackRegion.base, kPageSize, {.state = MemoryState::kStack}));
    EXPECT_EQ(Value(InfoType::kUsedMemorySize), (6 * kPageSize) + 0x10'0000);
}

TEST_F(KernelTest, ChecksTheSubtypeThenTheHandleOfTheProcesssInfo) {
    using biwa::rt::kResultInvalidCombination;
    using biwa::rt::kResultInvalidHandle;
    const auto heap = static_cast<std::uint32_t>(InfoType::kHeapRegionAddress);
    EXPECT_EQ(Info(heap, kCurrentProcessHandle, 1).result, kResultInvalidCombination);
    EXPECT_EQ(Info(heap, 0, 1).result, kResultInvalidCombination);
    EXPECT_EQ(Info(heap, 0, 0).result, kResultInvalidHandle);
    EXPECT_EQ(Info(heap, 0xFFFF8000, 0).result, kResultInvalidHandle);  // the current thread
    EXPECT_EQ(Info(heap, 0, 0).value, 0U);
}

// DebuggerAttached and RandomEntropy take no handle; RandomEntropy has four values.
TEST_F(KernelTest, ReportsTheProcesssEntropyAndNoDebugger) {
    const auto debugger = static_cast<std::uint32_t>(InfoType::kDebuggerAttached);
    EXPECT_EQ(Info(debugger, 0, 0).result, biwa::rt::kResultSuccess);
    EXPECT_EQ(Info(debugger, 0, 0).value, 0U);
    EXPECT_EQ(Info(debugger, kCurrentProcessHandle, 0).result, biwa::rt::kResultInvalidHandle);
    EXPECT_EQ(Info(debugger, 0, 1).result, biwa::rt::kResultInvalidCombination);
    const auto entropy = static_cast<std::uint32_t>(InfoType::kRandomEntropy);
    for (std::uint64_t i = 0; i < 4; ++i) {
        EXPECT_EQ(Info(entropy, 0, i).result, biwa::rt::kResultSuccess);
        EXPECT_EQ(Info(entropy, 0, i).value, (i + 1) * 11);
    }
    EXPECT_EQ(Info(entropy, 0, 4).result, biwa::rt::kResultInvalidCombination);
    EXPECT_EQ(Info(entropy, kCurrentProcessHandle, 0).result, biwa::rt::kResultInvalidHandle);
}

TEST_F(KernelTest, AnswersOtherInfoTypesAsInvalid) {
    for (const std::uint64_t type : {29U, 35U, 39U, 256U, 65000U}) {  // 256: not CoreMask
        EXPECT_EQ(Info(type, kCurrentProcessHandle, 0).result, biwa::rt::kResultInvalidEnumValue) << type;
    }
}

TEST_F(KernelTest, StopsForInfoItDoesNotReportYet) {
    for (const InfoType type : {InfoType::kResourceLimit, InfoType::kSystemResourceSizeUsed, InfoType::kThreadTickCount,
                                InfoType::kFreeThreadCount}) {
        try {
            (void)Info(static_cast<std::uint32_t>(type), kCurrentProcessHandle, 0);
            ADD_FAILURE() << static_cast<std::uint32_t>(type);
        } catch (const GuestStop& stop) {
            EXPECT_EQ(stop.kind, GuestStop::Kind::kInfo);
            EXPECT_EQ(stop.detail, static_cast<std::uint32_t>(type));
        }
    }
}

// As Horizon's KProcess::Run: the process-local region and the main thread's share a thread-local
// page; the stack lies between guard pages; the thread's handle is the table's first, in x1 and in
// its thread-local region.
TEST_F(KernelTest, StartsTheMainThreadAsHorizonDoes) {
    BiwaCpu c{};
    c.x[5] = 7;
    const biwa::Result<std::shared_ptr<biwa::rt::Thread>> thread = kernel_.StartMainThread(0x10'0000'1234, c);
    ASSERT_TRUE(thread) << thread.error();
    EXPECT_EQ(c.pc, 0x10'0000'1234U);
    EXPECT_EQ(c.x[0], 0U);
    EXPECT_EQ(c.x[1], 0x83FFU);
    EXPECT_EQ(c.x[5], 0U);
    EXPECT_EQ(kernel_.handles().Get<biwa::rt::Thread>(0x83FF), *thread);

    const std::uint64_t page = c.tpidrro_el0 - 0x200;
    EXPECT_EQ(Value(InfoType::kUserExceptionContextAddress), page);
    EXPECT_TRUE(biwa::rt::kKernelRegion.Contains(page, kPageSize));
    const MemoryProperties local{.state = MemoryState::kThreadLocal, .permission = kHeap.permission};
    EXPECT_EQ(kernel_.memory().Query(page), (biwa::rt::MemoryInfo{page, kPageSize, local}));
    EXPECT_EQ(sem_read(c.tpidrro_el0 + 0x110, 4), 0x83FFU);
    EXPECT_EQ(sem_read(c.tpidrro_el0, 8), 0U);

    EXPECT_EQ(c.sp % 16, 0U);
    const MemoryProperties stack{.state = MemoryState::kStack, .permission = kHeap.permission};
    const biwa::rt::MemoryInfo block = kernel_.memory().Query(c.sp - 8);
    EXPECT_EQ(block, (biwa::rt::MemoryInfo{c.sp - 0x10'0000, 0x10'0000, stack}));
    EXPECT_TRUE(biwa::rt::kStackRegion.Contains(block.base, block.size));
    EXPECT_EQ(kernel_.memory().Query(block.base - 1).properties.state, MemoryState::kFree);
    EXPECT_EQ(kernel_.memory().Query(c.sp).properties.state, MemoryState::kFree);
    sem_write(c.sp - 8, 8, 42);
    sem_write(block.base, 8, 43);
    EXPECT_EQ(sem_read(c.sp - 8, 8), 42U);
    EXPECT_EQ(Value(InfoType::kUsedMemorySize), (2 * kPageSize) + 0x10'0000);  // the heap's and the stack's
}

// A thread created on the heap's pages: its entry stores its argument after its handle in its
// thread-local region and ends with svcExitThread.
TEST_F(KernelTest, CreatesAndStartsThreads) {
    const std::uint64_t entry = kHeapRegion.base + 0x800;
    sem_write(entry, 4, 0xD53BD061);      // mrs x1, tpidrro_el0
    sem_write(entry + 4, 4, 0xF9008C20);  // str x0, [x1, #0x118]
    sem_write(entry + 8, 4, 0xD4000141);  // svc #0xA
    biwa::rt::InstallKernel(&kernel_);
    BiwaCpu c{};
    const auto create = [&](std::int32_t priority, std::int32_t core) {
        c.x[1] = entry;
        c.x[2] = 0x1234;
        c.x[3] = kHeapRegion.base + 0x1000;
        c.x[4] = static_cast<std::uint32_t>(priority);
        c.x[5] = static_cast<std::uint32_t>(core);
        rt_svc(&c, 0x08);
        return c.x[0];
    };
    EXPECT_EQ(create(2, 0), biwa::rt::kResultInvalidPriority);  // outside the process's priorities
    EXPECT_EQ(create(64, 0), biwa::rt::kResultInvalidPriority);
    EXPECT_EQ(create(44, 3), biwa::rt::kResultInvalidCoreId);  // outside its cores
    EXPECT_EQ(create(44, -2), biwa::rt::kResultSuccess);
    const auto handle = static_cast<std::uint32_t>(c.x[1]);
    const std::shared_ptr<biwa::rt::Thread> thread = kernel_.handles().Get<biwa::rt::Thread>(handle);
    ASSERT_NE(thread, nullptr);
    EXPECT_EQ(sem_read(thread->thread_local_region + 0x110, 4), handle);
    EXPECT_EQ(thread->ideal_core, 0);
    EXPECT_EQ(thread->affinity_mask, 1U);

    c.x[0] = handle;
    rt_svc(&c, 0x09);
    EXPECT_EQ(c.x[0], biwa::rt::kResultSuccess);
    c.x[0] = handle;
    rt_svc(&c, 0x09);
    EXPECT_EQ(c.x[0], biwa::rt::kResultInvalidState);
    c.x[0] = 0x1234;
    rt_svc(&c, 0x09);
    EXPECT_EQ(c.x[0], biwa::rt::kResultInvalidHandle);
    kernel_.WaitForThreads();
    EXPECT_EQ(sem_read(thread->thread_local_region + 0x118, 8), 0x1234U);
    EXPECT_EQ(thread->state, biwa::rt::Thread::State::kExited);
    biwa::rt::InstallKernel(nullptr);
}

// Where --stats' waits went: a thread's until another had slept, woken and signalled, and one until
// its time.
TEST_F(KernelTest, TellsWhereAWaitWent) {
    constexpr std::uint64_t kSleep = 100'000'000;  // ns
    const std::uint64_t entry = kHeapRegion.base + 0x800;
    const std::array<std::uint32_t, 7> code = {0xAA0003F3,   // mov x19, x0: the event
                                               0xD29C2000,   // movz x0, #0xE100
                                               0xF2A0BEA0,   // movk x0, #0x5F5, lsl #16: 100 ms
                                               0xD4000161,   // svc #0xB: SleepThread
                                               0xAA1303E0,   // mov x0, x19
                                               0xD4000221,   // svc #0x11: SignalEvent
                                               0xD4000141};  // svc #0xA: ExitThread
    for (std::size_t i = 0; i < code.size(); ++i) {
        sem_write(entry + (4 * i), 4, code.at(i));
    }
    biwa::rt::CallTimes& times = biwa::rt::CallTimes::Get();
    times.Start();
    biwa::rt::InstallKernel(&kernel_);
    BiwaCpu c{};
    ASSERT_TRUE(kernel_.StartMainThread(entry, c));
    rt_svc(&c, 0x45);  // CreateEvent
    const std::uint64_t event = c.x[1];
    const std::uint64_t readable = c.x[2];
    c.x[1] = entry;
    c.x[2] = event;
    c.x[3] = kHeapRegion.base + 0x1000;
    c.x[4] = 44;
    c.x[5] = 0;
    rt_svc(&c, 0x08);
    const std::uint64_t handle = c.x[1];
    const std::shared_ptr<biwa::rt::Thread> thread =
        kernel_.handles().Get<biwa::rt::Thread>(static_cast<std::uint32_t>(handle));
    ASSERT_NE(thread, nullptr);
    c.x[0] = handle;
    rt_svc(&c, 0x09);
    const std::uint64_t handles = kHeapRegion.base;
    const auto wait = [&](std::int64_t timeout) {
        sem_write(handles, 4, readable);
        c.x[1] = handles;
        c.x[2] = 1;
        c.x[3] = static_cast<std::uint64_t>(timeout);
        rt_svc(&c, 0x18);
        return c.x[0];
    };
    times.Take();
    EXPECT_EQ(wait(-1), biwa::rt::kResultSuccess);
    kernel_.WaitForThreads();
    biwa::rt::CallTimes::Taken taken = times.Take();
    const auto call = [&](std::string_view name) {
        const auto found = std::ranges::find(taken.calls, name, &biwa::rt::CallTimes::Call::name);
        return found == taken.calls.end() ? biwa::rt::CallTimes::Call{} : *found;
    };
    const biwa::rt::CallTimes::Call waited = call("WaitSynchronization");
    EXPECT_EQ(waited.waited.signals, 1U);
    EXPECT_EQ(waited.waited.by, thread->id);
    EXPECT_GT(waited.waited.behind, 0U);  // it slept
    EXPECT_LE(waited.waited.behind + waited.waited.starting + waited.waited.working + waited.waited.woken, waited.ns);
    const biwa::rt::CallTimes::Call slept = call("SleepThread");
    EXPECT_EQ(slept.waited.timed, kSleep);
    EXPECT_EQ(slept.waited.times, 1U);
    ASSERT_EQ(taken.workers.size(), 1U);
    EXPECT_EQ(taken.workers.front().worker, thread->id);
    EXPECT_EQ(taken.workers.front().ns, waited.waited.working);

    c.x[0] = readable;
    rt_svc(&c, 0x12);  // ClearEvent
    EXPECT_EQ(wait(2'000'000), biwa::rt::kResultTimedOut);
    taken = times.Take();
    EXPECT_EQ(call("WaitSynchronization").waited.timed, 2'000'000U);
    EXPECT_EQ(call("WaitSynchronization").waited.times, 1U);
    EXPECT_EQ(call("WaitSynchronization").waited.signals, 0U);
    biwa::rt::InstallKernel(nullptr);
}

// A thread spins for the end of its waits only while some of the last were short.
TEST(ShortWaitsTest, FollowsTheLastWaits) {
    biwa::rt::ShortWaits waits;
    EXPECT_FALSE(waits.Likely());
    waits.Add(true);
    EXPECT_FALSE(waits.Likely());  // one is not many
    waits.Add(true);
    waits.Add(true);
    EXPECT_TRUE(waits.Likely());
    for (int i = 0; i < 16; ++i) {
        waits.Add(false);
    }
    EXPECT_FALSE(waits.Likely());
    for (int i = 0; i < 40; ++i) {
        waits.Add(i % 3 == 0);
    }
    EXPECT_TRUE(waits.Likely());  // one of three
}

// The writable handle (the event) is made first, then the readable one, as Horizon makes them.
TEST_F(KernelTest, CreatesEventsWithTheirWritableHandleFirst) {
    BiwaCpu c{};
    kernel_.SupervisorCall(c, 0x45);
    EXPECT_EQ(c.x[0], biwa::rt::kResultSuccess);
    EXPECT_EQ(c.x[1], 0x83FFU);
    EXPECT_EQ(c.x[2], 0x103FEU);
    const auto event = kernel_.handles().Get<biwa::rt::Event>(0x83FF);
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(kernel_.handles().Get<biwa::rt::ReadableEvent>(0x103FE), event->readable);
    c.x[0] = 0x83FF;
    kernel_.SupervisorCall(c, 0x11);
    EXPECT_TRUE(event->readable->IsSignaled());
}

TEST_F(KernelTest, StopsWhenTheGameEndsItsProcess) {
    BiwaCpu c{};
    try {
        kernel_.SupervisorCall(c, 0x07);
        ADD_FAILURE() << "no stop";
    } catch (const GuestStop& stop) {
        EXPECT_EQ(stop.kind, GuestStop::Kind::kExit);
    }
}

// Guest code's SVCs reach the installed kernel; SVCs it does not have stop the code.
// A notification returns with the registers as they were; any other break stops the code.
TEST_F(KernelTest, BreaksOnlyForMoreThanANotification) {
    BiwaCpu c{};
    c.x[0] = 0x8000'0003;  // PreLoadDll, a notification
    c.x[1] = 0x1234;
    kernel_.SupervisorCall(c, 0x26);
    EXPECT_EQ(c.x[0], 0x8000'0003U);
    EXPECT_EQ(c.x[1], 0x1234U);
    c.x[0] = 1;  // Assert
    c.pc = 0x10'0000'0104;
    try {
        kernel_.SupervisorCall(c, 0x26);
        ADD_FAILURE() << "no stop";
    } catch (const GuestStop& stop) {
        EXPECT_EQ(stop.kind, GuestStop::Kind::kBreak);
        EXPECT_EQ(stop.detail, 1U);
        EXPECT_EQ(stop.pc, 0x10'0000'0104U);
    }
}

// svcOutputDebugString succeeds, whatever the guest may read: a retail console logs nothing.
TEST_F(KernelTest, AcceptsDebugStrings) {
    sem_write(kHeapRegion.base, 4, 0x2169'6948);  // "Hi!!"
    for (const auto& [address, size] : {std::pair{kHeapRegion.base, 4}, {kHeapRegion.base, 0}, {0, 16}}) {
        BiwaCpu c{};
        c.x[0] = address;
        c.x[1] = static_cast<std::uint64_t>(size);
        kernel_.SupervisorCall(c, 0x27);
        EXPECT_EQ(c.x[0], biwa::rt::kResultSuccess) << address << ' ' << size;
    }
}

TEST_F(KernelTest, TakesTheGuestsSupervisorCalls) {
    biwa::rt::InstallKernel(&kernel_);
    BiwaCpu c{};
    c.x[1] = static_cast<std::uint32_t>(InfoType::kProgramId);
    c.x[2] = kCurrentProcessHandle;
    rt_svc(&c, 0x29);
    EXPECT_EQ(c.x[0], biwa::rt::kResultSuccess);
    EXPECT_EQ(c.x[1], 0x0100'0000'0000'1000U);
    c.pc = 0x10'0000'0104;
    try {
        rt_svc(&c, 0x7F);  // CallSecureMonitor, which no game is granted
        ADD_FAILURE() << "no stop";
    } catch (const GuestStop& stop) {
        EXPECT_EQ(stop.kind, GuestStop::Kind::kSupervisorCall);
        EXPECT_EQ(stop.detail, 0x7FU);
        EXPECT_EQ(stop.pc, 0x10'0000'0104U);
    }
    biwa::rt::InstallKernel(nullptr);
    try {
        rt_svc(&c, 0x29);
        ADD_FAILURE() << "no stop";
    } catch (const GuestStop& stop) {
        EXPECT_EQ(stop.kind, GuestStop::Kind::kSupervisorCall);
    }
}

}  // namespace
