// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// NVN's boundary (docs/notes/nvn-abi.md): adapters reading AAPCS64 arguments and writing results,
// slots by name, objects' headers, and what recording copies of the caller's memory. In the address
// space test program: NVN's functions read and write the process's guest window. The whole of it
// as a game calls it is tested end to end by guest.nvn (tests/guest/nvn_main.c).

#include "biwa/rt/nvn.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/lifted.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/dispatch.h"
#include "biwa/rt/kernel.h"
#include "nvn/adapter.h"
#include "nvn/functions.h"
#include "nvn/state.h"

#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

namespace {

namespace nvn = biwa::rt::nvn;
using biwa::platform::kPageSize;
using biwa::rt::GuestStop;
using biwa::rt::kHeapRegion;
using nvn::Adapter;
using nvn::Nvn;

constexpr std::uint64_t kPages = 4;
constexpr std::uint64_t kStack = kHeapRegion.base + 0x3000;  // a call's stack arguments
constexpr std::uint64_t kRet = 0x1234'5678;

biwa::rt::ProcessInfo Process() {
    return {.program_id = 0x0100'0000'0000'1000,
            .core_mask = 0b111,
            .priority_mask = 0xFFFF'FFFF'FFFF'FFF0,
            .memory_size = 0x1'0000'0000,
            .main_stack_size = 0x10'0000,
            .random_entropy = {11, 22, 33, 44},
            .is_application = true};
}

// A kernel with heap pages for NVN's objects, and NVN installed.
class NvnTest : public ::testing::Test {
   protected:
    void SetUp() override {
        constexpr biwa::rt::MemoryProperties kHeap{
            .state = biwa::rt::MemoryState::kNormal,
            .permission = biwa::rt::kPermissionRead | biwa::rt::kPermissionWrite};
        ASSERT_TRUE(
            biwa::rt::CommitGuest(kHeapRegion.base, kPages * kPageSize, biwa::platform::Protection::kReadWrite));
        ASSERT_TRUE(kernel_.memory().Set(kHeapRegion.base, kPages * kPageSize, kHeap, biwa::rt::Mapping::kMap));
        biwa::Result<std::unique_ptr<Nvn>> created = Nvn::Create(kernel_);
        ASSERT_TRUE(created) << created.error().message();
        nvn_ = std::move(*created);
        nvn::InstallNvn(nvn_.get());
    }
    void TearDown() override {
        nvn_.reset();  // uninstalls itself
        EXPECT_EQ(nvn::InstalledNvn(), nullptr);
        EXPECT_TRUE(biwa::rt::DecommitGuest(kHeapRegion.base, kPages * kPageSize));
        EXPECT_TRUE(biwa::rt::DecommitGuest(biwa::rt::kKernelRegion.base, 0x1'0000));  // the slots
    }

    // Calls the NVN function `name` with integer arguments in x0..., as its slot does; its x0.
    std::uint64_t Call(std::string_view name, std::initializer_list<std::uint64_t> arguments) {
        const auto functions = nvn::Functions();
        const auto found = std::ranges::find(functions, name, &nvn::Function::name);
        EXPECT_NE(found, functions.end()) << name;
        BiwaCpu c{};
        std::ranges::copy(arguments, std::begin(c.x));
        c.pc = nvn_->ProcAddress(name);
        c.x[30] = kRet;
        found->call(&c, kRet);
        return c.x[0];
    }
    // Calls it expecting a stop; the stop's subject.
    std::string Stops(std::string_view name, std::initializer_list<std::uint64_t> arguments) {
        try {
            Call(name, arguments);
        } catch (const GuestStop& stop) {
            EXPECT_EQ(stop.kind, GuestStop::Kind::kNvn);
            return stop.subject;
        }
        return "no stop";
    }

    // Guest memory for objects, from the heap's second page.
    static std::uint64_t At(std::uint64_t offset) { return kHeapRegion.base + kPageSize + offset; }
    std::uint64_t Device() {
        const std::uint64_t builder = At(0x800);
        Call("nvnDeviceBuilderSetDefaults", {builder});
        EXPECT_EQ(Call("nvnDeviceInitialize", {At(0), builder}), 1U);
        return At(0);
    }

    biwa::rt::Kernel kernel_{Process()};
    std::unique_ptr<Nvn> nvn_;
};

// ---- Adapters

struct Integers {
    std::uint64_t x0 = 0;
    std::int32_t w1 = 0;
    std::uint8_t b2 = 0;
    std::int64_t x3 = 0;
    std::uint64_t x4_x7 = 0;
    std::int32_t stack0 = 0;
    std::uint64_t stack1 = 0;
};
Integers g_integers;

std::uint64_t TakeIntegers(Nvn& /*nvn*/, std::uint64_t x0, std::int32_t w1, std::uint8_t b2, std::int64_t x3,
                           std::uint64_t x4, std::uint64_t x5, std::uint64_t x6, std::uint64_t x7, std::int32_t stack0,
                           std::uint64_t stack1) {
    g_integers = {x0, w1, b2, x3, x4 + x5 + x6 + x7, stack0, stack1};
    return 0xFEDC'BA98'7654'3210;
}

TEST_F(NvnTest, AdaptersReadIntegersFromRegistersThenTheStack) {
    BiwaCpu c{};
    c.x[0] = 0x1111'2222'3333'4444;
    c.x[1] = 0xDEAD'BEEF'FFFF'FFFE;  // w1: -2, the high half ignored
    c.x[2] = 0x1234'5601;            // a byte: 1
    c.x[3] = static_cast<std::uint64_t>(-5);
    c.x[4] = 1;
    c.x[5] = 2;
    c.x[6] = 3;
    c.x[7] = 4;
    c.sp = kStack;
    sem_write(kStack, 8, 0xAAAA'AAAA'FFFF'FFF9);  // an int in an 8-byte slot: -7
    sem_write(kStack + 8, 8, 0x0123'4567'89AB'CDEF);
    Adapter<&TakeIntegers>::Call(&c, kRet);
    EXPECT_EQ(g_integers.x0, 0x1111'2222'3333'4444U);
    EXPECT_EQ(g_integers.w1, -2);
    EXPECT_EQ(g_integers.b2, 1);
    EXPECT_EQ(g_integers.x3, -5);
    EXPECT_EQ(g_integers.x4_x7, 10U);
    EXPECT_EQ(g_integers.stack0, -7);
    EXPECT_EQ(g_integers.stack1, 0x0123'4567'89AB'CDEFU);
    EXPECT_EQ(c.x[0], 0xFEDC'BA98'7654'3210U);
}

struct Floats {
    float v0 = 0;
    std::uint64_t x0 = 0;
    double v1 = 0;
    float v7 = 0;
    float stack0 = 0;
    std::int32_t w1 = 0;
};
Floats g_floats;

double TakeFloats(Nvn& /*nvn*/, float v0, std::uint64_t x0, double v1, float v2, float v3, float v4, float v5, float v6,
                  float v7, float stack0, std::int32_t w1) {
    g_floats = {v0, x0, v1, v7, stack0, w1};
    return static_cast<double>(v2 + v3 + v4 + v5 + v6);
}

void SetFloat(BiwaCpu& c, unsigned index, float value) { std::memcpy(c.v[index], &value, sizeof value); }

TEST_F(NvnTest, AdaptersReadFloatsFromTheirOwnRegisters) {
    BiwaCpu c{};
    SetFloat(c, 0, 1.5F);
    c.x[0] = 0x1000;
    const double v1 = 2.25;
    std::memcpy(c.v[1], &v1, sizeof v1);
    for (unsigned i = 2; i < 7; ++i) {
        SetFloat(c, i, 1.0F);
    }
    SetFloat(c, 7, 7.5F);
    c.x[1] = 9;
    c.sp = kStack;
    const float stack0 = -3.0F;
    std::uint32_t bits = 0;
    std::memcpy(&bits, &stack0, sizeof bits);
    sem_write(kStack, 8, 0xBBBB'BBBB'0000'0000 | bits);  // a float in the low half of its slot
    std::memset(c.v[0] + 8, 0xCC, 8);                    // a result clears the rest of v0
    Adapter<&TakeFloats>::Call(&c, kRet);
    EXPECT_EQ(g_floats.v0, 1.5F);
    EXPECT_EQ(g_floats.x0, 0x1000U);
    EXPECT_EQ(g_floats.v1, 2.25);
    EXPECT_EQ(g_floats.v7, 7.5F);
    EXPECT_EQ(g_floats.stack0, -3.0F);
    EXPECT_EQ(g_floats.w1, 9);
    double result = 0;
    std::memcpy(&result, c.v[0], sizeof result);
    EXPECT_EQ(result, 5.0);
    const std::array<std::uint8_t, 8> zero{};
    EXPECT_EQ(std::memcmp(c.v[0] + 8, zero.data(), zero.size()), 0);
}

std::int32_t MinusOne(Nvn& /*nvn*/) { return -1; }
float Half(Nvn& /*nvn*/, float value) { return value / 2; }

TEST_F(NvnTest, AdaptersZeroExtendNarrowResults) {
    BiwaCpu c{};
    c.x[0] = 0xFFFF'FFFF'FFFF'FFFF;
    Adapter<&MinusOne>::Call(&c, kRet);
    EXPECT_EQ(c.x[0], 0xFFFF'FFFFU);  // w0, as AAPCS64 leaves the rest unspecified and Biwa zeroes it

    SetFloat(c, 0, 3.0F);
    std::memset(c.v[0] + 4, 0xCC, 12);
    Adapter<&Half>::Call(&c, kRet);
    float half = 0;
    std::memcpy(&half, c.v[0], sizeof half);
    EXPECT_EQ(half, 1.5F);
    const std::array<std::uint8_t, 12> zero{};
    EXPECT_EQ(std::memcmp(c.v[0] + 4, zero.data(), zero.size()), 0);
}

#if defined(__x86_64__)
unsigned g_csr = 0;
double g_third = 0;
void RecordCsr(Nvn& /*nvn*/) {
    g_csr = _mm_getcsr();
    volatile double one = 1;
    g_third = one / 3;  // inexact on the host
}

// NVN's functions run in the host's default FP environment, not the guest's (here, rounding upwards
// with flush-to-zero, as lifted code leaves MXCSR), and the flags they raise stay out of FPSR.
TEST_F(NvnTest, AdaptersRunInTheHostsFpEnvironment) {
    const unsigned host = _mm_getcsr();
    const unsigned guest = 0x1F80U | 0x4000U | 0x8000U;
    BiwaCpu c{};
    c.fpcr = (1U << 22) | (1U << 24);
    _mm_setcsr(guest);
    Adapter<&RecordCsr>::Call(&c, kRet);
    const unsigned after = _mm_getcsr();
    _mm_setcsr(host);
    EXPECT_EQ(g_csr, 0x1F80U);
    EXPECT_EQ(g_third, 1.0 / 3);  // rounded to nearest, not upwards
    EXPECT_EQ(after, guest);
    EXPECT_EQ(c.fpsr, 0U);
}
#endif

// ---- Slots

TEST_F(NvnTest, GivesEachNameOneSlot) {
    const std::uint64_t first = nvn_->ProcAddress(nvn::Functions().front().name);
    EXPECT_EQ(first % 4, 0U);
    EXPECT_EQ(nvn_->ProcAddress(nvn::Functions()[1].name), first + 4);  // implemented names come first
    EXPECT_EQ(nvn_->ProcAddress(nvn::Functions().front().name), first);
    EXPECT_EQ(nvn_->NameAt(first + 4), nvn::Functions()[1].name);

    const std::uint64_t unknown = nvn_->ProcAddress("nvnNoSuchFunction");
    EXPECT_EQ(unknown, first + (4 * nvn::Functions().size()));
    EXPECT_EQ(nvn_->ProcAddress("nvnNoSuchFunction"), unknown);
    EXPECT_EQ(nvn_->NameAt(unknown), "nvnNoSuchFunction");
    EXPECT_EQ(nvn_->NameAt(unknown + 4), "");
    EXPECT_EQ(nvn_->NameAt(first - 4), "");

    // The slot page holds RETs, read-only.
    EXPECT_EQ(sem_read(unknown, 4), 0xD65F'03C0U);
    EXPECT_EQ(kernel_.memory().Query(first).properties.permission,
              biwa::rt::kPermissionRead | biwa::rt::kPermissionExecute);
    EXPECT_EQ(kernel_.memory().Query(first).properties.state, biwa::rt::MemoryState::kStatic);

    // Dispatch finds each slot's function, until NVN is gone.
    EXPECT_EQ(biwa::rt::Lookup(first), nvn::Functions().front().call);
    EXPECT_EQ(biwa::rt::Lookup(first + 4), nvn::Functions()[1].call);
    EXPECT_NE(biwa::rt::Lookup(unknown), nullptr);
    EXPECT_EQ(biwa::rt::Lookup(unknown + 4), nullptr);  // no name yet
    EXPECT_EQ(biwa::rt::Lookup(first + 2), nullptr);

    // Every slot taken: no address.
    for (std::size_t i = nvn::Functions().size() + 1; i < Nvn::kSlots; ++i) {
        EXPECT_NE(nvn_->ProcAddress("nvnMissing" + std::to_string(i)), 0U);
    }
    EXPECT_EQ(nvn_->ProcAddress("nvnOneTooMany"), 0U);
    EXPECT_EQ(nvn_->ProcAddress("nvnNoSuchFunction"), unknown);
}

TEST_F(NvnTest, StopsAtANameItDoesNotImplement) {
    const std::uint64_t slot = nvn_->ProcAddress("nvnNoSuchFunction");
    BiwaCpu c{};
    c.pc = slot;
    sem_write(At(0), 8, 0x0043'4241);
    c.x[0] = At(0);  // "ABC", which the bootstrap loader reads
    biwa_nvn_bootstrap_loader(&c, kRet);
    EXPECT_EQ(c.x[0], nvn_->ProcAddress("ABC"));
    BiwaLifted* const function = biwa::rt::Lookup(slot);
    ASSERT_NE(function, nullptr);
    try {
        c.pc = slot;
        function(&c, kRet);
        ADD_FAILURE() << "no stop";
    } catch (const GuestStop& stop) {
        EXPECT_EQ(stop.kind, GuestStop::Kind::kNvn);
        EXPECT_EQ(stop.pc, kRet);
        EXPECT_EQ(stop.subject, "[nvn] nvnNoSuchFunction is not implemented");
    }
}

// ---- Objects

TEST_F(NvnTest, MarksInitializedObjectsWithTheirKind) {
    const std::uint64_t device = Device();
    EXPECT_EQ(sem_read(device, 4), nvn::HeaderWord(nvn::Kind::kDevice));
    EXPECT_EQ(sem_read(device + 4, 4), 1U);
    EXPECT_EQ(nvn_->state().devices.live(), 1U);

    // A device where a queue belongs (with a queue of the same index), a queue never initialised,
    // a null device.
    const std::uint64_t builder = At(0x800);
    Call("nvnQueueBuilderSetDevice", {builder, device});
    Call("nvnQueueBuilderSetDefaults", {builder});
    ASSERT_EQ(Call("nvnQueueInitialize", {At(0x40), builder}), 1U);
    EXPECT_EQ(sem_read(At(0x40) + 4, 4), 1U);
    EXPECT_EQ(Stops("nvnQueueFinalize", {device}),
              std::format("[nvn] nvnQueueFinalize: {:#x} is not an initialized NVNqueue", device));
    EXPECT_EQ(Stops("nvnQueueFinalize", {At(0x100)}),
              std::format("[nvn] nvnQueueFinalize: {:#x} is not an initialized NVNqueue", At(0x100)));
    EXPECT_EQ(Stops("nvnSyncInitialize", {At(0x100), 0}),
              "[nvn] nvnSyncInitialize: 0x0 is not an initialized NVNdevice");

    // Finalized, the header is gone and the index free again.
    Call("nvnDeviceFinalize", {device});
    EXPECT_EQ(sem_read(device, 8), 0U);
    EXPECT_EQ(nvn_->state().devices.live(), 0U);
    EXPECT_EQ(Stops("nvnDeviceFinalize", {device}),
              std::format("[nvn] nvnDeviceFinalize: {:#x} is not an initialized NVNdevice", device));
    Device();
    EXPECT_EQ(sem_read(device + 4, 4), 1U);
}

TEST_F(NvnTest, StopsAtWhatItDoesNotKnowYet) {
    const std::uint64_t device = Device();
    EXPECT_EQ(Stops("nvnDeviceGetInteger", {device, 999, At(0x100)}),
              "[nvn] nvnDeviceGetInteger: device info 999 is not known yet");
    const std::uint64_t builder = At(0x800);
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetFormat", {builder, 38});
    EXPECT_EQ(Stops("nvnTextureBuilderGetStorageSize", {builder}),
              "[nvn] nvnTextureBuilderGetStorageSize: texture format 38 is not known yet");
    Call("nvnMemoryPoolBuilderSetDevice", {builder, device});
    Call("nvnMemoryPoolBuilderSetDefaults", {builder});
    Call("nvnMemoryPoolBuilderSetStorage", {builder, kHeapRegion.base + 0x10, kPageSize});
    EXPECT_EQ(Stops("nvnMemoryPoolInitialize", {At(0x200), builder}),
              std::format("[nvn] nvnMemoryPoolInitialize: storage of 0x1000 bytes at {:#x}, which is not whole 4 KiB "
                          "pages",
                          kHeapRegion.base + 0x10));

    // Ranges of a pool: inside it, then past its end.
    Call("nvnMemoryPoolBuilderSetStorage", {builder, kHeapRegion.base, kPageSize});
    ASSERT_EQ(Call("nvnMemoryPoolInitialize", {At(0x200), builder}), 1U);
    const std::uint64_t buffer_builder = At(0x900);
    Call("nvnBufferBuilderSetDevice", {buffer_builder, device});
    Call("nvnBufferBuilderSetDefaults", {buffer_builder});
    Call("nvnBufferBuilderSetStorage", {buffer_builder, At(0x200), 0xF00, 0x100});
    EXPECT_EQ(Call("nvnBufferInitialize", {At(0x400), buffer_builder}), 1U);
    Call("nvnBufferBuilderSetStorage", {buffer_builder, At(0x200), 0xF00, 0x101});
    EXPECT_EQ(Stops("nvnBufferInitialize", {At(0x440), buffer_builder}),
              "[nvn] nvnBufferInitialize: 0x101 bytes at 0xf00 of a memory pool of 0x1000 bytes");
    Call("nvnBufferBuilderSetStorage", {buffer_builder, At(0x200), 0x1001, 0});
    EXPECT_EQ(Stops("nvnBufferInitialize", {At(0x440), buffer_builder}),
              "[nvn] nvnBufferInitialize: 0x0 bytes at 0x1001 of a memory pool of 0x1000 bytes");
}

// ---- Recording

TEST_F(NvnTest, RecordingCopiesWhatTheCallerGives) {
    const std::uint64_t device = Device();
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});

    const std::uint64_t targets = At(0x200);
    sem_write(targets, 8, 0x1'1000);
    sem_write(targets + 8, 8, 0x1'2000);
    Call("nvnCommandBufferSetRenderTargets", {commands, 2, targets, 0, 0x1'3000, 0});
    const std::uint64_t color = At(0x300);
    const std::array<float, 4> rgba = {0.25F, 0.5F, 0.75F, 1.0F};
    std::memcpy(sem_host(color), rgba.data(), sizeof rgba);
    Call("nvnCommandBufferClearColor", {commands, 1, color, 0xF});
    const std::uint64_t data = At(0x400);
    for (std::uint64_t i = 0; i < 6; ++i) {
        sem_write(data + i, 1, 0x10 + i);
    }
    Call("nvnCommandBufferUpdateUniformBuffer", {commands, 0x5'0000, 0x100, 0x20, 6, data});
    const std::uint64_t handles = At(0x500);
    sem_write(handles, 8, 7);
    sem_write(handles + 8, 8, 9);
    Call("nvnCommandBufferCallCommands", {commands, 2, handles});

    // The caller's memory changes after each call: the list keeps what it was.
    std::memset(sem_host(targets), 0, 0x400);
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});

    const nvn::CommandList& list = nvn_->state().lists.at(handle);
    ASSERT_EQ(list.size(), 4U);
    const auto& set = std::get<nvn::SetRenderTargets>(list[0]);
    EXPECT_EQ(set.colors, (std::vector<std::uint64_t>{0x1'1000, 0x1'2000}));
    EXPECT_EQ(set.depth, 0x1'3000U);
    const auto& clear = std::get<nvn::ClearColor>(list[1]);
    EXPECT_EQ(clear.index, 1U);
    EXPECT_EQ(clear.color, rgba);
    EXPECT_EQ(clear.mask, 0xFU);
    const auto& update = std::get<nvn::UpdateUniformBuffer>(list[2]);
    EXPECT_EQ(update.buffer, 0x5'0000U);
    EXPECT_EQ(update.size, 0x100U);
    EXPECT_EQ(update.offset, 0x20U);
    const std::vector<std::byte> expected = {std::byte{0x10}, std::byte{0x11}, std::byte{0x12},
                                             std::byte{0x13}, std::byte{0x14}, std::byte{0x15}};
    EXPECT_EQ(update.data, expected);
    EXPECT_EQ(std::get<nvn::CallCommands>(list[3]).handles, (std::vector<std::uint64_t>{7, 9}));

    // Each recording a list of its own, freed with its command buffer.
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t second = Call("nvnCommandBufferEndRecording", {commands});
    EXPECT_NE(second, handle);
    EXPECT_TRUE(nvn_->state().lists.at(second).empty());
    EXPECT_EQ(nvn_->state().lists.at(handle).size(), 4U);
    EXPECT_EQ(Stops("nvnCommandBufferEndRecording", {commands}),
              "[nvn] nvnCommandBufferEndRecording: the command buffer is not recording");
    EXPECT_EQ(Stops("nvnCommandBufferClearColor", {commands, 0, color, 0xF}),
              "[nvn] nvnCommandBufferClearColor: the command buffer is not recording");
    Call("nvnCommandBufferBeginRecording", {commands});
    EXPECT_EQ(Stops("nvnCommandBufferBeginRecording", {commands}),
              "[nvn] nvnCommandBufferBeginRecording: the command buffer is recording already");
    Call("nvnCommandBufferFinalize", {commands});
    EXPECT_TRUE(nvn_->state().lists.empty());
}

TEST_F(NvnTest, LeavesDispatchWithItsSlotsWhenGone) {
    const std::uint64_t first = nvn_->ProcAddress(nvn::Functions().front().name);
    EXPECT_NE(biwa::rt::Lookup(first), nullptr);
    nvn_.reset();
    EXPECT_EQ(biwa::rt::Lookup(first), nullptr);
}

}  // namespace
