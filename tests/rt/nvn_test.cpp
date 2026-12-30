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
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/lifted.h"
#include "biwa/gpu/block_linear.h"
#include "biwa/gpu/commands.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/dispatch.h"
#include "biwa/rt/kernel.h"
#include "biwa/rt/movie.h"
#include "nvn/adapter.h"
#include "nvn/functions.h"
#include "nvn/gpu_passes.h"
#include "nvn/live_text.h"
#include "nvn/slow_frame.h"
#include "nvn/state.h"
#include "shader/maxwell.h"

#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

namespace {

namespace nvn = biwa::rt::nvn;
namespace maxwell = biwa::test::maxwell;
using biwa::platform::kPageSize;
using biwa::rt::GuestStop;
using biwa::rt::kHeapRegion;
using nvn::Adapter;
using nvn::Nvn;

constexpr std::uint64_t kPages = 8;
constexpr std::uint64_t kPoolStorage = kHeapRegion.base + 0x4000;  // the heap's last 4 pages
constexpr std::uint64_t kPoolSize = 0x4000;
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
// The one command of a kind that a list has.
template <class T>
const T& Only(const std::vector<biwa::gpu::Command>& list) {
    const auto is = [](const biwa::gpu::Command& command) { return std::holds_alternative<T>(command); };
    EXPECT_EQ(std::ranges::count_if(list, is), 1);
    return std::get<T>(*std::ranges::find_if(list, is));
}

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
        return Run(name, arguments, {}).x[0];
    }
    // ... and float arguments in v0...; its v0's float.
    float CallFloats(std::string_view name, std::initializer_list<std::uint64_t> arguments,
                     std::initializer_list<float> floats) {
        const BiwaCpu c = Run(name, arguments, floats);
        float result = 0;
        std::memcpy(&result, c.v[0], sizeof result);
        return result;
    }
    BiwaCpu Run(std::string_view name, std::initializer_list<std::uint64_t> arguments,
                std::initializer_list<float> floats) {
        const auto functions = nvn::Functions();
        const auto found = std::ranges::find(functions, name, &nvn::Function::name);
        EXPECT_NE(found, functions.end()) << name;
        BiwaCpu c{};
        std::ranges::copy(arguments, std::begin(c.x));
        unsigned index = 0;
        for (const float value : floats) {
            std::memcpy(c.v[index++], &value, sizeof value);
        }
        c.pc = nvn_->ProcAddress(name);
        c.x[30] = kRet;
        found->call(&c, kRet);
        return c;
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

    // A memory pool of the heap's last pages.
    std::uint64_t MemoryPool(std::uint64_t device) {
        const std::uint64_t builder = At(0x800);
        Call("nvnMemoryPoolBuilderSetDevice", {builder, device});
        Call("nvnMemoryPoolBuilderSetDefaults", {builder});
        Call("nvnMemoryPoolBuilderSetStorage", {builder, kPoolStorage, kPoolSize});
        EXPECT_EQ(Call("nvnMemoryPoolInitialize", {At(0x600), builder}), 1U);
        return At(0x600);
    }
    // A 16 x 8 RGBA8 texture at `object`, its storage at `offset` in `pool`.
    std::uint64_t Texture(std::uint64_t device, std::uint64_t pool, std::uint64_t object, std::uint64_t offset,
                          std::uint64_t format = 37) {  // RGBA8
        const std::uint64_t builder = At(0x880);
        Call("nvnTextureBuilderSetDevice", {builder, device});
        Call("nvnTextureBuilderSetDefaults", {builder});
        Call("nvnTextureBuilderSetFormat", {builder, format});
        Call("nvnTextureBuilderSetSize2D", {builder, 16, 8});
        Call("nvnTextureBuilderSetStorage", {builder, pool, offset});
        EXPECT_EQ(Call("nvnTextureInitialize", {object, builder}), 1U);
        return object;
    }
    std::shared_ptr<biwa::gpu::Texture> GpuTexture(std::uint64_t texture) const {
        return nvn_->state().Get<nvn::Texture>(nvn::Kind::kTexture, texture, "test").gpu;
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

// The SDK's layer crop is what presentations show of the window's textures.
TEST_F(NvnTest, KeepsTheLayersCrop) {
    BiwaCpu c{};
    c.x[3] = 1280;
    c.x[4] = 720;
    biwa_vi_set_layer_crop(&c, kRet);
    const std::optional<biwa::gpu::Rect>& crop = nvn_->state().crop;
    EXPECT_EQ(crop.value_or(biwa::gpu::Rect{.x = 1}).x, 0U);
    EXPECT_EQ(crop.value_or(biwa::gpu::Rect{}).width, 1280U);
    EXPECT_EQ(crop.value_or(biwa::gpu::Rect{}).height, 720U);
    c.x[4] = 0;
    biwa_vi_set_layer_crop(&c, kRet);
    EXPECT_FALSE(crop);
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

TEST_F(NvnTest, AnswersTheConsolesCapabilities) {
    const std::uint64_t device = Device();
    const auto info = [&](std::uint64_t which) {
        sem_write(At(0x100), 4, 0xFFFF'FFFF);
        Call("nvnDeviceGetInteger", {device, which, At(0x100)});
        return sem_read(At(0x100), 4);
    };
    EXPECT_EQ(info(40), 1U);  // SUPPORTS_MIN_MAX_FILTERING
    EXPECT_EQ(info(42), 1U);  // SUPPORTS_ASTC_FORMATS
    EXPECT_EQ(info(87), 1U);  // SUPPORTS_FRAGMENT_SHADER_INTERLOCK
    EXPECT_EQ(info(90), 0U);  // SUPPORTS_DEBUG_LAYER
    // The pools' limits follow from a texture handle's layout: a 20-bit texture ID, a 12-bit sampler ID.
    EXPECT_EQ(info(36), 0x100000U);  // MAX_TEXTURE_POOL_SIZE
    EXPECT_EQ(info(37), 0x1000U);    // MAX_SAMPLER_POOL_SIZE
    EXPECT_EQ(info(26), 0x20000U);   // SHADER_SCRATCH_MEMORY_GRANULARITY
    EXPECT_EQ(info(43), 0x40000U);   // L2_SIZE
    EXPECT_EQ(info(95), 32U);        // SEPARATE_SAMPLER_BINDINGS_PER_STAGE
    EXPECT_EQ(Stops("nvnDeviceGetInteger", {device, 96, At(0x100)}),
              "[nvn] nvnDeviceGetInteger: device info 96 is not known yet");
}

TEST_F(NvnTest, KeepsTheDevicesDepthMode) {
    const std::uint64_t device = Device();
    EXPECT_EQ(Call("nvnDeviceGetDepthMode", {device}), 0U);  // NEAR_IS_MINUS_W
    Call("nvnDeviceSetDepthMode", {device, 1});              // NEAR_IS_ZERO
    EXPECT_EQ(Call("nvnDeviceGetDepthMode", {device}), 1U);
    EXPECT_EQ(Stops("nvnDeviceSetDepthMode", {device, 2}),
              "[nvn] nvnDeviceSetDepthMode: depth mode 2 is not one NVN has");
}

TEST_F(NvnTest, KeepsTheDevicesLowerLeftWindowOrigin) {
    const std::uint64_t device = Device();
    EXPECT_EQ(Call("nvnDeviceGetWindowOriginMode", {device}), 0U);  // LOWER_LEFT
    Call("nvnDeviceSetWindowOriginMode", {device, 0});
    EXPECT_EQ(Call("nvnDeviceGetWindowOriginMode", {device}), 0U);
    EXPECT_EQ(Stops("nvnDeviceSetWindowOriginMode", {device, 1}),
              "[nvn] nvnDeviceSetWindowOriginMode: the upper-left window origin, which is not drawn yet");
    EXPECT_EQ(Stops("nvnDeviceSetWindowOriginMode", {device, 2}),
              "[nvn] nvnDeviceSetWindowOriginMode: window origin mode 2 is not one NVN has");
}

TEST_F(NvnTest, KeepsAQueueBuildersMemorySettingsAndDefaultsClearThem) {
    const std::uint64_t device = Device();
    const std::uint64_t builder = At(0x800);
    Call("nvnQueueBuilderSetDevice", {builder, device});
    Call("nvnQueueBuilderSetDefaults", {builder});
    Call("nvnQueueBuilderSetFlags", {builder, 1});
    Call("nvnQueueBuilderSetCommandMemorySize", {builder, 0x10000});
    Call("nvnQueueBuilderSetComputeMemorySize", {builder, 0});
    Call("nvnQueueBuilderSetControlMemorySize", {builder, 0x4000});
    Call("nvnQueueBuilderSetQueueMemory", {builder, At(0x2000), 0x14000});
    Call("nvnQueueBuilderSetCommandFlushThreshold", {builder, 0x8000});
    EXPECT_EQ(sem_read(builder + 0x8, 4), 1U);
    EXPECT_EQ(sem_read(builder + 0x10, 8), 0x10000U);
    EXPECT_EQ(sem_read(builder + 0x20, 8), 0x4000U);
    EXPECT_EQ(sem_read(builder + 0x28, 8), At(0x2000));
    EXPECT_EQ(sem_read(builder + 0x30, 8), 0x14000U);
    EXPECT_EQ(sem_read(builder + 0x38, 8), 0x8000U);
    ASSERT_EQ(Call("nvnQueueInitialize", {At(0x40), builder}), 1U);
    Call("nvnQueueFinalize", {At(0x40)});
    Call("nvnQueueBuilderSetDefaults", {builder});  // the device stays, the settings go
    EXPECT_EQ(sem_read(builder, 8), device);
    EXPECT_EQ(sem_read(builder + 0x10, 8), 0U);
    EXPECT_EQ(sem_read(builder + 0x38, 8), 0U);
}

TEST_F(NvnTest, TakesDebugLabelsOnlyForObjectsOfTheirKind) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    Call("nvnMemoryPoolSetDebugLabel", {pool, At(0x100)});
    Call("nvnDeviceSetDebugLabel", {device, At(0x100)});
    EXPECT_EQ(Stops("nvnBufferSetDebugLabel", {pool, At(0x100)}),
              std::format("[nvn] nvnBufferSetDebugLabel: {:#x} is not an initialized NVNbuffer", pool));
    EXPECT_EQ(Stops("nvnMemoryPoolSetDebugLabel", {device, At(0x100)}),
              std::format("[nvn] nvnMemoryPoolSetDebugLabel: {:#x} is not an initialized NVNmemoryPool", device));
}

TEST_F(NvnTest, SizesATextureOneDimensionAtATime) {
    const std::uint64_t builder = At(0x800);
    const auto storage = [&] { return Call("nvnTextureBuilderGetStorageSize", {builder}); };
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetFormat", {builder, 37});  // RGBA8
    Call("nvnTextureBuilderSetWidth", {builder, 64});
    Call("nvnTextureBuilderSetHeight", {builder, 32});
    EXPECT_EQ(storage(), 64U * 32 * 4);
    Call("nvnTextureBuilderSetDepth", {builder, 2});
    EXPECT_EQ(storage(), 64U * 32 * 4 * 2);
    Call("nvnTextureBuilderSetSize2D", {builder, 16, 16});  // depth 1 again
    EXPECT_EQ(storage(), 16U * 16 * 4);
    Call("nvnTextureBuilderSetSize3D", {builder, 16, 16, 4});
    EXPECT_EQ(storage(), 16U * 16 * 4 * 4);
    Call("nvnTextureBuilderSetSize1D", {builder, 256});
    EXPECT_EQ(storage(), 256U * 4 * 8);  // a GOB's 8 rows, though one is used

    // The bytes of a texel of each format of single texels.
    Call("nvnTextureBuilderSetSize2D", {builder, 64, 64});
    for (const auto& [format, bytes] : std::to_array<std::pair<std::uint64_t, std::uint64_t>>(
             {{1, 1},  {2, 1},  {5, 2},  {6, 2},  {10, 4},  {13, 2}, {14, 2}, {17, 4}, {18, 4}, {22, 8},
              {37, 4}, {38, 4}, {41, 8}, {42, 8}, {46, 16}, {53, 4}, {56, 4}, {60, 2}, {61, 4}, {63, 4}})) {
        Call("nvnTextureBuilderSetFormat", {builder, format});
        EXPECT_EQ(storage(), 4096 * bytes) << format;
    }
    Call("nvnTextureBuilderSetFormat", {builder, 37});

    // Its getters give the settings back.
    Call("nvnTextureBuilderSetSize3D", {builder, 16, 8, 2});
    Call("nvnTextureBuilderSetLevels", {builder, 3});
    Call("nvnTextureBuilderSetSamples", {builder, 4});
    Call("nvnTextureBuilderSetFlags", {builder, 0x10});
    Call("nvnTextureBuilderSetStorage", {builder, At(0x600), 0x200});
    EXPECT_EQ(Call("nvnTextureBuilderGetWidth", {builder}), 16U);
    EXPECT_EQ(Call("nvnTextureBuilderGetHeight", {builder}), 8U);
    EXPECT_EQ(Call("nvnTextureBuilderGetDepth", {builder}), 2U);
    EXPECT_EQ(Call("nvnTextureBuilderGetLevels", {builder}), 3U);
    EXPECT_EQ(Call("nvnTextureBuilderGetSamples", {builder}), 4U);
    EXPECT_EQ(Call("nvnTextureBuilderGetFlags", {builder}), 0x10U);
    EXPECT_EQ(Call("nvnTextureBuilderGetFormat", {builder}), 37U);
    EXPECT_EQ(Call("nvnTextureBuilderGetTarget", {builder}), 1U);  // 2D, SetDefaults'
    EXPECT_EQ(Call("nvnTextureBuilderGetMemoryPool", {builder}), At(0x600));
    EXPECT_EQ(Call("nvnTextureBuilderGetMemoryOffset", {builder}), 0x200U);
}

TEST_F(NvnTest, StopsAtWhatItDoesNotKnowYet) {
    const std::uint64_t device = Device();
    EXPECT_EQ(Stops("nvnDeviceGetInteger", {device, 999, At(0x100)}),
              "[nvn] nvnDeviceGetInteger: device info 999 is not known yet");
    const std::uint64_t builder = At(0x800);
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetFormat", {builder, 57});  // RGBA4
    EXPECT_EQ(Stops("nvnTextureBuilderGetStorageSize", {builder}),
              "[nvn] nvnTextureBuilderGetStorageSize: texture format 57 is not known yet");
    Call("nvnMemoryPoolBuilderSetDevice", {builder, device});
    Call("nvnMemoryPoolBuilderSetDefaults", {builder});
    Call("nvnMemoryPoolBuilderSetStorage", {builder, kHeapRegion.base + 0x10, kPageSize});
    EXPECT_EQ(Stops("nvnMemoryPoolInitialize", {At(0x200), builder}),
              std::format("[nvn] nvnMemoryPoolInitialize: storage of 0x1000 bytes at {:#x}, which is not whole 4 KiB "
                          "pages",
                          kHeapRegion.base + 0x10));

    // Ranges of a pool: inside it, then past its end.
    // Its flags say whether the CPU reaches it: with CPU_NO_ACCESS its bytes stay as they are, until
    // the pool is no more.
    const auto pool = [&] { return nvn_->state().pools_by_address.at(kHeapRegion.base); };
    Call("nvnMemoryPoolBuilderSetStorage", {builder, kHeapRegion.base, kPageSize});
    Call("nvnMemoryPoolBuilderSetFlags", {builder, 0x22});  // CPU_UNCACHED, GPU_CACHED
    ASSERT_EQ(Call("nvnMemoryPoolInitialize", {At(0x200), builder}), 1U);
    EXPECT_FALSE(pool()->Constant(0, kPageSize));
    Call("nvnMemoryPoolFinalize", {At(0x200)});
    Call("nvnMemoryPoolBuilderSetFlags", {builder, 0x21});  // CPU_NO_ACCESS, GPU_CACHED
    ASSERT_EQ(Call("nvnMemoryPoolInitialize", {At(0x200), builder}), 1U);
    const std::shared_ptr<biwa::gpu::Pool> ended = pool();
    EXPECT_TRUE(ended->Constant(0, kPageSize));
    Call("nvnMemoryPoolFinalize", {At(0x200)});
    EXPECT_FALSE(ended->Constant(0, kPageSize));
    ASSERT_EQ(Call("nvnMemoryPoolInitialize", {At(0x200), builder}), 1U);
    const std::uint64_t buffer_builder = At(0x900);
    Call("nvnBufferBuilderSetDevice", {buffer_builder, device});
    Call("nvnBufferBuilderSetDefaults", {buffer_builder});
    Call("nvnBufferBuilderSetStorage", {buffer_builder, At(0x200), 0xF00, 0x100});
    EXPECT_EQ(Call("nvnBufferInitialize", {At(0x400), buffer_builder}), 1U);
    // A flush says the CPU wrote there all the same; one past the pool's end says nothing.
    Call("nvnBufferFlushMappedRange", {At(0x400), 0x1000, 0x100});
    EXPECT_TRUE(pool()->Constant(0, kPageSize));
    Call("nvnBufferFlushMappedRange", {At(0x400), 0, 0x100});
    EXPECT_FALSE(pool()->Constant(0, kPageSize));
    Call("nvnBufferInvalidateMappedRange", {At(0x400), 0, 0x100});
    Call("nvnBufferBuilderSetStorage", {buffer_builder, At(0x200), 0xF00, 0x101});
    EXPECT_EQ(Stops("nvnBufferInitialize", {At(0x440), buffer_builder}),
              "[nvn] nvnBufferInitialize: 0x101 bytes at 0xf00 of a memory pool of 0x1000 bytes");
    Call("nvnBufferBuilderSetStorage", {buffer_builder, At(0x200), 0x1001, 0});
    EXPECT_EQ(Stops("nvnBufferInitialize", {At(0x440), buffer_builder}),
              "[nvn] nvnBufferInitialize: 0x0 bytes at 0x1001 of a memory pool of 0x1000 bytes");
}

// ---- Recording

TEST_F(NvnTest, KeepsATextureViewsSettingsAndComparesThem) {
    const std::uint64_t view = At(0x400);
    const std::uint64_t other = At(0x440);
    const auto out = [&](std::uint64_t at) { return static_cast<std::int32_t>(sem_read(At(0x500 + at), 4)); };
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTextureViewSetDefaults", {other});
    EXPECT_EQ(Call("nvnTextureViewGetLevels", {view, At(0x500), At(0x504)}), 0U);
    EXPECT_EQ(Call("nvnTextureViewCompare", {view, other}), 1U);
    Call("nvnTextureViewSetLevels", {view, 2, 3});
    Call("nvnTextureViewSetLayers", {view, 1, 4});
    Call("nvnTextureViewSetFormat", {view, 56});
    Call("nvnTextureViewSetSwizzle", {view, 2, 3, 4, 1});  // R, G, B, ONE
    Call("nvnTextureViewSetDepthStencilMode", {view, 1});
    Call("nvnTextureViewSetTarget", {view, 1});
    ASSERT_EQ(Call("nvnTextureViewGetLevels", {view, At(0x500), At(0x504)}), 1U);
    EXPECT_EQ(out(0), 2);
    EXPECT_EQ(out(4), 3);
    ASSERT_EQ(Call("nvnTextureViewGetLayers", {view, At(0x500), At(0x504)}), 1U);
    EXPECT_EQ(out(0), 1);
    EXPECT_EQ(out(4), 4);
    ASSERT_EQ(Call("nvnTextureViewGetFormat", {view, At(0x500)}), 1U);
    EXPECT_EQ(out(0), 56);
    ASSERT_EQ(Call("nvnTextureViewGetSwizzle", {view, At(0x500), At(0x504), At(0x508), At(0x50C)}), 1U);
    EXPECT_EQ(out(0), 2);
    EXPECT_EQ(out(0xC), 1);
    ASSERT_EQ(Call("nvnTextureViewGetDepthStencilMode", {view, At(0x500)}), 1U);
    EXPECT_EQ(out(0), 1);
    ASSERT_EQ(Call("nvnTextureViewGetTarget", {view, At(0x500)}), 1U);
    EXPECT_EQ(out(0), 1);
    EXPECT_EQ(Call("nvnTextureViewCompare", {view, other}), 0U);
    Call("nvnTextureViewSetLevels", {other, 2, 3});
    Call("nvnTextureViewSetLayers", {other, 1, 4});
    Call("nvnTextureViewSetFormat", {other, 56});
    Call("nvnTextureViewSetSwizzle", {other, 2, 3, 4, 1});
    Call("nvnTextureViewSetDepthStencilMode", {other, 1});
    Call("nvnTextureViewSetTarget", {other, 1});
    EXPECT_EQ(Call("nvnTextureViewCompare", {view, other}), 1U);
    Call("nvnTextureViewSetTarget", {other, 2});
    EXPECT_EQ(Call("nvnTextureViewCompare", {view, other}), 0U);

    // A view is 0x10 bytes, as a retail game allocates it beside what it copies with.
    const std::uint64_t beside = At(0x410);
    sem_write(beside, 8, 0xAAAA'AAAA'AAAA'AAAA);
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTextureViewSetLayers", {view, 0, 2048});
    Call("nvnTextureViewSetSwizzle", {view, 5, 4, 3, 2});
    EXPECT_EQ(sem_read(beside, 8), 0xAAAA'AAAA'AAAA'AAAAU);
    EXPECT_EQ(Stops("nvnTextureViewSetLevels", {view, 0, 256}),
              "[nvn] nvnTextureViewSetLevels: value 256 is not one Biwa keeps in a view");
}

TEST_F(NvnTest, KeepsABlendStatesSettingsInItsEightBytes) {
    const std::uint64_t state = At(0x400);
    const auto out = [&](std::uint64_t at) { return static_cast<std::int32_t>(sem_read(At(0x500 + at), 4)); };
    sem_write(state + 8, 8, 0xAAAA'AAAA'AAAA'AAAA);  // past it: untouched
    Call("nvnBlendStateSetDefaults", {state});
    Call("nvnBlendStateGetBlendFunc", {state, At(0x500), At(0x504), At(0x508), At(0x50C)});
    EXPECT_EQ(out(0), 2);    // ONE
    EXPECT_EQ(out(4), 1);    // ZERO
    EXPECT_EQ(out(0xC), 1);  // ZERO
    Call("nvnBlendStateGetBlendEquation", {state, At(0x500), At(0x504)});
    EXPECT_EQ(out(0), 1);  // ADD
    EXPECT_EQ(out(4), 1);
    EXPECT_EQ(Call("nvnBlendStateGetAdvancedPremultipliedSrc", {state}), 1U);
    EXPECT_EQ(Call("nvnBlendStateGetAdvancedNormalizedDst", {state}), 1U);
    Call("nvnBlendStateSetBlendTarget", {state, 7});
    Call("nvnBlendStateSetBlendFunc", {state, 5, 6, 0x63, 0x64});  // SRC_ALPHA, ONE_MINUS_SRC_ALPHA, constants
    Call("nvnBlendStateSetBlendEquation", {state, 3, 5});          // REVERSE_SUB, MAX
    Call("nvnBlendStateSetAdvancedMode", {state, 0x32});
    Call("nvnBlendStateSetAdvancedOverlap", {state, 2});
    Call("nvnBlendStateSetAdvancedPremultipliedSrc", {state, 0});
    EXPECT_EQ(Call("nvnBlendStateGetBlendTarget", {state}), 7U);
    Call("nvnBlendStateGetBlendFunc", {state, At(0x500), At(0x504), At(0x508), At(0x50C)});
    EXPECT_EQ(out(0), 5);
    EXPECT_EQ(out(4), 6);
    EXPECT_EQ(out(8), 0x63);
    EXPECT_EQ(out(0xC), 0x64);
    Call("nvnBlendStateGetBlendEquation", {state, At(0x500), At(0x504)});
    EXPECT_EQ(out(0), 3);
    EXPECT_EQ(out(4), 5);
    EXPECT_EQ(Call("nvnBlendStateGetAdvancedMode", {state}), 0x32U);
    EXPECT_EQ(Call("nvnBlendStateGetAdvancedOverlap", {state}), 2U);
    EXPECT_EQ(Call("nvnBlendStateGetAdvancedPremultipliedSrc", {state}), 0U);
    EXPECT_EQ(Call("nvnBlendStateGetAdvancedNormalizedDst", {state}), 1U);
    EXPECT_EQ(sem_read(state + 8, 8), 0xAAAA'AAAA'AAAA'AAAAU);
}

TEST_F(NvnTest, KeepsADepthStencilStatesSettingsPerFace) {
    const std::uint64_t state = At(0x400);
    const auto out = [&](std::uint64_t at) { return static_cast<std::int32_t>(sem_read(At(0x500 + at), 4)); };
    const auto ops = [&](std::uint64_t face) {
        Call("nvnDepthStencilStateGetStencilOp", {state, face, At(0x500), At(0x504), At(0x508)});
        return std::array<std::int32_t, 3>{out(0), out(4), out(8)};
    };
    sem_write(state + 8, 8, 0xAAAA'AAAA'AAAA'AAAA);  // past it: untouched
    Call("nvnDepthStencilStateSetDefaults", {state});
    EXPECT_EQ(Call("nvnDepthStencilStateGetDepthFunc", {state}), 2U);  // LESS
    EXPECT_EQ(Call("nvnDepthStencilStateGetStencilTestEnable", {state}), 0U);
    EXPECT_EQ(Call("nvnDepthStencilStateGetStencilFunc", {state, 1}), 8U);  // ALWAYS
    EXPECT_EQ(Call("nvnDepthStencilStateGetStencilFunc", {state, 2}), 8U);
    EXPECT_EQ(ops(1), (std::array<std::int32_t, 3>{1, 1, 1}));  // KEEP
    Call("nvnDepthStencilStateSetStencilTestEnable", {state, 1});
    Call("nvnDepthStencilStateSetDepthFunc", {state, 7});           // GEQUAL
    Call("nvnDepthStencilStateSetStencilFunc", {state, 3, 3});      // both faces EQUAL
    Call("nvnDepthStencilStateSetStencilFunc", {state, 2, 6});      // back NOTEQUAL
    Call("nvnDepthStencilStateSetStencilOp", {state, 1, 2, 3, 4});  // front ZERO, REPLACE, INCR
    Call("nvnDepthStencilStateSetStencilOp", {state, 2, 8, 7, 6});  // back DECR_WRAP, INCR_WRAP, INVERT
    EXPECT_EQ(Call("nvnDepthStencilStateGetStencilTestEnable", {state}), 1U);
    EXPECT_EQ(Call("nvnDepthStencilStateGetDepthFunc", {state}), 7U);
    EXPECT_EQ(Call("nvnDepthStencilStateGetDepthWriteEnable", {state}), 1U);
    EXPECT_EQ(Call("nvnDepthStencilStateGetStencilFunc", {state, 1}), 3U);
    EXPECT_EQ(Call("nvnDepthStencilStateGetStencilFunc", {state, 2}), 6U);
    EXPECT_EQ(ops(1), (std::array<std::int32_t, 3>{2, 3, 4}));
    EXPECT_EQ(ops(2), (std::array<std::int32_t, 3>{8, 7, 6}));
    EXPECT_EQ(sem_read(state + 8, 8), 0xAAAA'AAAA'AAAA'AAAAU);
    EXPECT_EQ(Stops("nvnDepthStencilStateSetStencilOp", {state, 1, 9, 1, 1}),
              "[nvn] nvnDepthStencilStateSetStencilOp: value 9 is not an NVN stencil function or op");
    EXPECT_EQ(Stops("nvnDepthStencilStateSetStencilFunc", {state, 0, 1}),
              "[nvn] nvnDepthStencilStateSetStencilFunc: face 0");
}

TEST_F(NvnTest, KeepsPolygonAndMultisampleStatesInTheirSizes) {
    const std::uint64_t polygon = At(0x400);
    const std::uint64_t multisample = At(0x440);
    sem_write(polygon + 4, 4, 0xAAAA'AAAA);
    sem_write(multisample + 0x18, 8, 0xAAAA'AAAA'AAAA'AAAA);
    Call("nvnPolygonStateSetDefaults", {polygon});
    EXPECT_EQ(Call("nvnPolygonStateGetCullFace", {polygon}), 0U);
    EXPECT_EQ(Call("nvnPolygonStateGetFrontFace", {polygon}), 1U);    // CCW
    EXPECT_EQ(Call("nvnPolygonStateGetPolygonMode", {polygon}), 2U);  // FILL
    Call("nvnPolygonStateSetCullFace", {polygon, 2});                 // BACK
    Call("nvnPolygonStateSetFrontFace", {polygon, 0});                // CW
    Call("nvnPolygonStateSetPolygonMode", {polygon, 1});              // LINE
    Call("nvnPolygonStateSetPolygonOffsetEnables", {polygon, 5});     // POINT | FILL
    EXPECT_EQ(Call("nvnPolygonStateGetCullFace", {polygon}), 2U);
    EXPECT_EQ(Call("nvnPolygonStateGetFrontFace", {polygon}), 0U);
    EXPECT_EQ(Call("nvnPolygonStateGetPolygonMode", {polygon}), 1U);
    EXPECT_EQ(Call("nvnPolygonStateGetPolygonOffsetEnables", {polygon}), 5U);
    EXPECT_EQ(Stops("nvnPolygonStateSetCullFace", {polygon, 4}), "[nvn] nvnPolygonStateSetCullFace: value 4");

    Call("nvnMultisampleStateSetDefaults", {multisample});
    EXPECT_EQ(Call("nvnMultisampleStateGetMultisampleEnable", {multisample}), 1U);
    EXPECT_EQ(Call("nvnMultisampleStateGetSamples", {multisample}), 0U);
    EXPECT_EQ(Call("nvnMultisampleStateGetAlphaToCoverageEnable", {multisample}), 0U);
    Call("nvnMultisampleStateSetSamples", {multisample, 4});
    Call("nvnMultisampleStateSetRasterSamples", {multisample, 8});
    Call("nvnMultisampleStateSetAlphaToCoverageEnable", {multisample, 1});
    Call("nvnMultisampleStateSetCoverageModulationMode", {multisample, 3});  // RGBA
    Call("nvnMultisampleStateSetCoverageToColorOutput", {multisample, 2});
    Call("nvnMultisampleStateSetMultisampleEnable", {multisample, 0});
    EXPECT_EQ(Call("nvnMultisampleStateGetSamples", {multisample}), 4U);
    EXPECT_EQ(Call("nvnMultisampleStateGetRasterSamples", {multisample}), 8U);
    EXPECT_EQ(Call("nvnMultisampleStateGetAlphaToCoverageEnable", {multisample}), 1U);
    EXPECT_EQ(Call("nvnMultisampleStateGetCoverageModulationMode", {multisample}), 3U);
    EXPECT_EQ(Call("nvnMultisampleStateGetCoverageToColorOutput", {multisample}), 2U);
    EXPECT_EQ(Call("nvnMultisampleStateGetMultisampleEnable", {multisample}), 0U);
    EXPECT_EQ(sem_read(polygon + 4, 4), 0xAAAA'AAAAU);
    EXPECT_EQ(sem_read(multisample + 0x18, 8), 0xAAAA'AAAA'AAAA'AAAAU);
}

TEST_F(NvnTest, KeepsASamplerBuildersSettings) {
    const std::uint64_t builder = At(0x400);
    const std::uint64_t out = At(0x480);
    sem_write(builder + 0x40, 8, 0xAAAA'AAAA'AAAA'AAAA);
    Call("nvnSamplerBuilderSetDefaults", {builder});
    Call("nvnSamplerBuilderGetMinMagFilter", {builder, out, out + 4});
    EXPECT_EQ(sem_read(out, 8), 0x0000'0001'0000'0004U);  // NEAREST_MIPMAP_LINEAR, LINEAR
    EXPECT_EQ(CallFloats("nvnSamplerBuilderGetMaxAnisotropy", {builder}, {}), 1.0F);

    Call("nvnSamplerBuilderSetMinMagFilter", {builder, 5, 0});
    Call("nvnSamplerBuilderSetWrapMode", {builder, 7, 6, 5});
    CallFloats("nvnSamplerBuilderSetLodClamp", {builder}, {0.5F, 12.0F});
    CallFloats("nvnSamplerBuilderSetLodBias", {builder}, {-1.5F});
    Call("nvnSamplerBuilderSetCompare", {builder, 1, 7});  // COMPARE_R_TO_TEXTURE, GEQUAL
    const std::array<float, 4> border{0.25F, 0.5F, 0.75F, 1.0F};
    std::memcpy(sem_host(out + 0x40), border.data(), sizeof border);
    Call("nvnSamplerBuilderSetBorderColor", {builder, out + 0x40});
    CallFloats("nvnSamplerBuilderSetMaxAnisotropy", {builder}, {8.0F});
    Call("nvnSamplerBuilderSetReductionFilter", {builder, 2});  // MAX
    CallFloats("nvnSamplerBuilderSetLodSnap", {builder}, {0.25F});

    Call("nvnSamplerBuilderGetMinMagFilter", {builder, out, out + 4});
    EXPECT_EQ(sem_read(out, 8), 0x0000'0000'0000'0005U);
    Call("nvnSamplerBuilderGetWrapMode", {builder, out, out + 4, out + 8});
    EXPECT_EQ(sem_read(out, 8), 0x0000'0006'0000'0007U);
    EXPECT_EQ(sem_read(out + 8, 4), 5U);
    Call("nvnSamplerBuilderGetLodClamp", {builder, out, out + 4});
    EXPECT_EQ(nvn::Load<float>(out), 0.5F);
    EXPECT_EQ(nvn::Load<float>(out + 4), 12.0F);
    EXPECT_EQ(CallFloats("nvnSamplerBuilderGetLodBias", {builder}, {}), -1.5F);
    Call("nvnSamplerBuilderGetCompare", {builder, out, out + 4});
    EXPECT_EQ(sem_read(out, 8), 0x0000'0007'0000'0001U);
    Call("nvnSamplerBuilderGetBorderColor", {builder, out});
    EXPECT_EQ((nvn::Load<std::array<float, 4>>(out)), border);
    EXPECT_EQ(CallFloats("nvnSamplerBuilderGetMaxAnisotropy", {builder}, {}), 8.0F);
    EXPECT_EQ(Call("nvnSamplerBuilderGetReductionFilter", {builder}), 2U);
    EXPECT_EQ(CallFloats("nvnSamplerBuilderGetLodSnap", {builder}, {}), 0.25F);

    // Integer border colours keep their bits, through any of the three getters.
    const std::array<std::int32_t, 4> integers{-1, 2, -3, 4};
    std::memcpy(sem_host(out + 0x40), integers.data(), sizeof integers);
    Call("nvnSamplerBuilderSetBorderColori", {builder, out + 0x40});
    Call("nvnSamplerBuilderGetBorderColorui", {builder, out});
    EXPECT_EQ((nvn::Load<std::array<std::int32_t, 4>>(out)), integers);
    EXPECT_EQ(Stops("nvnSamplerBuilderSetWrapMode", {builder, 1, 256, 1}),
              "[nvn] nvnSamplerBuilderSetWrapMode: value 256 is not an NVN sampler setting");
    EXPECT_EQ(sem_read(builder + 0x40, 8), 0xAAAA'AAAA'AAAA'AAAAU);  // a retail game's builder is 0x40 bytes
}

TEST_F(NvnTest, SizesTexturesInWholeBlocksOfGobs) {
    const std::uint64_t builder = At(0x800);
    const std::uint64_t layout = At(0x900);
    const auto storage = [&] { return Call("nvnTextureBuilderGetStorageSize", {builder}); };
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetFormat", {builder, 56});  // RGBA8_SRGB
    Call("nvnTextureBuilderSetSize2D", {builder, 1920, 1080});
    EXPECT_EQ(storage(), 1920U * 4 * 1152);  // 1080 rows in blocks of 16 GOBs (128 rows)
    Call("nvnTextureBuilderSetSize2D", {builder, 64, 64});
    EXPECT_EQ(storage(), 0x4000U);  // blocks of 8 GOBs, which 64 rows fill
    Call("nvnTextureBuilderSetSize2D", {builder, 10, 3});
    EXPECT_EQ(storage(), 64U * 8);                     // one GOB
    Call("nvnTextureBuilderSetFormat", {builder, 1});  // R8, a byte a texel
    Call("nvnTextureBuilderSetSize2D", {builder, 128, 16});
    EXPECT_EQ(storage(), 128U * 16);
    Call("nvnTextureBuilderSetFormat", {builder, 56});

    // Each smaller level fits its own block height: 0x4000, then 32 rows of 128 bytes, 16 of 64,
    // and a GOB for each of the last four.
    Call("nvnTextureBuilderSetSize2D", {builder, 64, 64});
    Call("nvnTextureBuilderSetLevels", {builder, 7});
    EXPECT_EQ(storage(), 0x4000U + 0x1000 + 0x400 + (4 * 0x200));
    // Layers are whole blocks of level 0 apart. 16 x 24 is 24 rows of 64 bytes in a block of 4
    // GOBs (0x800); with a 16 x 4 level after it, 0xA00 rounds up to two blocks.
    Call("nvnTextureBuilderSetLevels", {builder, 1});
    Call("nvnTextureBuilderSetSize3D", {builder, 16, 24, 3});  // a 2D target: 3 layers
    EXPECT_EQ(storage(), 3U * 0x800);
    Call("nvnTextureBuilderSetLevels", {builder, 2});
    EXPECT_EQ(storage(), 3U * 0x1000);

    // A package's layout sets level 0's block height: 16 GOBs here, where 8 rows need 1.
    sem_write(layout, 8, 0x0001'0007'0000'0004);
    Call("nvnTextureBuilderSetLevels", {builder, 1});
    Call("nvnTextureBuilderSetSize2D", {builder, 16, 8});
    Call("nvnTextureBuilderSetPackagedTextureLayout", {builder, layout});
    EXPECT_EQ(storage(), 64U * 128);
    sem_write(layout, 1, 5);
    EXPECT_EQ(Stops("nvnTextureBuilderSetPackagedTextureLayout", {builder, layout}),
              "[nvn] nvnTextureBuilderSetPackagedTextureLayout: block height 5 is not one a GPU uses");
    Call("nvnTextureBuilderSetDefaults", {builder});  // which forgets the layout
    Call("nvnTextureBuilderSetFormat", {builder, 56});
    Call("nvnTextureBuilderSetSize2D", {builder, 16, 8});
    EXPECT_EQ(storage(), 0x200U);

    // A 3D texture's slices stack GOBs into blocks deep: 32 x 32 x 3 is 2 GOBs across, its 32 rows
    // in blocks of 4 GOBs, its 3 slices in blocks of 4 (0x4000, where 3 layers would be 0x3000).
    Call("nvnTextureBuilderSetTarget", {builder, 2});  // 3D
    Call("nvnTextureBuilderSetSize3D", {builder, 32, 32, 3});
    EXPECT_EQ(storage(), 2U * (0x200 << 4));
    Call("nvnTextureBuilderSetSize3D", {builder, 32, 32, 32});
    EXPECT_EQ(storage(), 32U * 32 * 32 * 4);  // blocks of 32 slices
    sem_write(layout, 1, 2);
    Call("nvnTextureBuilderSetPackagedTextureLayout", {builder, layout});
    EXPECT_EQ(Stops("nvnTextureBuilderGetStorageSize", {builder}),
              "[nvn] nvnTextureBuilderGetStorageSize: packaged 3D textures' layout is not known yet");
}

// Compressed formats' rows are rows of blocks: 64 x 64 texels are 16 x 16 blocks, which a
// retail game's packages lay out in blocks of 2 GOBs, 0x800 or 0x1000 bytes apart.
TEST_F(NvnTest, SizesCompressedTexturesInRowsOfBlocks) {
    const std::uint64_t builder = At(0x800);
    const std::uint64_t layout = At(0x900);
    sem_write(layout, 8, 0x0001'0007'0000'0001);
    const auto storage = [&](std::uint64_t format) {
        Call("nvnTextureBuilderSetDefaults", {builder});
        Call("nvnTextureBuilderSetFormat", {builder, format});
        Call("nvnTextureBuilderSetSize2D", {builder, 64, 64});
        const std::uint64_t fitted = Call("nvnTextureBuilderGetStorageSize", {builder});
        Call("nvnTextureBuilderSetPackagedTextureLayout", {builder, layout});
        EXPECT_EQ(Call("nvnTextureBuilderGetStorageSize", {builder}), fitted) << format;
        return fitted;
    };
    EXPECT_EQ(storage(70), 0x800U);                       // RGBA_DXT1_SRGB, 8 bytes a block
    EXPECT_EQ(storage(73), 0x800U);                       // RGTC1_UNORM, 8
    EXPECT_EQ(storage(76), 0x1000U);                      // RGTC2_SNORM, 16
    EXPECT_EQ(storage(135), 0x1000U);                     // RGBA_ASTC_4x4_SRGB, 16
    EXPECT_EQ(storage(122), 0x1000U);                     // RGBA_ASTC_5x4: 13 x 16 blocks of 16
    Call("nvnTextureBuilderSetSize2D", {builder, 6, 5});  // 2 x 2 blocks, still in blocks of 2 GOBs
    EXPECT_EQ(Call("nvnTextureBuilderGetStorageSize", {builder}), 0x400U);
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetFormat", {builder, 76});
    Call("nvnTextureBuilderSetSize2D", {builder, 6, 5});  // fitted: one GOB
    EXPECT_EQ(Call("nvnTextureBuilderGetStorageSize", {builder}), 0x200U);
}

TEST_F(NvnTest, MakesFourByteTexturesOfEachFormatItKnows) {
    const std::uint64_t builder = At(0x800);
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetFormat", {builder, 56});  // RGBA8_SRGB
    Call("nvnTextureBuilderSetSize2D", {builder, 16, 8});
    EXPECT_EQ(Call("nvnTextureBuilderGetStorageSize", {builder}), 16U * 8 * 4);
    Call("nvnTextureBuilderSetFormat", {builder, 63});  // R11G11B10F
    EXPECT_EQ(Call("nvnTextureBuilderGetStorageSize", {builder}), 16U * 8 * 4);
    Call("nvnTextureBuilderSetFormat", {builder, 53});  // DEPTH24_STENCIL8
    EXPECT_EQ(Call("nvnTextureBuilderGetStorageSize", {builder}), 16U * 8 * 4);
    Call("nvnTextureBuilderSetFormat", {builder, 46});  // RGBA32F: 16 bytes, 64 to a GOB's row
    EXPECT_EQ(Call("nvnTextureBuilderGetStorageSize", {builder}), 16U * 8 * 16);
}

TEST_F(NvnTest, RecordingCopiesWhatTheCallerGives) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t first = Texture(device, pool, At(0xA00), 0);
    const std::uint64_t second = Texture(device, pool, At(0xB00), 0x200);
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t inner = Call("nvnCommandBufferEndRecording", {commands});
    Call("nvnCommandBufferBeginRecording", {commands});

    const std::uint64_t targets = At(0x200);
    sem_write(targets, 8, first);
    sem_write(targets + 8, 8, second);
    Call("nvnCommandBufferSetRenderTargets", {commands, 2, targets, 0, 0, 0});
    const std::uint64_t color = At(0x300);
    const std::array<float, 4> rgba = {0.25F, 0.5F, 0.75F, 1.0F};
    std::memcpy(sem_host(color), rgba.data(), sizeof rgba);
    Call("nvnCommandBufferClearColor", {commands, 1, color, 0xF});
    const std::uint64_t data = At(0x400);
    for (std::uint64_t i = 0; i < 6; ++i) {
        sem_write(data + i, 1, 0x10 + i);
    }
    Call("nvnCommandBufferUpdateUniformBuffer", {commands, kPoolStorage + 0x1000, 0x100, 0x20, 6, data});
    const std::uint64_t handles = At(0x500);
    sem_write(handles, 8, inner);
    sem_write(handles + 8, 8, inner);
    Call("nvnCommandBufferCallCommands", {commands, 2, handles});

    // The caller's memory changes after each call: the list keeps what it was.
    std::memset(sem_host(targets), 0, 0x400);
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});

    nvn::State& state = nvn_->state();
    const std::vector<biwa::gpu::Command>& list = state.lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 5U);
    const auto& set = std::get<biwa::gpu::SetRenderTargets>(list[0]);
    EXPECT_EQ(set.colors, (std::vector<std::shared_ptr<biwa::gpu::Texture>>{GpuTexture(first), GpuTexture(second)}));
    EXPECT_EQ(set.colors[1]->desc().width, 16U);
    const auto& clear = std::get<biwa::gpu::ClearColor>(list[1]);
    EXPECT_EQ(clear.index, 1U);
    EXPECT_EQ(clear.color, rgba);
    EXPECT_EQ(clear.mask, 0xFU);
    const auto& update = std::get<biwa::gpu::UpdateBuffer>(list[2]);
    EXPECT_EQ(update.pool, state.Get<nvn::MemoryPool>(nvn::Kind::kMemoryPool, pool, "test").gpu);
    EXPECT_EQ(update.offset, 0x1020U);
    const std::vector<std::byte> expected = {std::byte{0x10}, std::byte{0x11}, std::byte{0x12},
                                             std::byte{0x13}, std::byte{0x14}, std::byte{0x15}};
    EXPECT_EQ(update.data, expected);
    EXPECT_EQ(std::get<biwa::gpu::Call>(list[3]).list, state.lists.at(inner));
    EXPECT_EQ(std::get<biwa::gpu::Call>(list[4]).list, state.lists.at(inner));

    // Each recording a list of its own, freed with its command buffer.
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t empty = Call("nvnCommandBufferEndRecording", {commands});
    EXPECT_NE(empty, handle);
    EXPECT_TRUE(state.lists.at(empty)->commands.empty());
    EXPECT_EQ(state.lists.at(handle)->commands.size(), 5U);
    EXPECT_EQ(Stops("nvnCommandBufferEndRecording", {commands}),
              "[nvn] nvnCommandBufferEndRecording: the command buffer is not recording");
    EXPECT_EQ(Stops("nvnCommandBufferClearColor", {commands, 0, color, 0xF}),
              "[nvn] nvnCommandBufferClearColor: the command buffer is not recording");
    Call("nvnCommandBufferBeginRecording", {commands});
    EXPECT_EQ(Stops("nvnCommandBufferBeginRecording", {commands}),
              "[nvn] nvnCommandBufferBeginRecording: the command buffer is recording already");
    Call("nvnCommandBufferFinalize", {commands});
    EXPECT_TRUE(state.lists.empty());
}

// Retail games finalise transient objects after recording commands that name them and before
// submitting: the lists keep them.
// Clears and copies of textures, counters' reports, and what draws will read from.
TEST_F(NvnTest, RecordsTextureClearsCopiesAndCounters) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t first = Texture(device, pool, At(0xA00), 0);
    const std::uint64_t second = Texture(device, pool, At(0xB00), 0x200);
    const std::uint64_t textures = At(0x600 + 0x100);
    ASSERT_EQ(Call("nvnTexturePoolInitialize", {textures, pool, 0x1000, 8}), 1U);
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    Call("nvnCommandBufferSetShaderScratchMemory", {commands, pool, 0x2000, 0x1000});
    Call("nvnCommandBufferSetTexturePool", {commands, textures});
    EXPECT_EQ(nvn_->state().Get<nvn::CommandBuffer>(nvn::Kind::kCommandBuffer, commands, "test").texture_pool,
              textures);
    Call("nvnCommandBufferReportCounter", {commands, 1, kPoolStorage + 0x40});  // SAMPLES_PASSED

    const std::uint64_t region = At(0x300);  // x, y, z, width, height, depth
    const auto set_region = [&](std::int32_t x, std::int32_t y, std::int32_t width, std::int32_t height) {
        const std::array<std::int32_t, 6> fields = {x, y, 0, width, height, 1};
        std::memcpy(sem_host(region), fields.data(), sizeof fields);
    };
    set_region(0, 0, 16, 8);
    const std::uint64_t color = At(0x320);
    const std::array<float, 4> rgba = {0.25F, 0.5F, 0.75F, 1.0F};
    std::memcpy(sem_host(color), rgba.data(), sizeof rgba);
    Call("nvnCommandBufferClearTexture", {commands, first, 0, region, color, 0xF});
    const std::uint64_t to = At(0x340);
    std::memcpy(sem_host(to), sem_host(region), 24);
    set_region(4, 2, 8, 4);
    Call("nvnCommandBufferCopyTextureToTexture", {commands, first, 0, region, second, 0, to, 1});  // LINEAR_FILTER
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});

    const std::vector<biwa::gpu::Command>& list = nvn_->state().lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 3U);
    const auto& report = std::get<biwa::gpu::UpdateBuffer>(list[0]);
    EXPECT_EQ(report.offset, 0x40U);
    EXPECT_EQ(report.data, std::vector<std::byte>(16));
    const auto& clear = std::get<biwa::gpu::ClearTexture>(list[1]);
    EXPECT_EQ(clear.texture, GpuTexture(first));
    EXPECT_EQ(clear.color, rgba);
    const auto& blit = std::get<biwa::gpu::BlitTexture>(list[2]);
    EXPECT_EQ(blit.source, GpuTexture(first));
    EXPECT_EQ(blit.destination, GpuTexture(second));
    EXPECT_EQ(blit.from.x, 4U);
    EXPECT_EQ(blit.from.height, 4U);
    EXPECT_EQ(blit.to.width, 16U);
    EXPECT_TRUE(blit.linear);

    Call("nvnCommandBufferBeginRecording", {commands});
    EXPECT_EQ(Stops("nvnCommandBufferClearTexture", {commands, first, 0, region, color, 0xF}),
              "[nvn] nvnCommandBufferClearTexture: clears of part of a texture are not handled yet (8 x 4 at (4, 2) "
              "of 16 x 8, mask 0xf)");
    EXPECT_EQ(Stops("nvnCommandBufferCopyTextureToTexture", {commands, first, 0, region, second, 0, to, 4}),
              "[nvn] nvnCommandBufferCopyTextureToTexture: copy flags 0x4 are not handled yet");
    Call("nvnCommandBufferCopyTextureToTexture", {commands, first, 0, region, second, 0, to, 8});  // MIRROR_Y
    const std::uint64_t mirrored = Call("nvnCommandBufferEndRecording", {commands});
    const auto& flipped = std::get<biwa::gpu::BlitTexture>(nvn_->state().lists.at(mirrored)->commands.at(0));
    EXPECT_TRUE(flipped.mirror_y);
    EXPECT_FALSE(flipped.linear);
    Call("nvnCommandBufferBeginRecording", {commands});
    EXPECT_EQ(Stops("nvnCommandBufferReportCounter", {commands, 2, kPoolStorage}),
              "[nvn] nvnCommandBufferReportCounter: counter 2 is not handled yet");
    EXPECT_EQ(
        Stops("nvnCommandBufferSetSamplerPool", {commands, textures}),
        std::format("[nvn] nvnCommandBufferSetSamplerPool: {:#x} is not an initialized NVNsamplerPool", textures));
    EXPECT_EQ(Call("nvnTextureGetDepth", {first}), 1U);
    EXPECT_EQ(Call("nvnTextureGetTarget", {first}), 1U);
}

TEST_F(NvnTest, RecordedCommandsKeepWhatTheyName) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t texture = Texture(device, pool, At(0xA00), 0);
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    sem_write(At(0x200), 8, texture);
    Call("nvnCommandBufferSetRenderTargets", {commands, 1, At(0x200), 0, 0, 0});
    Call("nvnCommandBufferUpdateUniformBuffer", {commands, kPoolStorage + 0x1000, 0x100, 0, 4, At(0x300)});
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});

    const std::weak_ptr<biwa::gpu::Texture> kept_texture = GpuTexture(texture);
    const std::weak_ptr<biwa::gpu::Pool> kept_pool =
        nvn_->state().Get<nvn::MemoryPool>(nvn::Kind::kMemoryPool, pool, "test").gpu;
    Call("nvnTextureFinalize", {texture});
    Call("nvnMemoryPoolFinalize", {pool});
    EXPECT_FALSE(kept_texture.expired());
    EXPECT_FALSE(kept_pool.expired());

    // What the game finalised cannot be named again: neither the texture nor the pool's addresses.
    Call("nvnCommandBufferBeginRecording", {commands});
    EXPECT_EQ(Stops("nvnCommandBufferSetRenderTargets", {commands, 1, At(0x200), 0, 0, 0}),
              std::format("[nvn] nvnCommandBufferSetRenderTargets: {:#x} is not an initialized NVNtexture", texture));
    EXPECT_EQ(Stops("nvnCommandBufferUpdateUniformBuffer", {commands, kPoolStorage + 0x1000, 0x100, 0, 4, At(0x300)}),
              std::format("[nvn] nvnCommandBufferUpdateUniformBuffer: 0x4 bytes at GPU address {:#x}, which no memory "
                          "pool holds",
                          kPoolStorage + 0x1000));
    sem_write(At(0x200), 8, handle + 1);
    EXPECT_EQ(Stops("nvnCommandBufferCallCommands", {commands, 1, At(0x200)}),
              std::format("[nvn] nvnCommandBufferCallCommands: {:#x} is not a recorded command list", handle + 1));
    Call("nvnCommandBufferFinalize", {commands});
    EXPECT_TRUE(kept_texture.expired());
    EXPECT_TRUE(kept_pool.expired());
}

// Registering a texture keeps what shaders will see of it through its view: its levels and layers,
// its target as a view type, its swizzle; registering a sampler keeps its settings as the GPU
// samples with them. Binding a handle records both, from the command buffer's pools.
TEST_F(NvnTest, RegistersAndBindsTexturesThroughTheirViews) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t texture = Texture(device, pool, At(0xA00), 0x3000);
    // A 2D array of six 16 x 16 layers, two levels.
    const std::uint64_t builder = At(0x880);
    Call("nvnTextureBuilderSetDevice", {builder, device});
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetTarget", {builder, 4});
    Call("nvnTextureBuilderSetFormat", {builder, 37});
    Call("nvnTextureBuilderSetSize3D", {builder, 16, 16, 6});
    Call("nvnTextureBuilderSetLevels", {builder, 2});
    Call("nvnTextureBuilderSetStorage", {builder, pool, 0});
    const std::uint64_t array = At(0xB00);
    ASSERT_EQ(Call("nvnTextureInitialize", {array, builder}), 1U);
    EXPECT_EQ(GpuTexture(array)->desc().levels, 2U);
    EXPECT_EQ(GpuTexture(array)->desc().layers, 6U);
    const std::optional<biwa::gpu::TextureStorage>& storage = GpuTexture(array)->storage();
    if (!storage) {
        FAIL() << "the texture has no storage";
    }
    EXPECT_EQ(storage->offset, 0U);
    EXPECT_EQ(storage->layout.layers, 6U);

    const std::uint64_t textures = At(0x100);
    ASSERT_EQ(Call("nvnTexturePoolInitialize", {textures, pool, 0, 300}), 1U);  // 0x2580 bytes
    const std::uint64_t view = At(0x400);
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTextureViewSetSwizzle", {view, 2, 3, 0, 1});  // R, G, ZERO, ONE
    Call("nvnTexturePoolRegisterTexture", {textures, 256, texture, view});
    Call("nvnTexturePoolRegisterTexture", {textures, 257, array, 0});
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTextureViewSetTarget", {view, 8});  // the six layers as a cube
    Call("nvnTexturePoolRegisterTexture", {textures, 258, array, view});
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTextureViewSetTarget", {view, 1});
    Call("nvnTextureViewSetLevels", {view, 1, 1});
    Call("nvnTextureViewSetLayers", {view, 4, 1});
    Call("nvnTexturePoolRegisterTexture", {textures, 259, array, view});
    const auto& registered =
        nvn_->state().Get<nvn::DescriptorPool>(nvn::Kind::kTexturePool, textures, "test").registered;
    using biwa::gpu::Swizzle;
    using biwa::gpu::ViewType;
    EXPECT_EQ(registered.at(256).texture, GpuTexture(texture));
    EXPECT_EQ(registered.at(256).view.swizzle, (std::array{Swizzle::kR, Swizzle::kG, Swizzle::kZero, Swizzle::kOne}));
    EXPECT_EQ(registered.at(257).view, (biwa::gpu::ViewDesc{.type = ViewType::k2DArray, .levels = 2, .layers = 6}));
    EXPECT_EQ(registered.at(258).view, (biwa::gpu::ViewDesc{.type = ViewType::kCube, .levels = 2, .layers = 6}));
    EXPECT_EQ(registered.at(259).view,
              (biwa::gpu::ViewDesc{.type = ViewType::k2D, .base_level = 1, .levels = 1, .base_layer = 4}));
    // A texture's own swizzle: what a view that sets none sees (a view's own replaces it).
    Call("nvnTextureBuilderSetTarget", {builder, 1});
    Call("nvnTextureBuilderSetLevels", {builder, 1});
    Call("nvnTextureBuilderSetSize2D", {builder, 16, 16});
    Call("nvnTextureBuilderSetSwizzle", {builder, 1, 1, 1, 2});  // ONE, ONE, ONE, R: a font atlas
    const std::uint64_t got = At(0xF00);
    const auto swizzles = [](std::uint64_t at) { return nvn::Load<std::array<std::int32_t, 4>>(at); };
    Call("nvnTextureBuilderGetSwizzle", {builder, got, got + 4, got + 8, got + 12});
    EXPECT_EQ(swizzles(got), (std::array<std::int32_t, 4>{1, 1, 1, 2}));
    const std::uint64_t atlas = At(0xC00);
    ASSERT_EQ(Call("nvnTextureInitialize", {atlas, builder}), 1U);
    Call("nvnTextureGetSwizzle", {atlas, got, got + 4, got + 8, got + 12});
    EXPECT_EQ(swizzles(got), (std::array<std::int32_t, 4>{1, 1, 1, 2}));
    Call("nvnTextureGetSwizzle", {texture, got, got + 4, got + 8, got + 12});  // never set: the identity
    EXPECT_EQ(swizzles(got), (std::array<std::int32_t, 4>{2, 3, 4, 5}));
    Call("nvnTexturePoolRegisterTexture", {textures, 264, atlas, 0});
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTexturePoolRegisterTexture", {textures, 265, atlas, view});
    Call("nvnTextureViewSetSwizzle", {view, 2, 3, 4, 5});
    Call("nvnTexturePoolRegisterTexture", {textures, 266, atlas, view});
    const std::array kAtlas = {Swizzle::kOne, Swizzle::kOne, Swizzle::kOne, Swizzle::kR};
    EXPECT_EQ(registered.at(264).view.swizzle, kAtlas);
    EXPECT_EQ(registered.at(265).view.swizzle, kAtlas);
    EXPECT_EQ(registered.at(266).view.swizzle, (biwa::gpu::ViewDesc{}.swizzle));
    EXPECT_EQ(Stops("nvnTextureBuilderSetSwizzle", {builder, 2, 3, 4, 6}),
              "[nvn] nvnTextureBuilderSetSwizzle: swizzle 6");
    Call("nvnTextureBuilderSetTarget", {builder, 4});
    Call("nvnTextureBuilderSetLevels", {builder, 2});
    Call("nvnTextureBuilderSetSize3D", {builder, 16, 16, 6});
    Call("nvnTextureViewSetDefaults", {view});
    // Levels and layers past the texture's end are the texture's last.
    Call("nvnTextureViewSetLevels", {view, 1, 7});
    Call("nvnTextureViewSetLayers", {view, 4, 6});
    Call("nvnTextureViewSetTarget", {view, 4});
    Call("nvnTexturePoolRegisterTexture", {textures, 260, array, view});
    EXPECT_EQ(
        registered.at(260).view,
        (biwa::gpu::ViewDesc{.type = ViewType::k2DArray, .base_level = 1, .levels = 1, .base_layer = 4, .layers = 2}));
    Call("nvnTextureViewSetFormat", {view, 56});
    EXPECT_EQ(Stops("nvnTexturePoolRegisterTexture", {textures, 260, array, view}),
              "[nvn] nvnTexturePoolRegisterTexture: a view of a texture in format 37 as format 56");
    // A depth-stencil texture seen through its depth, or its stencil (depth-stencil mode 1); a
    // colour texture has no stencil to see.
    const std::uint64_t depth = Texture(device, pool, At(0xE00), 0x3400, 53);  // DEPTH24_STENCIL8
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTexturePoolRegisterTexture", {textures, 261, depth, view});
    Call("nvnTextureViewSetDepthStencilMode", {view, 1});
    Call("nvnTexturePoolRegisterTexture", {textures, 262, depth, view});
    EXPECT_FALSE(registered.at(261).view.stencil);
    EXPECT_TRUE(registered.at(262).view.stencil);
    EXPECT_EQ(Stops("nvnTexturePoolRegisterTexture", {textures, 263, texture, view}),
              "[nvn] nvnTexturePoolRegisterTexture: depth-stencil mode 1 of a texture in format 37");

    const std::uint64_t sampler_builder = At(0xC00);
    Call("nvnSamplerBuilderSetDevice", {sampler_builder, device});
    Call("nvnSamplerBuilderSetDefaults", {sampler_builder});
    Call("nvnSamplerBuilderSetMinMagFilter", {sampler_builder, 3, 0});  // LINEAR_MIPMAP_NEAREST, NEAREST
    Call("nvnSamplerBuilderSetWrapMode",
         {sampler_builder, 7, 6, 3});  // CLAMP_TO_EDGE, MIRRORED_REPEAT, MIRROR_CLAMP_TO_EDGE
    const std::uint64_t sampler = At(0xC80);
    ASSERT_EQ(Call("nvnSamplerInitialize", {sampler, sampler_builder}), 1U);
    const std::uint64_t samplers = At(0xD00);
    ASSERT_EQ(Call("nvnSamplerPoolInitialize", {samplers, pool, 0x2600, 8}), 1U);
    Call("nvnSamplerPoolRegisterSampler", {samplers, 3, sampler});
    const biwa::gpu::SamplerDesc& filtering =
        nvn_->state().Get<nvn::DescriptorPool>(nvn::Kind::kSamplerPool, samplers, "test").registered.at(3).sampler;
    EXPECT_EQ(filtering.min, biwa::gpu::Filter::kLinear);
    EXPECT_EQ(filtering.mag, biwa::gpu::Filter::kNearest);
    EXPECT_EQ(filtering.mip, biwa::gpu::Filter::kNearest);
    EXPECT_EQ(filtering.wrap, (std::array{biwa::gpu::Wrap::kClampToEdge, biwa::gpu::Wrap::kMirroredRepeat,
                                          biwa::gpu::Wrap::kMirrorClampToEdge}));
    // A shadow sampler: COMPARE_R_TO_TEXTURE with LESS (NVN's 2, one past Vulkan's).
    Call("nvnSamplerBuilderSetCompare", {sampler_builder, 1, 2});
    const std::uint64_t shadow = At(0xD80);
    ASSERT_EQ(Call("nvnSamplerInitialize", {shadow, sampler_builder}), 1U);
    Call("nvnSamplerPoolRegisterSampler", {samplers, 5, shadow});
    EXPECT_EQ(nvn_->state()
                  .Get<nvn::DescriptorPool>(nvn::Kind::kSamplerPool, samplers, "test")
                  .registered.at(5)
                  .sampler.compare,
              biwa::gpu::CompareOp::kLess);
    EXPECT_FALSE(filtering.compare);
    Call("nvnSamplerBuilderSetCompare", {sampler_builder, 1, 9});
    ASSERT_EQ(Call("nvnSamplerInitialize", {shadow, sampler_builder}), 1U);
    EXPECT_EQ(Stops("nvnSamplerPoolRegisterSampler", {samplers, 5, shadow}),
              "[nvn] nvnSamplerPoolRegisterSampler: compare mode 1 with function 9");
    Call("nvnSamplerBuilderSetCompare", {sampler_builder, 0, 4});
    Call("nvnSamplerBuilderSetWrapMode", {sampler_builder, 0, 0, 0});  // GL's CLAMP
    const std::uint64_t clamping = At(0xCC0);
    ASSERT_EQ(Call("nvnSamplerInitialize", {clamping, sampler_builder}), 1U);
    EXPECT_EQ(Stops("nvnSamplerPoolRegisterSampler", {samplers, 4, clamping}),
              "[nvn] nvnSamplerPoolRegisterSampler: wrap mode 0 is not handled yet");

    const std::uint64_t commands = At(0x200);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t handle = Call("nvnDeviceGetTextureHandle", {device, 258, 3});
    EXPECT_EQ(Stops("nvnCommandBufferBindTexture", {commands, 1, 2, handle}),
              "[nvn] nvnCommandBufferBindTexture: a handle with no texture pool set");
    Call("nvnCommandBufferSetTexturePool", {commands, textures});
    Call("nvnCommandBufferSetSamplerPool", {commands, samplers});
    Call("nvnCommandBufferBindTexture", {commands, 1, 2, handle});
    const std::uint64_t handles = At(0x300);
    sem_write(handles, 8, Call("nvnDeviceGetTextureHandle", {device, 256, 3}));
    sem_write(handles + 8, 8, Call("nvnDeviceGetTextureHandle", {device, 259, 3}));
    Call("nvnCommandBufferBindTextures", {commands, 0, 30, 2, handles});
    EXPECT_EQ(Stops("nvnCommandBufferBindTexture", {commands, 1, 2, Call("nvnDeviceGetTextureHandle", {device, 9, 3})}),
              "[nvn] nvnCommandBufferBindTexture: texture ID 9 is not registered");
    const std::uint64_t list = Call("nvnCommandBufferEndRecording", {commands});
    const std::vector<biwa::gpu::Command>& recorded = nvn_->state().lists.at(list)->commands;
    ASSERT_EQ(recorded.size(), 3U);
    const auto& cube = std::get<biwa::gpu::BindTexture>(recorded[0]);
    EXPECT_EQ(cube.stage, biwa::gpu::Stage::kFragment);
    EXPECT_EQ(cube.index, 2U);
    EXPECT_EQ(cube.texture, GpuTexture(array));
    EXPECT_EQ(cube.view.type, ViewType::kCube);
    EXPECT_EQ(cube.sampler.min, biwa::gpu::Filter::kLinear);
    EXPECT_EQ(std::get<biwa::gpu::BindTexture>(recorded[1]).index, 30U);
    EXPECT_EQ(std::get<biwa::gpu::BindTexture>(recorded[1]).stage, biwa::gpu::Stage::kVertex);
    EXPECT_EQ(std::get<biwa::gpu::BindTexture>(recorded[2]).view.base_layer, 4U);

    // A command buffer that sets no pools reads the pools set last, while each is the only pool of
    // its kind (as one called from another that set them, or run after it, would).
    const std::uint64_t called = At(0x280);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {called, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {called});
    Call("nvnCommandBufferBindTexture", {called, 1, 2, handle});
    const std::vector<biwa::gpu::Command>& bound =
        nvn_->state().lists.at(Call("nvnCommandBufferEndRecording", {called}))->commands;
    ASSERT_EQ(bound.size(), 1U);
    EXPECT_EQ(std::get<biwa::gpu::BindTexture>(bound[0]).texture, GpuTexture(array));
    EXPECT_EQ(std::get<biwa::gpu::BindTexture>(bound[0]).view.type, ViewType::kCube);
    ASSERT_EQ(Call("nvnTexturePoolInitialize", {At(0x180), pool, 0x3C00, 8}), 1U);
    Call("nvnCommandBufferBeginRecording", {called});
    EXPECT_EQ(Stops("nvnCommandBufferBindTexture", {called, 1, 2, handle}),
              "[nvn] nvnCommandBufferBindTexture: a handle with no texture pool set in its command buffer, of 2 "
              "texture pools");
}

// Images: a texture made with NVN_TEXTURE_FLAGS_IMAGE may be one, registered as an image or as a
// texture alike, as its view sees it (here one level of one layer); its handle is its ID, and
// binding it records the texture from the command buffer's texture pool. A texture made without
// the flag is not bound as an image.
TEST_F(NvnTest, RegistersAndBindsImages) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t plain = Texture(device, pool, At(0xA00), 0x3000);
    EXPECT_FALSE(GpuTexture(plain)->desc().storage);
    const std::uint64_t builder = At(0x880);
    Call("nvnTextureBuilderSetDevice", {builder, device});
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetFlags", {builder, 0x4});  // IMAGE
    Call("nvnTextureBuilderSetTarget", {builder, 4});
    Call("nvnTextureBuilderSetFormat", {builder, 37});
    Call("nvnTextureBuilderSetSize3D", {builder, 16, 16, 6});
    Call("nvnTextureBuilderSetLevels", {builder, 2});
    Call("nvnTextureBuilderSetStorage", {builder, pool, 0});
    const std::uint64_t texture = At(0xB00);
    ASSERT_EQ(Call("nvnTextureInitialize", {texture, builder}), 1U);
    EXPECT_TRUE(GpuTexture(texture)->desc().storage);

    const std::uint64_t textures = At(0x100);
    ASSERT_EQ(Call("nvnTexturePoolInitialize", {textures, pool, 0, 300}), 1U);
    const std::uint64_t view = At(0x400);
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTextureViewSetTarget", {view, 1});
    Call("nvnTextureViewSetLevels", {view, 1, 1});
    Call("nvnTextureViewSetLayers", {view, 3, 1});
    Call("nvnTexturePoolRegisterTexture", {textures, 259, texture, 0});
    Call("nvnTexturePoolRegisterImage", {textures, 260, texture, view});
    Call("nvnTexturePoolRegisterTexture", {textures, 262, plain, 0});
    const auto& descriptors = nvn_->state().Get<nvn::DescriptorPool>(nvn::Kind::kTexturePool, textures, "test");
    EXPECT_EQ(descriptors.registered.at(259).view.type, biwa::gpu::ViewType::k2DArray);
    EXPECT_EQ(descriptors.registered.at(260).texture, GpuTexture(texture));
    EXPECT_EQ(descriptors.registered.at(260).view,
              (biwa::gpu::ViewDesc{.type = biwa::gpu::ViewType::k2D, .base_level = 1, .levels = 1, .base_layer = 3}));
    EXPECT_EQ(Stops("nvnTexturePoolRegisterImage", {textures, 261, plain, 0}),
              "[nvn] nvnTexturePoolRegisterImage: a texture made without NVN_TEXTURE_FLAGS_IMAGE");
    EXPECT_EQ(Stops("nvnTexturePoolRegisterImage", {textures, 300, texture, view}),
              "[nvn] nvnTexturePoolRegisterImage: ID 300 of a pool of 300 descriptors");

    const std::uint64_t commands = At(0x200);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t handle = Call("nvnDeviceGetImageHandle", {device, 260});
    EXPECT_EQ(handle, 260U);
    EXPECT_EQ(Stops("nvnCommandBufferBindImage", {commands, 5, 0, handle}),
              "[nvn] nvnCommandBufferBindImage: a handle with no texture pool set");
    Call("nvnCommandBufferSetTexturePool", {commands, textures});
    Call("nvnCommandBufferBindImage", {commands, 5, 0, handle});
    const std::uint64_t handles = At(0x300);
    sem_write(handles, 8, 0);  // unbinds
    sem_write(handles + 8, 8, handle);
    Call("nvnCommandBufferBindImages", {commands, 1, 6, 2, handles});
    Call("nvnCommandBufferBindImage", {commands, 5, 1, Call("nvnDeviceGetImageHandle", {device, 259})});
    EXPECT_EQ(Stops("nvnCommandBufferBindImage", {commands, 5, 0, 258}),
              "[nvn] nvnCommandBufferBindImage: image ID 0x102 is not registered");
    EXPECT_EQ(Stops("nvnCommandBufferBindImage", {commands, 5, 0, 262}),
              "[nvn] nvnCommandBufferBindImage: ID 0x106 is a texture made without NVN_TEXTURE_FLAGS_IMAGE");
    EXPECT_EQ(Stops("nvnCommandBufferBindImage", {commands, 5, 8, handle}),
              "[nvn] nvnCommandBufferBindImage: image 8 of stage 5");
    EXPECT_EQ(Stops("nvnCommandBufferBindImages", {commands, 5, 7, 2, handles}),
              "[nvn] nvnCommandBufferBindImages: 2 images from 7");
    const std::uint64_t list = Call("nvnCommandBufferEndRecording", {commands});
    const std::vector<biwa::gpu::Command>& recorded = nvn_->state().lists.at(list)->commands;
    ASSERT_EQ(recorded.size(), 4U);
    const auto& bound = std::get<biwa::gpu::BindImage>(recorded[0]);
    EXPECT_EQ(bound.stage, biwa::gpu::Stage::kCompute);
    EXPECT_EQ(bound.index, 0U);
    EXPECT_EQ(bound.texture, GpuTexture(texture));
    EXPECT_EQ(bound.view.base_layer, 3U);
    const auto& unbound = std::get<biwa::gpu::BindImage>(recorded[1]);
    EXPECT_EQ(unbound.stage, biwa::gpu::Stage::kFragment);
    EXPECT_EQ(unbound.index, 6U);
    EXPECT_EQ(unbound.texture, nullptr);
    EXPECT_EQ(std::get<biwa::gpu::BindImage>(recorded[2]).index, 7U);
    const auto& as_texture = std::get<biwa::gpu::BindImage>(recorded[3]);  // registered as a texture
    EXPECT_EQ(as_texture.texture, GpuTexture(texture));
    EXPECT_EQ(as_texture.view.type, biwa::gpu::ViewType::k2DArray);
}

// A 3D texture is one layer of slices, registered and bound as 3D only, a texture or an image.
TEST_F(NvnTest, RegistersAndBinds3DTextures) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t builder = At(0x880);
    Call("nvnTextureBuilderSetDevice", {builder, device});
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetFlags", {builder, 0x4});  // IMAGE
    Call("nvnTextureBuilderSetTarget", {builder, 2});   // 3D
    Call("nvnTextureBuilderSetFormat", {builder, 37});
    Call("nvnTextureBuilderSetSize3D", {builder, 16, 16, 4});
    Call("nvnTextureBuilderSetStorage", {builder, pool, 0});
    EXPECT_EQ(Call("nvnTextureBuilderGetStorageSize", {builder}), 0x1000U);  // one block 2 GOBs high, 4 deep
    const std::uint64_t texture = At(0xB00);
    ASSERT_EQ(Call("nvnTextureInitialize", {texture, builder}), 1U);
    const biwa::gpu::TextureDesc& desc = GpuTexture(texture)->desc();
    EXPECT_EQ(desc.layers, 1U);
    EXPECT_EQ(desc.depth, 4U);
    const std::optional<biwa::gpu::TextureStorage>& storage = GpuTexture(texture)->storage();
    ASSERT_TRUE(storage.has_value());
    if (!storage) {
        return;
    }
    const biwa::gpu::BlockLinear& layout = storage->layout;
    EXPECT_EQ(layout.depth, 4U);
    EXPECT_EQ(layout.block_height, 1U);
    EXPECT_EQ(layout.block_depth, 2U);

    const std::uint64_t textures = At(0x100);
    ASSERT_EQ(Call("nvnTexturePoolInitialize", {textures, pool, 0, 300}), 1U);
    Call("nvnTexturePoolRegisterTexture", {textures, 259, texture, 0});
    Call("nvnTexturePoolRegisterImage", {textures, 260, texture, 0});
    const auto& descriptors = nvn_->state().Get<nvn::DescriptorPool>(nvn::Kind::kTexturePool, textures, "test");
    EXPECT_EQ(descriptors.registered.at(259).view,
              (biwa::gpu::ViewDesc{.type = biwa::gpu::ViewType::k3D, .levels = 1}));
    EXPECT_EQ(descriptors.registered.at(260).view,
              (biwa::gpu::ViewDesc{.type = biwa::gpu::ViewType::k3D, .levels = 1}));
    const std::uint64_t view = At(0x400);
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTextureViewSetTarget", {view, 1});  // 2D
    EXPECT_EQ(Stops("nvnTexturePoolRegisterTexture", {textures, 261, texture, view}),
              "[nvn] nvnTexturePoolRegisterTexture: a texture of target 2 seen as target 1");
}

// The CPU writes texels into a texture's storage, tiled as the GPU reads them: a region of a 2D
// texture, rows packed or strided, and the slices of a 3D one.
TEST_F(NvnTest, WritesTexelsIntoTexturesStorage) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t texture = Texture(device, pool, At(0xA00), 0);
    const auto* const storage = static_cast<const std::byte*>(sem_host(kPoolStorage));
    const auto texels = [&](std::uint64_t object, std::uint32_t slices) {
        const auto& gpu = *GpuTexture(object)->storage();
        const biwa::gpu::Layout layout = biwa::gpu::LayoutOf(gpu.layout);
        std::vector<std::uint32_t> out(std::size_t{gpu.layout.width} * gpu.layout.height * slices);
        EXPECT_TRUE(biwa::gpu::Untile(gpu.layout, layout, 0, 0, std::span(storage + gpu.offset, layout.size),
                                      std::as_writable_bytes(std::span(out))));
        return out;
    };
    const std::uint64_t region = At(0xB80);
    const auto set_region = [&](std::int32_t x, std::int32_t y, std::int32_t z, std::int32_t w, std::int32_t h,
                                std::int32_t d) {
        const std::array values{x, y, z, w, h, d};
        for (std::size_t i = 0; i < values.size(); ++i) {
            sem_write(region + (4 * i), 4, static_cast<std::uint32_t>(values.at(i)));
        }
    };
    const std::uint64_t data = At(0xC00);
    for (std::uint64_t i = 0; i < 0x80; ++i) {
        sem_write(data + (4 * i), 4, 0x100 + i);
    }

    // 8 x 3 texels at (4, 2), packed: rows of 32 bytes.
    set_region(4, 2, 0, 8, 3, 1);
    Call("nvnTextureWriteTexels", {texture, 0, region, data});
    Call("nvnTextureFlushTexels", {texture, 0, region});  // the storage is seen as written
    std::vector<std::uint32_t> written = texels(texture, 1);
    for (std::uint32_t y = 0; y < 8; ++y) {
        for (std::uint32_t x = 0; x < 16; ++x) {
            const bool inside = x >= 4 && x < 12 && y >= 2 && y < 5;
            EXPECT_EQ(written[(y * 16) + x], inside ? 0x100 + ((y - 2) * 8) + (x - 4) : 0U) << x << ", " << y;
        }
    }
    // Two rows 64 bytes apart, of 4 texels each.
    set_region(0, 6, 0, 4, 2, 1);
    Call("nvnTextureWriteTexelsStrided", {texture, 0, region, data, 0x40, 0});
    written = texels(texture, 1);
    EXPECT_EQ(written[(6 * 16) + 3], 0x103U);
    EXPECT_EQ(written[(7 * 16) + 0], 0x110U);
    EXPECT_EQ(Stops("nvnTextureWriteTexelsStrided", {texture, 0, region, data, 8, 0}),
              "[nvn] nvnTextureWriteTexelsStrided: rows of 0x10 bytes 0x8 apart, in images 0x10 apart");
    set_region(12, 0, 0, 8, 1, 1);
    EXPECT_EQ(Stops("nvnTextureWriteTexels", {texture, 0, region, data}),
              "[nvn] nvnTextureWriteTexels: a region of 8 x 1 x 1 at (12, 0, 0) of level 0, layer 0 of a texture of "
              "16 x 8 x 1");

    // A 3D texture's slices, image after image: 4 x 4 x 4 texels from the pool's end.
    const std::uint64_t builder = At(0x880);
    Call("nvnTextureBuilderSetDevice", {builder, device});
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetTarget", {builder, 2});  // 3D
    Call("nvnTextureBuilderSetFormat", {builder, 37});
    Call("nvnTextureBuilderSetSize3D", {builder, 4, 4, 4});
    Call("nvnTextureBuilderSetStorage", {builder, pool, 0x1000});
    const std::uint64_t volume = At(0xB00);
    ASSERT_EQ(Call("nvnTextureInitialize", {volume, builder}), 1U);
    set_region(0, 0, 0, 4, 4, 4);
    Call("nvnTextureWriteTexels", {volume, 0, region, data});
    written = texels(volume, 4);
    for (std::uint32_t i = 0; i < 64; ++i) {
        EXPECT_EQ(written[i], 0x100 + i) << i;
    }
    set_region(0, 0, 3, 4, 4, 2);
    EXPECT_EQ(Stops("nvnTextureWriteTexels", {volume, 0, region, data}),
              "[nvn] nvnTextureWriteTexels: a region of 4 x 4 x 2 at (0, 0, 3) of level 0, layer 0 of a texture of "
              "4 x 4 x 4");
}

// A linear texture: rows a stride apart, sized by it, the GPU's texture told the stride; the CPU's
// texels go into its rows. The stride must hold a row and be aligned as the device reports; linear
// render targets and linear textures of other targets or more levels stop.
TEST_F(NvnTest, LaysLinearTexturesOutInRows) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t builder = At(0x880);
    Call("nvnTextureBuilderSetDevice", {builder, device});
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetFlags", {builder, 0x14});  // LINEAR, IMAGE
    Call("nvnTextureBuilderSetFormat", {builder, 1});    // R8
    Call("nvnTextureBuilderSetSize2D", {builder, 40, 10});
    Call("nvnTextureBuilderSetStride", {builder, 0x40});
    EXPECT_EQ(Call("nvnTextureBuilderGetStride", {builder}), 0x40U);
    Call("nvnTextureBuilderSetStorage", {builder, pool, 0x1000});
    EXPECT_EQ(Call("nvnTextureBuilderGetStorageSize", {builder}), 0x400U);  // 10 rows of 0x40, aligned
    const std::uint64_t texture = At(0xB00);
    ASSERT_EQ(Call("nvnTextureInitialize", {texture, builder}), 1U);
    const std::optional<biwa::gpu::TextureStorage>& storage = GpuTexture(texture)->storage();
    ASSERT_TRUE(storage.has_value());
    if (!storage) {
        return;
    }
    EXPECT_EQ(storage->pitch, 0x40U);
    EXPECT_EQ(storage->offset, 0x1000U);
    const biwa::Result<nvn::TextureFacts> facts = nvn::TextureFactsOf(*nvn_, texture);
    ASSERT_TRUE(facts) << facts.error();
    EXPECT_EQ(facts->storage, kPoolStorage + 0x1000);
    EXPECT_EQ(facts->pitch, 0x40U);
    EXPECT_EQ(facts->room, kPoolSize - 0x1000);

    // 3 x 2 texels at (5, 4), from rows 3 bytes apart: each row at its place in its row.
    const std::uint64_t region = At(0xB80);
    const std::array<std::int32_t, 6> box{5, 4, 0, 3, 2, 1};
    for (std::size_t i = 0; i < box.size(); ++i) {
        sem_write(region + (4 * i), 4, static_cast<std::uint32_t>(box.at(i)));
    }
    const std::uint64_t data = At(0xC00);
    sem_write(data, 8, 0x0000'0605'0403'0201ULL);
    Call("nvnTextureWriteTexels", {texture, 0, region, data});
    std::array<std::uint8_t, 0x280> bytes{};
    std::memcpy(bytes.data(), sem_host(kPoolStorage + 0x1000), bytes.size());
    EXPECT_EQ(bytes[(4 * 0x40) + 5], 1);
    EXPECT_EQ(bytes[(4 * 0x40) + 7], 3);
    EXPECT_EQ(bytes[(5 * 0x40) + 5], 4);
    EXPECT_EQ(bytes[(5 * 0x40) + 7], 6);
    EXPECT_EQ(bytes[(4 * 0x40) + 8], 0);
    const std::array<std::int32_t, 6> past{38, 0, 0, 3, 1, 1};
    for (std::size_t i = 0; i < past.size(); ++i) {
        sem_write(region + (4 * i), 4, static_cast<std::uint32_t>(past.at(i)));
    }
    EXPECT_EQ(Stops("nvnTextureWriteTexels", {texture, 0, region, data}),
              "[nvn] nvnTextureWriteTexels: a region of 3 x 1 x 1 at (38, 0, 0) of level 0, layer 0 of a texture of "
              "40 x 10 x 1");

    Call("nvnTextureBuilderSetStride", {builder, 0x20});  // shorter than a row
    EXPECT_EQ(Stops("nvnTextureBuilderGetStorageSize", {builder}),
              "[nvn] nvnTextureBuilderGetStorageSize: a linear texture of target 1, 1 levels, 40 x 10 of format 1, "
              "stride 0x20");
    Call("nvnTextureBuilderSetStride", {builder, 0x50});  // not aligned to 32
    EXPECT_EQ(Stops("nvnTextureBuilderGetStorageSize", {builder}),
              "[nvn] nvnTextureBuilderGetStorageSize: a linear texture of target 1, 1 levels, 40 x 10 of format 1, "
              "stride 0x50");
    Call("nvnTextureBuilderSetFlags", {builder, 0x50});  // LINEAR, LINEAR_RENDER_TARGET
    EXPECT_EQ(Stops("nvnTextureBuilderGetStorageSize", {builder}),
              "[nvn] nvnTextureBuilderGetStorageSize: linear render targets are not drawn to yet");
}

// ZCull, which Biwa does not do: a texture's ZCull data is a page, and saving and restoring it
// records nothing.
TEST_F(NvnTest, KeepsNoZCullData) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t texture = Texture(device, pool, At(0xA00), 0, 53);  // DEPTH24_STENCIL8
    EXPECT_EQ(Call("nvnTextureGetZCullStorageSize", {texture}), 0x1000U);
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    EXPECT_EQ(Stops("nvnCommandBufferSaveZCullData", {commands, kPoolStorage, 0x1000}),
              "[nvn] nvnCommandBufferSaveZCullData: the command buffer is not recording");
    Call("nvnCommandBufferBeginRecording", {commands});
    Call("nvnCommandBufferSaveZCullData", {commands, kPoolStorage, 0x1000});
    Call("nvnCommandBufferRestoreZCullData", {commands, kPoolStorage, 0x1000});
    const std::uint64_t list = Call("nvnCommandBufferEndRecording", {commands});
    EXPECT_TRUE(nvn_->state().lists.at(list)->commands.empty());
}

TEST_F(NvnTest, StopsAtRecordingItDoesNotHandleYet) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t texture = Texture(device, pool, At(0xA00), 0);
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    sem_write(At(0x200), 8, texture);
    sem_write(At(0x208), 8, 0);
    EXPECT_EQ(Stops("nvnCommandBufferSetRenderTargets", {commands, 1, At(0x200), 0, texture, 0}),
              "[nvn] nvnCommandBufferSetRenderTargets: a depth target in format 37, not a depth-stencil one");
    // Views: one that selects the whole texture (none, nothing set, or every setting the texture's own,
    // as the SDK's graphics library fills them in) is the texture; one that selects part stops.
    const std::uint64_t view = At(0x400);
    Call("nvnTextureViewSetDefaults", {view});
    sem_write(At(0x210), 8, view);
    Call("nvnCommandBufferSetRenderTargets", {commands, 1, At(0x200), At(0x210), 0, 0});
    Call("nvnTextureViewSetLevels", {view, 0, 1});
    Call("nvnTextureViewSetLayers", {view, 0, 1});
    Call("nvnTextureViewSetFormat", {view, 37});
    Call("nvnTextureViewSetSwizzle", {view, 2, 3, 4, 5});
    Call("nvnTextureViewSetDepthStencilMode", {view, 0});
    Call("nvnTextureViewSetTarget", {view, 1});
    Call("nvnCommandBufferSetRenderTargets", {commands, 1, At(0x200), At(0x210), 0, 0});
    Call("nvnTextureViewSetFormat", {view, 56});
    EXPECT_EQ(Stops("nvnCommandBufferSetRenderTargets", {commands, 1, At(0x200), At(0x210), 0, 0}),
              "[nvn] nvnCommandBufferSetRenderTargets: texture views that select part of a texture are not handled "
              "yet (levels 0+1, layers 0+1, format 56, swizzle 2 3 4 5, depth-stencil mode 0, target 1)");
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTextureViewSetLevels", {view, 1, 1});
    EXPECT_EQ(Stops("nvnCommandBufferSetRenderTargets", {commands, 1, At(0x200), At(0x210), 0, 0}),
              "[nvn] nvnCommandBufferSetRenderTargets: texture views that select part of a texture are not handled "
              "yet (levels 1+1)");
    EXPECT_EQ(Stops("nvnTexturePoolRegisterTexture", {kPoolStorage, 300, texture, view}),  // checked first
              "[nvn] nvnTexturePoolRegisterTexture: a view of levels 1+1, layers 0+1 of a texture of 1 levels and 1 "
              "layers");
    // A swizzle selects the whole texture, but a render target's stops.
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTextureViewSetSwizzle", {view, 2, 3, 0, 1});  // R, G, ZERO, ONE
    EXPECT_EQ(Stops("nvnCommandBufferSetRenderTargets", {commands, 1, At(0x200), At(0x210), 0, 0}),
              "[nvn] nvnCommandBufferSetRenderTargets: render targets with a swizzle are not handled yet (swizzle "
              "2 3 0 1)");
    EXPECT_EQ(Stops("nvnCommandBufferSetRenderTargets", {commands, 2, At(0x200), 0, 0, 0}),
              "[nvn] nvnCommandBufferSetRenderTargets: colour target 1 is none, which is not handled yet");
    EXPECT_EQ(Stops("nvnCommandBufferSetRenderTargets", {commands, 9, At(0x200), 0, 0, 0}),
              "[nvn] nvnCommandBufferSetRenderTargets: 9 colour targets");
    EXPECT_EQ(Stops("nvnCommandBufferUpdateUniformBuffer", {commands, kPoolStorage, 0x100, 0xF0, 0x20, At(0x300)}),
              "[nvn] nvnCommandBufferUpdateUniformBuffer: 0x20 bytes at 0xf0 of a uniform buffer of 0x100 bytes");
    EXPECT_EQ(Stops("nvnCommandBufferUpdateUniformBuffer",
                    {commands, kPoolStorage + kPoolSize - 0x10, 0x100, 0, 0x20, At(0x300)}),
              std::format("[nvn] nvnCommandBufferUpdateUniformBuffer: 0x20 bytes at GPU address {:#x}, which no memory "
                          "pool holds",
                          kPoolStorage + kPoolSize - 0x10));

    // A pool over another's memory.
    const std::uint64_t builder = At(0x800);
    Call("nvnMemoryPoolBuilderSetStorage", {builder, kPoolStorage + kPoolSize - kPageSize, kPageSize});
    EXPECT_EQ(Stops("nvnMemoryPoolInitialize", {At(0x640), builder}),
              std::format("[nvn] nvnMemoryPoolInitialize: storage at {:#x} overlaps the memory pool at {:#x}",
                          kPoolStorage + kPoolSize - kPageSize, kPoolStorage));
    Call("nvnMemoryPoolBuilderSetStorage", {builder, kPoolStorage - kPageSize, 2 * kPageSize});
    EXPECT_EQ(Stops("nvnMemoryPoolInitialize", {At(0x640), builder}),
              std::format("[nvn] nvnMemoryPoolInitialize: storage at {:#x} overlaps the memory pool at {:#x}",
                          kPoolStorage - kPageSize, kPoolStorage));
    Call("nvnMemoryPoolBuilderSetStorage", {builder, kPoolStorage - kPageSize, kPageSize});
    EXPECT_EQ(Call("nvnMemoryPoolInitialize", {At(0x640), builder}), 1U);  // just below it
}

// Queues and syncs before anything is submitted, and what they refuse; none of it needs a device.
// A movie's frame in a linear R8 texture: the NV12 planes in its memory, its pitch apart, the chroma
// below the luma, past the texture's own rows if need be; a frame that does not fit its pool is
// refused.
TEST_F(NvnTest, ShowsAMoviesFrameInALinearTexturesMemory) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t builder = At(0x880);
    Call("nvnTextureBuilderSetDevice", {builder, device});
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetFlags", {builder, 0x10});  // LINEAR
    Call("nvnTextureBuilderSetFormat", {builder, 1});    // R8
    Call("nvnTextureBuilderSetSize2D", {builder, 64, 48});
    Call("nvnTextureBuilderSetStride", {builder, 0x80});
    Call("nvnTextureBuilderSetStorage", {builder, pool, 0x1000});
    const std::uint64_t texture = At(0xB00);
    ASSERT_EQ(Call("nvnTextureInitialize", {texture, builder}), 1U);

    biwa::rt::video::Frame frame{.width = 64, .height = 48, .stride = 64};
    frame.nv12.resize(std::size_t{64} * 72);
    for (std::size_t row = 0; row < 72; ++row) {
        std::fill_n(frame.nv12.begin() + static_cast<std::ptrdiff_t>(row * 64), 64, static_cast<std::byte>(row));
    }
    const biwa::Result<std::uint32_t> stride = biwa::rt::movie::ShowInGameTexture(texture, frame);
    ASSERT_TRUE(stride) << stride.error();
    EXPECT_EQ(*stride, 0x80U);
    const auto* const bytes = static_cast<const std::uint8_t*>(sem_host(kPoolStorage + 0x1000));
    EXPECT_EQ(bytes[(5 * 0x80) + 63], 5);
    EXPECT_EQ(bytes[(5 * 0x80) + 64], 0);   // the pitch's rest untouched
    EXPECT_EQ(bytes[(71 * 0x80) + 0], 71);  // the chroma's last row, below the texture's rows
    EXPECT_EQ(bytes[(72 * 0x80) + 0], 0);

    frame.height = 100;  // its 150 rows of 0x80 bytes do not fit in what is left of the pool
    frame.nv12.resize(std::size_t{64} * 150);
    const biwa::Result<std::uint32_t> refused = biwa::rt::movie::ShowInGameTexture(texture, frame);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code(), biwa::Errc::kInvalidArgument);
}

// A takeover's view of a game's texture, and its texels written on the GPU in submission order.
TEST_F(NvnTest, WritesTexelsIntoAGamesTexture) {
    const std::uint64_t device = Device();
    const std::uint64_t texture = Texture(device, MemoryPool(device), At(0x100), 0);
    const biwa::Result<nvn::TextureFacts> facts = nvn::TextureFactsOf(*nvn_, texture);
    ASSERT_TRUE(facts) << facts.error();
    EXPECT_EQ(facts->desc.width, 16U);
    EXPECT_EQ(facts->desc.height, 8U);
    EXPECT_EQ(facts->desc.format, biwa::gpu::Format::kRgba8Unorm);
    EXPECT_EQ(facts->storage, kPoolStorage);
    EXPECT_EQ(facts->pitch, 0U);  // block-linear
    EXPECT_EQ(facts->room, kPoolSize);
    const biwa::Result<nvn::TextureFacts> none = nvn::TextureFactsOf(*nvn_, At(0x200));
    ASSERT_FALSE(none);
    EXPECT_EQ(none.error().code(), biwa::Errc::kNotFound);

    std::vector<std::byte> texels(std::size_t{6} * 2 * 4);
    for (std::size_t i = 0; i < texels.size(); ++i) {
        texels[i] = static_cast<std::byte>(i);
    }
    const biwa::Status too_big = nvn::WriteTexture(*nvn_, texture, texels, 6, 17, 2);
    ASSERT_FALSE(too_big);
    EXPECT_EQ(too_big.error().code(), biwa::Errc::kInvalidArgument);
    biwa::gpu::Device* gpu = nvn_->state().GpuIfAny();
    if (gpu == nullptr) {
        GTEST_SKIP() << "no Vulkan device";
    }
    // 4 x 2 texels of rows of 6.
    ASSERT_TRUE(nvn::WriteTexture(*nvn_, texture, texels, 6, 4, 2));
    auto pool = std::make_shared<biwa::gpu::Pool>(std::size_t{4} * 2 * 4);
    const std::vector<std::shared_ptr<const biwa::gpu::CommandList>> lists = {
        std::make_shared<const biwa::gpu::CommandList>(
            biwa::gpu::CommandList{.commands = {biwa::gpu::CopyTextureToBuffer{
                                       .texture = GpuTexture(texture), .width = 4, .height = 2, .pool = pool}}})};
    ASSERT_TRUE(nvn_->state().submissions->Finish());
    const biwa::Result<std::uint64_t> number = gpu->Submit(lists);
    ASSERT_TRUE(number) << number.error();
    ASSERT_TRUE(gpu->WaitFor(*number, ~std::uint64_t{0}));
    const std::span<const std::byte> read = pool->storage();
    for (std::size_t y = 0; y < 2; ++y) {
        for (std::size_t x = 0; x < 16; ++x) {
            EXPECT_EQ(read[(y * 16) + x], texels[(y * 6 * 4) + x]) << y << " " << x;
        }
    }
}

TEST_F(NvnTest, FencesAndWaitsWithNothingSubmitted) {
    const std::uint64_t device = Device();
    const std::uint64_t builder = At(0x800);
    Call("nvnQueueBuilderSetDevice", {builder, device});
    Call("nvnQueueBuilderSetDefaults", {builder});
    const std::uint64_t queue = At(0x40);
    ASSERT_EQ(Call("nvnQueueInitialize", {queue, builder}), 1U);
    const std::uint64_t sync = At(0x80);
    ASSERT_EQ(Call("nvnSyncInitialize", {sync, device}), 1U);
    EXPECT_EQ(Stops("nvnSyncWait", {sync, 0}),
              "[nvn] nvnSyncWait: the sync was never fenced, so nothing would signal it");
    EXPECT_EQ(Stops("nvnQueueFenceSync", {queue, sync, 2, 0}),
              "[nvn] nvnQueueFenceSync: sync condition 2 is not known yet");
    Call("nvnQueueFenceSync", {queue, sync, 0, 1});
    EXPECT_EQ(Call("nvnSyncWait", {sync, ~std::uint64_t{0}}), 0U);  // already signalled
    Call("nvnQueueFlush", {queue});
    Call("nvnQueueFinish", {queue});
    EXPECT_EQ(nvn_->state().gpu, nullptr);  // nothing needed a device

    sem_write(At(0x200), 8, 0x77);
    EXPECT_EQ(Stops("nvnQueueSubmitCommands", {queue, 1, At(0x200)}),
              "[nvn] nvnQueueSubmitCommands: 0x77 is not a recorded command list");
}

TEST_F(NvnTest, KeepsACommandBuffersMemoryCallback) {
    const std::uint64_t device = Device();
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    EXPECT_EQ(Call("nvnCommandBufferGetMemoryCallback", {commands}), 0U);
    Call("nvnCommandBufferSetMemoryCallback", {commands, 0x1000'2340});
    Call("nvnCommandBufferSetMemoryCallbackData", {commands, At(0x300)});
    EXPECT_EQ(Call("nvnCommandBufferGetMemoryCallback", {commands}), 0x1000'2340U);
    EXPECT_EQ(Call("nvnCommandBufferGetMemoryCallbackData", {commands}), At(0x300));
    EXPECT_EQ(
        Stops("nvnCommandBufferSetMemoryCallback", {device, 0}),
        std::format("[nvn] nvnCommandBufferSetMemoryCallback: {:#x} is not an initialized NVNcommandBuffer", device));
}

TEST_F(NvnTest, StopsAtCopiesItDoesNotHandle) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t texture = Texture(device, pool, At(0xA00), 0);
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t region = At(0x300);
    const auto set_region = [&](std::array<std::int32_t, 6> values) {
        std::memcpy(sem_host(region), values.data(), sizeof values);
    };
    set_region({0, 0, 0, 16, 8, 1});
    const std::uint64_t destination = kPoolStorage + 0x1000;
    EXPECT_EQ(Stops("nvnCommandBufferCopyTextureToBuffer", {commands, texture, 0, region, destination, 1}),
              "[nvn] nvnCommandBufferCopyTextureToBuffer: copy flags (0x1) are not handled yet");
    set_region({1, 0, 0, 16, 8, 1});
    EXPECT_EQ(Stops("nvnCommandBufferCopyTextureToBuffer", {commands, texture, 0, region, destination, 0}),
              "[nvn] nvnCommandBufferCopyTextureToBuffer: a region of 16 x 8 x 1 at (1, 0, 0) of level 0 (16 x 8), "
              "from layer 0, of a texture of 1 levels and 1 layers");
    set_region({0, 0, 0, 16, 8, 2});
    EXPECT_EQ(Stops("nvnCommandBufferCopyTextureToBuffer", {commands, texture, 0, region, destination, 0}),
              "[nvn] nvnCommandBufferCopyTextureToBuffer: a region of 16 x 8 x 2 at (0, 0, 0) of level 0 (16 x 8), "
              "from layer 0, of a texture of 1 levels and 1 layers");
    set_region({0, 0, 0, 16, 8, 1});
    EXPECT_EQ(
        Stops("nvnCommandBufferCopyTextureToBuffer",
              {commands, texture, 0, region, kPoolStorage + kPoolSize - 0x100, 0}),
        std::format("[nvn] nvnCommandBufferCopyTextureToBuffer: 0x200 bytes at GPU address {:#x}, which no memory "
                    "pool holds",
                    kPoolStorage + kPoolSize - 0x100));
    Call("nvnCommandBufferCopyTextureToBuffer", {commands, texture, 0, region, destination, 0});
    Call("nvnCommandBufferBarrier", {commands, 0xFF});
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});
    const std::vector<biwa::gpu::Command>& list = nvn_->state().lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 2U);
    const auto& copy = std::get<biwa::gpu::CopyTextureToBuffer>(list[0]);
    EXPECT_EQ(copy.texture, GpuTexture(texture));
    EXPECT_EQ(copy.width, 16U);
    EXPECT_EQ(copy.height, 8U);
    EXPECT_EQ(copy.offset, 0x1000U);
    EXPECT_TRUE(std::holds_alternative<biwa::gpu::Barrier>(list[1]));
}

// The command buffer's copy strides place the buffer side's rows of the copies recorded after.
TEST_F(NvnTest, RecordsCopiesWithTheCommandBuffersRowStride) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t texture = Texture(device, pool, At(0xA00), 0);  // 16 x 8, RGBA8
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    EXPECT_EQ(Call("nvnCommandBufferGetCopyRowStride", {commands}), 0U);
    EXPECT_EQ(Call("nvnCommandBufferGetCopyImageStride", {commands}), 0U);
    Call("nvnCommandBufferSetCopyRowStride", {commands, 0x100});
    Call("nvnCommandBufferSetCopyImageStride", {commands, 0x1000});
    EXPECT_EQ(Call("nvnCommandBufferGetCopyRowStride", {commands}), 0x100U);
    EXPECT_EQ(Call("nvnCommandBufferGetCopyImageStride", {commands}), 0x1000U);
    const std::uint64_t region = At(0x300);
    const std::array<std::int32_t, 6> rectangle = {2, 1, 0, 8, 4, 1};
    std::memcpy(sem_host(region), rectangle.data(), sizeof rectangle);
    const std::uint64_t buffer = kPoolStorage + 0x1000;
    Call("nvnCommandBufferCopyBufferToTexture", {commands, buffer, texture, 0, region, 0});
    Call("nvnCommandBufferCopyTextureToBuffer", {commands, texture, 0, region, buffer + 0x800, 0});
    // Rows packed again; then strides that are not whole texels or are shorter than a row.
    Call("nvnCommandBufferSetCopyRowStride", {commands, 0});
    Call("nvnCommandBufferCopyTextureToBuffer", {commands, texture, 0, region, buffer, 0});
    Call("nvnCommandBufferSetCopyRowStride", {commands, 0x22});
    EXPECT_EQ(Stops("nvnCommandBufferCopyBufferToTexture", {commands, buffer, texture, 0, region, 0}),
              "[nvn] nvnCommandBufferCopyBufferToTexture: rows of 0x20 bytes 0x22 bytes apart, in texels of 4 bytes");
    Call("nvnCommandBufferSetCopyRowStride", {commands, 0x1C});
    EXPECT_EQ(Stops("nvnCommandBufferCopyTextureToBuffer", {commands, texture, 0, region, buffer, 0}),
              "[nvn] nvnCommandBufferCopyTextureToBuffer: rows of 0x20 bytes 0x1c bytes apart, in texels of 4 bytes");
    EXPECT_EQ(Stops("nvnCommandBufferSetCopyRowStride", {commands, static_cast<std::uint64_t>(-4)}),
              "[nvn] nvnCommandBufferSetCopyRowStride: a stride of -4");
    // The last row ends inside the pool: 3 rows of 0x100 and one of 0x20.
    Call("nvnCommandBufferSetCopyRowStride", {commands, 0x100});
    EXPECT_EQ(Stops("nvnCommandBufferCopyBufferToTexture",
                    {commands, kPoolStorage + kPoolSize - 0x31F, texture, 0, region, 0}),
              std::format("[nvn] nvnCommandBufferCopyBufferToTexture: 0x320 bytes at GPU address {:#x}, which no "
                          "memory pool holds",
                          kPoolStorage + kPoolSize - 0x31F));
    Call("nvnCommandBufferCopyBufferToTexture", {commands, kPoolStorage + kPoolSize - 0x320, texture, 0, region, 0});
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});
    const std::vector<biwa::gpu::Command>& list = nvn_->state().lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 4U);
    const auto& in = std::get<biwa::gpu::CopyBufferToTexture>(list[0]);
    EXPECT_EQ(in.texture, GpuTexture(texture));
    EXPECT_EQ(in.offset, 0x1000U);
    EXPECT_EQ(in.row_length, 0x40U);  // texels
    EXPECT_EQ(in.x, 2U);
    EXPECT_EQ(in.y, 1U);
    EXPECT_EQ(in.width, 8U);
    EXPECT_EQ(in.height, 4U);
    const auto& out = std::get<biwa::gpu::CopyTextureToBuffer>(list[1]);
    EXPECT_EQ(out.offset, 0x1800U);
    EXPECT_EQ(out.row_length, 0x40U);
    EXPECT_EQ(std::get<biwa::gpu::CopyTextureToBuffer>(list[2]).row_length, 0U);
    EXPECT_EQ(std::get<biwa::gpu::CopyBufferToTexture>(list[3]).offset, kPoolSize - 0x320);
}

// A view picks the level and first layer of a copy, the region's z a layer after it; a view's format
// of the same bytes a texel is no matter, one of other bytes or a depth-stencil mode stops.
TEST_F(NvnTest, RecordsCopiesOfAViewsLevelAndLayer) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t builder = At(0x880);
    Call("nvnTextureBuilderSetDevice", {builder, device});
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetTarget", {builder, 4});  // a 2D array
    Call("nvnTextureBuilderSetFormat", {builder, 37});
    Call("nvnTextureBuilderSetSize3D", {builder, 16, 8, 3});
    Call("nvnTextureBuilderSetLevels", {builder, 2});
    Call("nvnTextureBuilderSetStorage", {builder, pool, 0});
    const std::uint64_t texture = At(0xA00);
    ASSERT_EQ(Call("nvnTextureInitialize", {texture, builder}), 1U);
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t view = At(0x500);
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTextureViewSetLevels", {view, 1, 1});
    Call("nvnTextureViewSetLayers", {view, 1, 2});
    Call("nvnTextureViewSetFormat", {view, 56});  // RGBA8 sRGB: the same bytes
    const std::uint64_t region = At(0x300);
    const std::array<std::int32_t, 6> rectangle = {1, 2, 1, 7, 2, 1};  // layer 1 + 1, level 1 is 8 x 4
    std::memcpy(sem_host(region), rectangle.data(), sizeof rectangle);
    const std::uint64_t buffer = kPoolStorage + 0x1000;
    Call("nvnCommandBufferCopyTextureToBuffer", {commands, texture, view, region, buffer, 0});
    Call("nvnCommandBufferCopyBufferToTexture", {commands, buffer, texture, view, region, 0});
    // Between textures, as a blit: the same parts; a view must keep the texture's format there.
    EXPECT_NE(Stops("nvnCommandBufferCopyTextureToTexture", {commands, texture, view, region, texture, 0, region, 0})
                  .find("a view of format 56 on a texture of format 37"),
              std::string::npos);
    Call("nvnTextureViewSetFormat", {view, 37});
    Call("nvnCommandBufferCopyTextureToTexture", {commands, texture, view, region, texture, 0, region, 8});
    Call("nvnTextureViewSetFormat", {view, 56});
    // Past the level, past the layers, another format's bytes, a depth-stencil mode.
    const std::array<std::int32_t, 6> wide = {2, 0, 0, 7, 1, 1};
    std::memcpy(sem_host(region), wide.data(), sizeof wide);
    EXPECT_EQ(Stops("nvnCommandBufferCopyTextureToBuffer", {commands, texture, view, region, buffer, 0}),
              "[nvn] nvnCommandBufferCopyTextureToBuffer: a region of 7 x 1 x 1 at (2, 0, 0) of level 1 (8 x 4), from "
              "layer 1, of a texture of 2 levels and 3 layers");
    const std::array<std::int32_t, 6> deep = {0, 0, 2, 1, 1, 1};
    std::memcpy(sem_host(region), deep.data(), sizeof deep);
    EXPECT_NE(Stops("nvnCommandBufferCopyTextureToBuffer", {commands, texture, view, region, buffer, 0})
                  .find("from layer 1, of a texture of 2 levels and 3 layers"),
              std::string::npos);
    std::memcpy(sem_host(region), rectangle.data(), sizeof rectangle);
    Call("nvnTextureViewSetFormat", {view, 13});  // RG8: two bytes a texel
    EXPECT_NE(Stops("nvnCommandBufferCopyTextureToBuffer", {commands, texture, view, region, buffer, 0})
                  .find("a view of format 13 on a texture of format 37"),
              std::string::npos);
    Call("nvnTextureViewSetDefaults", {view});
    Call("nvnTextureViewSetDepthStencilMode", {view, 1});
    EXPECT_EQ(Stops("nvnCommandBufferCopyTextureToBuffer", {commands, texture, view, region, buffer, 0}),
              "[nvn] nvnCommandBufferCopyTextureToBuffer: a view with a depth-stencil mode");
    EXPECT_EQ(Stops("nvnCommandBufferCopyTextureToBuffer", {commands, texture, 0, region, buffer, 1}),
              "[nvn] nvnCommandBufferCopyTextureToBuffer: copy flags (0x1) are not handled yet");
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});
    const std::vector<biwa::gpu::Command>& list = nvn_->state().lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 3U);
    const auto& out = std::get<biwa::gpu::CopyTextureToBuffer>(list[0]);
    EXPECT_EQ(out.level, 1U);
    EXPECT_EQ(out.layer, 2U);
    EXPECT_EQ(out.x, 1U);
    EXPECT_EQ(out.y, 2U);
    EXPECT_EQ(out.width, 7U);
    EXPECT_EQ(out.height, 2U);
    const auto& in = std::get<biwa::gpu::CopyBufferToTexture>(list[1]);
    EXPECT_EQ(in.level, 1U);
    EXPECT_EQ(in.layer, 2U);
    const auto& blit = std::get<biwa::gpu::BlitTexture>(list[2]);
    EXPECT_EQ(blit.from_level, 1U);
    EXPECT_EQ(blit.from_layer, 2U);
    EXPECT_EQ(blit.to_level, 0U);  // no view: level 0, layer 1 from the region's z
    EXPECT_EQ(blit.to_layer, 1U);
    EXPECT_EQ(blit.from.width, 7U);
    EXPECT_TRUE(blit.mirror_y);
}

// Programs name Biwa's own shaders by control data; anything else stops, as do draws Biwa cannot
// make yet.
TEST_F(NvnTest, StopsAtProgramsAndDrawsItCannotRun) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t program = At(0x700);
    ASSERT_EQ(Call("nvnProgramInitialize", {program, device}), 1U);
    const std::uint64_t stages = At(0x400);  // two NVNshaderData
    const std::uint64_t controls = At(0x440);
    const auto set_control = [&](std::uint64_t at, std::string_view magic, std::uint32_t stage, std::uint32_t shader) {
        std::memcpy(sem_host(at), magic.data(), 8);
        sem_write(at + 8, 4, stage);
        sem_write(at + 12, 4, shader);
    };
    sem_write(stages + 8, 8, controls);
    sem_write(stages + 24, 8, controls + 16);
    set_control(controls, "BIWASHDR", 0, 1);
    set_control(controls + 16, "NOTBIWA!", 1, 2);
    // A game's shaders: each stage's code, after 0x30 bytes, starts with its program header, whose
    // first word names the stage (1 vertex, 5 fragment, in bits 10-13).
    sem_write(stages, 8, kPoolStorage + 0x1000);
    sem_write(stages + 16, 8, kPoolStorage + 0x1100);
    sem_write(kPoolStorage + 0x1030, 4, 0x0206'0461);
    sem_write(kPoolStorage + 0x1130, 4, 0x0006'5462);
    sem_write(kPoolStorage + 0x1130 + maxwell::kOmapTarget, 4, 0xF);  // writes render target 0
    // Their code, from 0x80: a scheduling word, then the vertex stage's EXIT and NOPs, and the
    // fragment stage's MOV R0, c1[0x0] (a word of the compiler's constants), EXIT and a NOP.
    for (const std::uint64_t code : {kPoolStorage + 0x1080, kPoolStorage + 0x1180}) {
        sem_write(code, 8, maxwell::kSchedule);
        sem_write(code + 8, 8, maxwell::kExit);
        sem_write(code + 16, 8, maxwell::kNop);
        sem_write(code + 24, 8, maxwell::kNop);
    }
    sem_write(kPoolStorage + 0x1188, 8, maxwell::MovCbuf(0, 1, 0));
    sem_write(kPoolStorage + 0x1190, 8, maxwell::kExit);
    // Their control data (docs/notes/nvn-shader-control.md): the magic, the compiler's constants
    // from 0x100 to 0x110 of the data, the program header at 0x30.
    const std::uint64_t control = At(0xC00);
    sem_write(control, 4, 0x9876'1234);
    sem_write(control + 0x700, 4, 0x100);
    sem_write(control + 0x704, 4, 0x110);
    sem_write(control + 0x708, 4, 0x30);
    const std::uint64_t game_stages = At(0x4C0);
    for (std::uint64_t i = 0; i < 2; ++i) {
        sem_write(game_stages + (16 * i), 8, kPoolStorage + 0x1000 + (0x100 * i));
        sem_write(game_stages + (16 * i) + 8, 8, control);
    }
    // Translated: the fragment stage reads its constants, 0x10 bytes from 0x100 of its data.
    ASSERT_EQ(Call("nvnProgramSetShaders", {program, 2, game_stages}), 1U);
    {
        nvn::State& state = nvn_->state();
        const auto& gpu = state.Get<nvn::Program>(nvn::Kind::kProgram, program, "test").gpu;
        ASSERT_TRUE(gpu);
        const auto& translated = gpu->translated();
        if (!translated) {
            FAIL() << "the program's stages are not translated";
        }
        const auto& [vertex, fragment] = *translated;
        EXPECT_FALSE(vertex.spirv.empty());
        EXPECT_TRUE(vertex.inputs.empty() && vertex.constants.empty());
        ASSERT_EQ(fragment.constants.size(), 1U);
        EXPECT_EQ(fragment.constants[0].binding, 0U);
        EXPECT_EQ(fragment.constants[0].pool, state.Get<nvn::MemoryPool>(nvn::Kind::kMemoryPool, pool, "test").gpu);
        EXPECT_EQ(fragment.constants[0].offset, 0x1200U);
        EXPECT_EQ(fragment.constants[0].size, 0x10U);
        // Translated again for integer vertex attributes from copies of the code, whatever the
        // game's memory holds by then (the vertex stage reads no attributes: the same SPIR-V).
        ASSERT_TRUE(gpu->retranslate());
        std::array<std::byte, 0x200> code{};
        std::memcpy(code.data(), sem_host(kPoolStorage + 0x1000), code.size());
        std::memset(sem_host(kPoolStorage + 0x1000), 0, code.size());
        biwa::gpu::ProgramVariant variant;
        variant.inputs.at(0) = biwa::gpu::InputKind::kUnsignedInt;
        const biwa::Result<std::vector<std::vector<std::uint32_t>>> again = gpu->retranslate()(variant);
        std::memcpy(sem_host(kPoolStorage + 0x1000), code.data(), code.size());
        ASSERT_TRUE(again) << again.error();
        ASSERT_EQ(again->size(), 2U);
        EXPECT_EQ(again->at(0), vertex.spirv);
        EXPECT_EQ(again->at(1), fragment.spirv);
        // And for the alpha test, which the fragment stage alone makes.
        variant = {.alpha_test = {{.compare = biwa::gpu::CompareOp::kGreater, .reference = 0}}};
        std::ranges::fill(variant.inputs, biwa::gpu::InputKind::kFloat);
        const biwa::Result<std::vector<std::vector<std::uint32_t>>> tested = gpu->retranslate()(variant);
        ASSERT_TRUE(tested) << tested.error();
        EXPECT_EQ(tested->at(0), vertex.spirv);
        EXPECT_NE(tested->at(1), fragment.spirv);
    }
    // NVNshaderDataExt: 24 bytes a stage.
    const std::uint64_t ext = At(0x480);
    for (std::uint64_t i = 0; i < 2; ++i) {
        sem_write(ext + (24 * i), 8, kPoolStorage + 0x1000 + (0x100 * i));
        sem_write(ext + (24 * i) + 8, 8, control);
        sem_write(ext + (24 * i) + 16, 8, 0);
    }
    EXPECT_EQ(Call("nvnProgramSetShadersExt", {program, 2, ext}), 1U);
    // Control data Biwa does not understand stops, and so does mixing its own shaders with a game's.
    EXPECT_EQ(Stops("nvnProgramSetShaders", {program, 2, stages}),
              "[nvn] nvnProgramSetShaders: control data starting 0x41574942 is not one Biwa knows");  // "BIWA"
    sem_write(control + 0x708, 4, 0x40);
    EXPECT_EQ(Stops("nvnProgramSetShadersExt", {program, 2, ext}),
              "[nvn] nvnProgramSetShadersExt: a program header at 0x40 of the shader's data, not 0x30");
    sem_write(control + 0x708, 4, 0x30);
    sem_write(control + 0x704, 4, 0xF0);
    EXPECT_EQ(Stops("nvnProgramSetShadersExt", {program, 2, ext}),
              "[nvn] nvnProgramSetShadersExt: the compiler's constants from 0x100 to 0xf0 of the shader's data");
    sem_write(control + 0x704, 4, 0x100);
    EXPECT_EQ(Stops("nvnProgramSetShadersExt", {program, 2, ext}),
              "[nvn] nvnProgramSetShadersExt: the fragment shader reads its compiler's constants, and has none");
    sem_write(control + 0x704, 4, 0x110);
    // Constant buffer 4 is the uniform buffer bound at index 1; 2 holds the bound handles, and 17 is
    // past the uniform buffers.
    sem_write(kPoolStorage + 0x1188, 8, maxwell::MovCbuf(0, 4, 0));
    ASSERT_EQ(Call("nvnProgramSetShadersExt", {program, 2, ext}), 1U);
    {
        const auto& gpu = nvn_->state().Get<nvn::Program>(nvn::Kind::kProgram, program, "test").gpu;
        if (!gpu || !gpu->translated()) {
            FAIL() << "not a translated graphics program";
        }
        const biwa::gpu::TranslatedStage& fragment = (*gpu->translated())[1];
        ASSERT_EQ(fragment.uniforms.size(), 1U);
        EXPECT_EQ(fragment.uniforms[0].index, 1U);
        EXPECT_EQ(fragment.uniforms[0].binding, 0U);  // its only constant buffer
        EXPECT_TRUE(fragment.constants.empty());
    }
    sem_write(kPoolStorage + 0x1188, 8, maxwell::MovCbuf(0, 2, 0));
    EXPECT_EQ(Stops("nvnProgramSetShadersExt", {program, 2, ext}),
              "[nvn] nvnProgramSetShadersExt: the fragment shader reads constant buffer 2, its bound handles, as "
              "data");
    sem_write(kPoolStorage + 0x1188, 8, maxwell::MovCbuf(0, 17, 0));
    EXPECT_EQ(Stops("nvnProgramSetShadersExt", {program, 2, ext}),
              "[nvn] nvnProgramSetShadersExt: the fragment shader reads constant buffer 17, past the uniform "
              "buffers");
    EXPECT_EQ(Stops("nvnProgramSetShadersExt", {program, 1, ext}),
              "[nvn] nvnProgramSetShadersExt: a program needs a vertex and a fragment shader, or a compute shader");
    // A bound texture's handle at 0x28 is the one bound at index 1; one at 0x24 is where NVN binds
    // none.
    sem_write(kPoolStorage + 0x1188, 8, maxwell::Tex(0, 0, 0x28));
    sem_write(kPoolStorage + 0x1190, 8, maxwell::kExit);
    ASSERT_EQ(Call("nvnProgramSetShadersExt", {program, 2, ext}), 1U);
    {
        const auto& gpu = nvn_->state().Get<nvn::Program>(nvn::Kind::kProgram, program, "test").gpu;
        ASSERT_TRUE(gpu);
        const auto& translated = gpu->translated();
        if (!translated) {
            FAIL() << "the program's stages are not translated";
        }
        const std::vector<biwa::gpu::StageTexture>& textures = translated->at(1).textures;
        ASSERT_EQ(textures.size(), 1U);
        EXPECT_EQ(textures[0].index, 1U);
        EXPECT_EQ(textures[0].type, biwa::gpu::ViewType::k2D);
    }
    sem_write(kPoolStorage + 0x1188, 8, maxwell::Tex(0, 0, 0x24));
    EXPECT_EQ(Stops("nvnProgramSetShadersExt", {program, 2, ext}),
              "[nvn] nvnProgramSetShadersExt: a shader samples a bound texture whose handle is at 0x24, where NVN "
              "binds none");
    // An instruction the recompiler does not handle stops there.
    sem_write(kPoolStorage + 0x1188, 8, 0xF0B8'0000'0007'0000);  // B2R, then EXIT
    sem_write(kPoolStorage + 0x1190, 8, 0xE300'0000'0007'000F);
    EXPECT_EQ(Stops("nvnProgramSetShadersExt", {program, 2, ext}),
              "[nvn] nvnProgramSetShadersExt: fragment, at 0x88: 0xf0b8000000070000 (B2R): Translate B2R: "
              "Instruction B2R is not implemented is not implemented");
    sem_write(ext + 24, 8, 0x10);
    EXPECT_EQ(Stops("nvnProgramSetShadersExt", {program, 2, ext}),
              "[nvn] nvnProgramSetShadersExt: 0x4 bytes at GPU address 0x10, which no memory pool holds");
    set_control(controls + 16, "BIWASHDR", 1, 1);
    EXPECT_EQ(Stops("nvnProgramSetShaders", {program, 2, stages}),
              "[nvn] nvnProgramSetShaders: Biwa has no shader 1 for stage 1");
    EXPECT_EQ(Stops("nvnProgramSetShaders", {program, 1, stages}),
              "[nvn] nvnProgramSetShaders: a program needs a vertex and a fragment shader");
    set_control(controls + 16, "BIWASHDR", 1, 0x102);  // 2 in its low byte
    EXPECT_EQ(Stops("nvnProgramSetShaders", {program, 2, stages}),
              "[nvn] nvnProgramSetShaders: Biwa has no shader 258 for stage 1");

    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t unset = At(0x780);
    ASSERT_EQ(Call("nvnProgramInitialize", {unset, device}), 1U);
    EXPECT_EQ(Stops("nvnCommandBufferBindProgram", {commands, unset, 3}),
              "[nvn] nvnCommandBufferBindProgram: the program has no shaders");
    set_control(controls + 16, "BIWASHDR", 1, 2);
    EXPECT_EQ(Call("nvnProgramSetShaders", {program, 2, stages}), 1U);
    Call("nvnCommandBufferBindProgram", {commands, program, 3});
    EXPECT_EQ(Stops("nvnCommandBufferBindUniformBuffer", {commands, 2, 0, kPoolStorage, 0x100}),
              "[nvn] nvnCommandBufferBindUniformBuffer: shader stage 2 is not handled yet");
    Call("nvnCommandBufferBindUniformBuffer", {commands, 5, 3, kPoolStorage + 0x200, 0x100});  // compute's
    EXPECT_EQ(Stops("nvnCommandBufferBindUniformBuffer", {commands, 1, 14, kPoolStorage, 0x100}),
              "[nvn] nvnCommandBufferBindUniformBuffer: uniform buffer 14 of 14");
    Call("nvnCommandBufferBindUniformBuffer", {commands, 1, 3, kPoolStorage + 0x200, 0x100});
    Call("nvnCommandBufferSetViewport", {commands, 1, 2, 3, 4});
    Call("nvnCommandBufferSetScissor", {commands, 5, 6, 7, 8});
    EXPECT_EQ(Stops("nvnCommandBufferDrawArrays", {commands, 0, 0, 3}),
              "[nvn] nvnCommandBufferDrawArrays: draw primitive 0 is not handled yet");
    Call("nvnCommandBufferDrawArrays", {commands, 4, 6, 9});
    Call("nvnCommandBufferDrawArraysInstanced", {commands, 5, 0, 3, 2, 5});  // a strip, 5 instances from 2
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});

    nvn::State& state = nvn_->state();
    const std::vector<biwa::gpu::Command>& list = state.lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 8U);
    // A compute uniform buffer's address and size go where the driver keeps them too: 0x210 + 16n
    // of the compute stage's constant buffer 0.
    const auto& entry = std::get<biwa::gpu::UpdateBuffer>(list[1]);
    EXPECT_EQ(entry.pool, state.DriverPool(biwa::gpu::Stage::kCompute));
    EXPECT_EQ(entry.offset, 0x240U);
    std::array<std::uint64_t, 2> words{};
    ASSERT_EQ(entry.data.size(), sizeof words);
    std::memcpy(words.data(), entry.data.data(), sizeof words);
    EXPECT_EQ(words, (std::array<std::uint64_t, 2>{kPoolStorage + 0x200, 0x100}));
    EXPECT_EQ(std::get<biwa::gpu::BindUniformBuffer>(list[2]).stage, biwa::gpu::Stage::kCompute);
    const auto& bound = std::get<biwa::gpu::BindProgram>(list[0]).program;
    EXPECT_EQ(bound, state.Get<nvn::Program>(nvn::Kind::kProgram, program, "test").gpu);
    EXPECT_EQ(bound->vertex(), biwa::gpu::Shader::kCornerTriangle);
    EXPECT_EQ(bound->fragment(), biwa::gpu::Shader::kUniformColor);
    const auto& uniforms = std::get<biwa::gpu::BindUniformBuffer>(list[3]);
    EXPECT_EQ(uniforms.stage, biwa::gpu::Stage::kFragment);
    EXPECT_EQ(uniforms.index, 3U);
    EXPECT_EQ(uniforms.offset, 0x200U);
    EXPECT_EQ(uniforms.size, 0x100U);
    EXPECT_EQ(uniforms.pool, state.Get<nvn::MemoryPool>(nvn::Kind::kMemoryPool, pool, "test").gpu);
    EXPECT_EQ(std::get<biwa::gpu::SetViewport>(list[4]).height, 4);
    EXPECT_EQ(std::get<biwa::gpu::SetScissor>(list[5]).x, 5);
    EXPECT_EQ(std::get<biwa::gpu::Draw>(list[6]).first, 6U);
    EXPECT_EQ(std::get<biwa::gpu::Draw>(list[6]).count, 9U);
    EXPECT_EQ(std::get<biwa::gpu::Draw>(list[6]).instances, 1U);
    EXPECT_EQ(std::get<biwa::gpu::Draw>(list[6]).primitive, biwa::gpu::Primitive::kTriangles);
    EXPECT_EQ(std::get<biwa::gpu::Draw>(list[7]).primitive, biwa::gpu::Primitive::kTriangleStrip);
    EXPECT_EQ(std::get<biwa::gpu::Draw>(list[7]).count, 3U);
    EXPECT_EQ(std::get<biwa::gpu::Draw>(list[7]).instances, 5U);
    EXPECT_EQ(std::get<biwa::gpu::Draw>(list[7]).first_instance, 2U);

    Call("nvnProgramFinalize", {program});  // the list keeps its program
    EXPECT_EQ(bound->vertex(), biwa::gpu::Shader::kCornerTriangle);
}

// A game's compute shader (docs/notes/nvn-shader-control.md): its data starts 0x12345679, its
// code where its control data's 0x708 says, its workgroups' size at 0x748. It reads a storage
// buffer through the address NVN's driver keeps at 0x310 of constant buffer 0, which Biwa keeps in
// its own pool and updates as storage buffers are bound.
TEST_F(NvnTest, TranslatesComputeProgramsAndBindsTheirStorageBuffers) {
    const std::uint64_t device = Device();
    MemoryPool(device);
    const std::uint64_t program = At(0x700);
    ASSERT_EQ(Call("nvnProgramInitialize", {program, device}), 1U);
    const std::uint64_t data = kPoolStorage + 0x2000;
    const std::vector<std::byte> code =
        maxwell::StageBytes(0, 0,
                            {maxwell::MovCbuf(0, 0, 0x310), maxwell::MovCbuf(1, 0, 0x314), maxwell::Ldg(2, 0, 0),
                             maxwell::Stg(2, 0, 4), maxwell::Txq(8, 0x128), maxwell::Stg(8, 0, 8),
                             maxwell::Mov32i(0, 0), maxwell::Mov32i(1, 0), maxwell::Sust(4, 0, 0x128), maxwell::kExit});
    std::memcpy(sem_host(data), code.data(), code.size());
    sem_write(data, 4, 0x1234'5679);
    const std::uint64_t control = At(0xC00);
    sem_write(control, 4, 0x9876'1234);
    sem_write(control + 0x700, 4, 0x100);
    sem_write(control + 0x704, 4, 0x110);
    sem_write(control + 0x708, 4, 0x80);
    sem_write(control + 0x748, 4, 8);
    sem_write(control + 0x74C, 4, 4);
    sem_write(control + 0x750, 4, 1);
    const std::uint64_t ext = At(0x480);
    sem_write(ext, 8, data);
    sem_write(ext + 8, 8, control);
    sem_write(ext + 16, 8, 0);
    ASSERT_EQ(Call("nvnProgramSetShadersExt", {program, 1, ext}), 1U);
    nvn::State& state = nvn_->state();
    {
        const auto& gpu = state.Get<nvn::Program>(nvn::Kind::kProgram, program, "test").gpu;
        ASSERT_TRUE(gpu);
        const auto& compute = gpu->compute();
        if (!compute) {
            FAIL() << "the program is not a compute program";
        }
        EXPECT_FALSE(compute->spirv.empty());
        ASSERT_EQ(compute->constants.size(), 1U);
        EXPECT_EQ(compute->constants[0].pool, state.DriverPool(biwa::gpu::Stage::kCompute));
        EXPECT_EQ(compute->constants[0].offset, 0U);
        EXPECT_EQ(compute->constants[0].size, nvn::kDriverConstantsSize);
        ASSERT_EQ(compute->storage.size(), 1U);
        EXPECT_EQ(compute->storage[0].index, 0U);
        EXPECT_TRUE(compute->storage[0].written);
        // The image whose handle is at 0x128 of constant buffer 2 is image 1; querying its size reads
        // it as a texture.
        ASSERT_EQ(compute->textures.size(), 1U);
        EXPECT_EQ(compute->textures[0].index, 1U);
        EXPECT_TRUE(compute->textures[0].image);
        ASSERT_EQ(compute->images.size(), 1U);
        EXPECT_EQ(compute->images[0].index, 1U);
        EXPECT_TRUE(compute->images[0].written);
        EXPECT_EQ(compute->images[0].type, biwa::gpu::ViewType::k2D);
    }
    sem_write(control + 0x748, 4, 0);
    EXPECT_EQ(Stops("nvnProgramSetShadersExt", {program, 1, ext}),
              "[nvn] nvnProgramSetShadersExt: a compute stage's code at 0x80, constants from 0x100 to 0x110, "
              "workgroups of 0 x 4 x 1");
    sem_write(control + 0x748, 4, 8);

    // A switch through a jump table in its compiler's constants (constant buffer 1), which the
    // recompiler reads while translating: the stage's own, from 0x140 of its data.
    const std::vector<std::byte> branching =
        maxwell::StageBytes(0, 0,
                            {maxwell::MovCbuf(4, 0, 0x310), maxwell::MovCbuf(5, 0, 0x314), maxwell::MovCbuf(0, 3, 0),
                             maxwell::Imnmx(0, 0, 1), maxwell::Shl(0, 0, 2), maxwell::Ldc(1, 0, 1, 0), maxwell::Brx(1),
                             maxwell::Mov32i(2, 10), maxwell::Stg(2, 4, 0), maxwell::kExit, maxwell::Mov32i(2, 20),
                             maxwell::Stg(2, 4, 0), maxwell::kExit});
    ASSERT_LE(branching.size(), 0x140U);
    std::memcpy(sem_host(data), branching.data(), branching.size());
    sem_write(data, 4, 0x1234'5679);
    sem_write(data + 0x140, 4, maxwell::InstructionAt(7) - maxwell::InstructionAt(6) - 8);
    sem_write(data + 0x144, 4, maxwell::InstructionAt(10) - maxwell::InstructionAt(6) - 8);
    sem_write(control + 0x700, 4, 0x140);
    sem_write(control + 0x704, 4, 0x148);
    ASSERT_EQ(Call("nvnProgramSetShadersExt", {program, 1, ext}), 1U);
    sem_write(control + 0x704, 4, 0x140);  // no constants: the table is past them
    EXPECT_EQ(Stops("nvnProgramSetShadersExt", {program, 1, ext}),
              "[nvn] nvnProgramSetShadersExt: compute, at 0xa8: 0x3820038000170000 (IMNMX (imm)): the compiler's "
              "constants at 0x0, past their 0x0 bytes");

    // Uniform buffer 11, past the compute stage's constant buffers, read as global memory through
    // its address at 0x2c0 of constant buffer 0: read as a storage buffer.
    const std::vector<std::byte> through = maxwell::StageBytes(
        0, 0,
        {maxwell::MovCbuf(0, 0, 0x2C0), maxwell::MovCbuf(1, 0, 0x2C4), maxwell::Ldg(2, 0, 8),
         maxwell::MovCbuf(0, 0, 0x310), maxwell::MovCbuf(1, 0, 0x314), maxwell::Stg(2, 0, 0), maxwell::kExit});
    std::memcpy(sem_host(data), through.data(), through.size());
    sem_write(data, 4, 0x1234'5679);
    ASSERT_EQ(Call("nvnProgramSetShadersExt", {program, 1, ext}), 1U);
    {
        const auto& gpu = state.Get<nvn::Program>(nvn::Kind::kProgram, program, "test").gpu;
        if (!gpu || !gpu->compute()) {
            FAIL() << "not a translated compute program";
        }
        const std::vector<biwa::gpu::StageStorage>& storage = gpu->compute()->storage;
        ASSERT_EQ(storage.size(), 2U);
        EXPECT_EQ(storage[0].index, 11U);
        EXPECT_TRUE(storage[0].uniform);
        EXPECT_FALSE(storage[0].written);
        EXPECT_EQ(storage[1].index, 0U);
        EXPECT_FALSE(storage[1].uniform);
    }

    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    // A buffer at an address 8 bytes past 16: bound from the 16, as the shader counts from there.
    Call("nvnCommandBufferBindStorageBuffer", {commands, 5, 2, kPoolStorage + 0x3008, 0x20});
    const std::uint64_t ranges = At(0x500);  // NVNbufferRange: none, then 0x40 bytes
    sem_write(ranges, 8, 0);
    sem_write(ranges + 8, 8, 0);
    sem_write(ranges + 16, 8, kPoolStorage + 0x3100);
    sem_write(ranges + 24, 8, 0x40);
    Call("nvnCommandBufferBindStorageBuffers", {commands, 1, 0, 2, ranges});
    Call("nvnCommandBufferDispatchCompute", {commands, 2, 3, 4});
    EXPECT_EQ(Stops("nvnCommandBufferBindStorageBuffer", {commands, 7, 0, kPoolStorage, 0x10}),
              "[nvn] nvnCommandBufferBindStorageBuffer: shader stage 7 is not handled yet");
    EXPECT_EQ(Stops("nvnCommandBufferBindStorageBuffer", {commands, 5, 16, kPoolStorage, 0x10}),
              "[nvn] nvnCommandBufferBindStorageBuffer: storage buffer 16 of 16");
    EXPECT_EQ(Stops("nvnCommandBufferBindStorageBuffers", {commands, 5, 15, 2, ranges}),
              "[nvn] nvnCommandBufferBindStorageBuffers: 2 storage buffers from 15");
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});

    const std::vector<biwa::gpu::Command>& list = state.lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 7U);
    const auto entry = [&](std::size_t at, biwa::gpu::Stage stage, std::uint64_t offset) {
        const auto& update = std::get<biwa::gpu::UpdateBuffer>(list.at(at));
        EXPECT_EQ(update.pool, state.DriverPool(stage));
        EXPECT_EQ(update.offset, offset);
        std::array<std::uint64_t, 2> words{};
        EXPECT_EQ(update.data.size(), sizeof words);
        std::memcpy(words.data(), update.data.data(), sizeof words);
        return words;
    };
    EXPECT_EQ(entry(0, biwa::gpu::Stage::kCompute, 0x330), (std::array<std::uint64_t, 2>{kPoolStorage + 0x3008, 0x20}));
    const auto& first = std::get<biwa::gpu::BindStorageBuffer>(list[1]);
    EXPECT_EQ(first.stage, biwa::gpu::Stage::kCompute);
    EXPECT_EQ(first.index, 2U);
    EXPECT_EQ(first.offset, 0x3000U);
    EXPECT_EQ(first.size, 0x28U);
    EXPECT_EQ(entry(2, biwa::gpu::Stage::kFragment, 0x510), (std::array<std::uint64_t, 2>{0, 0}));
    EXPECT_EQ(entry(3, biwa::gpu::Stage::kFragment, 0x520),
              (std::array<std::uint64_t, 2>{kPoolStorage + 0x3100, 0x40}));
    const auto& second = std::get<biwa::gpu::BindStorageBuffer>(list[4]);
    EXPECT_EQ(second.stage, biwa::gpu::Stage::kFragment);
    EXPECT_EQ(second.index, 1U);
    EXPECT_EQ(second.offset, 0x3100U);
    EXPECT_EQ(second.size, 0x40U);
    // The dispatch's workgroups' count, where the compute stage's shaders read it.
    const auto& count = std::get<biwa::gpu::UpdateBuffer>(list[5]);
    EXPECT_EQ(count.pool, state.DriverPool(biwa::gpu::Stage::kCompute));
    EXPECT_EQ(count.offset, 0x200U);
    std::array<std::uint32_t, 3> counts{};
    ASSERT_EQ(count.data.size(), sizeof counts);
    std::memcpy(counts.data(), count.data.data(), sizeof counts);
    EXPECT_EQ(counts, (std::array<std::uint32_t, 3>{2, 3, 4}));
    const auto& dispatch = std::get<biwa::gpu::Dispatch>(list[6]);
    EXPECT_EQ(dispatch.x, 2U);
    EXPECT_EQ(dispatch.y, 3U);
    EXPECT_EQ(dispatch.z, 4U);
}

// A depth-stencil target (DEPTH24_STENCIL8), its clears, the depth and stencil tests as a
// depth-stencil state sets them (LEQUAL 4: Vulkan's LESS_OR_EQUAL; the back face's EQUAL 3; the
// front face's ops REPLACE 3, DECR 5 and INCR_WRAP 7), and the stencil values per face.
TEST_F(NvnTest, RecordsDepthStencilTargetsAndTheDepthAndStencilTests) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t color = Texture(device, pool, At(0xA00), 0);
    const std::uint64_t depth = Texture(device, pool, At(0xB00), 0x1000, 53);
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    sem_write(At(0x200), 8, color);
    Call("nvnCommandBufferSetRenderTargets", {commands, 1, At(0x200), 0, depth, 0});
    CallFloats("nvnCommandBufferClearDepthStencil", {commands, 1, 0x80, 0xFF}, {0.5F});
    const std::uint64_t state = At(0x300);
    Call("nvnDepthStencilStateSetDefaults", {state});
    Call("nvnDepthStencilStateSetDepthTestEnable", {state, 1});
    Call("nvnDepthStencilStateSetDepthFunc", {state, 4});
    Call("nvnDepthStencilStateSetStencilTestEnable", {state, 1});
    Call("nvnDepthStencilStateSetStencilFunc", {state, 2, 3});
    Call("nvnDepthStencilStateSetStencilOp", {state, 1, 3, 5, 7});
    Call("nvnCommandBufferBindDepthStencilState", {commands, state});
    Call("nvnCommandBufferSetStencilRef", {commands, 3, 0x80});
    Call("nvnCommandBufferSetStencilValueMask", {commands, 1, 0xF});
    Call("nvnCommandBufferSetStencilMask", {commands, 2, 0xF0});
    EXPECT_EQ(Stops("nvnCommandBufferSetStencilRef", {commands, 4, 0}), "[nvn] nvnCommandBufferSetStencilRef: face 4");
    EXPECT_EQ(Stops("nvnCommandBufferSetRenderTargets", {commands, 1, At(0x200), 0, 0, At(0x400)}),
              "[nvn] nvnCommandBufferSetRenderTargets: a depth target's view with no depth target");
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});

    const std::vector<biwa::gpu::Command>& list = nvn_->state().lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 7U);
    const auto& targets = std::get<biwa::gpu::SetRenderTargets>(list[0]);
    EXPECT_EQ(targets.colors, std::vector{GpuTexture(color)});
    EXPECT_EQ(targets.depth_stencil, GpuTexture(depth));
    EXPECT_EQ(targets.depth_stencil->desc().format, biwa::gpu::Format::kDepth24Stencil8);
    const auto& clear = std::get<biwa::gpu::ClearDepthStencil>(list[1]);
    EXPECT_EQ(clear.depth, 0.5F);
    EXPECT_TRUE(clear.write_depth);
    EXPECT_EQ(clear.stencil, 0x80U);
    EXPECT_EQ(clear.stencil_mask, 0xFFU);
    const auto& test = std::get<biwa::gpu::SetDepthState>(list[2]);
    EXPECT_TRUE(test.test);
    EXPECT_EQ(test.compare, biwa::gpu::CompareOp::kLessOrEqual);
    using biwa::gpu::CompareOp;
    using biwa::gpu::SetStencilValue;
    using biwa::gpu::StencilFace;
    using biwa::gpu::StencilOp;
    const auto& stencil = std::get<biwa::gpu::SetStencilState>(list[3]);
    EXPECT_TRUE(stencil.test);
    EXPECT_EQ(stencil.front, (StencilFace{.compare = CompareOp::kAlways,
                                          .fail = StencilOp::kReplace,
                                          .depth_fail = StencilOp::kDecrementAndClamp,
                                          .pass = StencilOp::kIncrementAndWrap}));
    EXPECT_EQ(stencil.back, StencilFace{.compare = CompareOp::kEqual});
    const auto value = [&](std::size_t index) { return std::get<SetStencilValue>(list[index]); };
    EXPECT_EQ(value(4).which, SetStencilValue::Which::kReference);
    EXPECT_TRUE(value(4).front && value(4).back);
    EXPECT_EQ(value(4).value, 0x80U);
    EXPECT_EQ(value(5).which, SetStencilValue::Which::kCompareMask);
    EXPECT_TRUE(value(5).front && !value(5).back);
    EXPECT_EQ(value(5).value, 0xFU);
    EXPECT_EQ(value(6).which, SetStencilValue::Which::kWriteMask);
    EXPECT_TRUE(!value(6).front && value(6).back);
    EXPECT_EQ(value(6).value, 0xF0U);
}

// Blending as the colour and blend states set it: the targets blended into, each target's functions
// and equations (SRC_ALPHA 5 and ONE_MINUS_SRC_ALPHA 6 adding; ONE and ONE_MINUS_CONSTANT_ALPHA 0x64
// by MAX 5), and the constant colour.
TEST_F(NvnTest, RecordsBlending) {
    const std::uint64_t device = Device();
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t color = At(0x300);
    Call("nvnColorStateSetDefaults", {color});
    Call("nvnColorStateSetBlendEnable", {color, 1, 1});
    Call("nvnCommandBufferBindColorState", {commands, color});
    const std::uint64_t blend = At(0x310);
    Call("nvnBlendStateSetDefaults", {blend});
    Call("nvnBlendStateSetBlendTarget", {blend, 1});
    Call("nvnBlendStateSetBlendFunc", {blend, 5, 6, 2, 0x64});
    Call("nvnBlendStateSetBlendEquation", {blend, 1, 5});
    Call("nvnCommandBufferBindBlendState", {commands, blend});
    const std::uint64_t rgba = At(0x320);
    const std::array<float, 4> constant = {0.25F, 0.5F, 0.75F, 1.0F};
    std::memcpy(sem_host(rgba), constant.data(), sizeof constant);
    Call("nvnCommandBufferSetBlendColor", {commands, rgba});
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});

    using biwa::gpu::BlendFactor;
    const std::vector<biwa::gpu::Command>& list = nvn_->state().lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 3U);
    EXPECT_EQ(std::get<biwa::gpu::SetColorState>(list[0]).blended, 2U);
    const auto& function = std::get<biwa::gpu::SetBlendFunction>(list[1]);
    EXPECT_EQ(function.target, 1U);
    EXPECT_EQ(function.function, (biwa::gpu::BlendFunction{.src_color = BlendFactor::kSrcAlpha,
                                                           .dst_color = BlendFactor::kOneMinusSrcAlpha,
                                                           .color = biwa::gpu::BlendOp::kAdd,
                                                           .src_alpha = BlendFactor::kOne,
                                                           .dst_alpha = BlendFactor::kOneMinusConstantAlpha,
                                                           .alpha = biwa::gpu::BlendOp::kMax}));
    EXPECT_EQ(std::get<biwa::gpu::SetBlendColor>(list[2]).color, constant);

    // Logic ops and the alpha test: at what changes nothing (COPY 3, ALWAYS 8), then each on.
    Call("nvnCommandBufferBeginRecording", {commands});
    Call("nvnColorStateSetLogicOp", {color, 3});
    Call("nvnColorStateSetAlphaTest", {color, 8});
    Call("nvnCommandBufferBindColorState", {commands, color});
    CallFloats("nvnCommandBufferSetAlphaRef", {commands}, {0.5F});
    Call("nvnColorStateSetLogicOp", {color, 6});  // XOR
    Call("nvnCommandBufferBindColorState", {commands, color});
    Call("nvnColorStateSetLogicOp", {color, 3});
    Call("nvnColorStateSetAlphaTest", {color, 5});  // GREATER
    Call("nvnCommandBufferBindColorState", {commands, color});
    EXPECT_EQ(Stops("nvnColorStateSetAlphaTest", {color, 0}), "[nvn] nvnColorStateSetAlphaTest: alpha function 0");
    const std::uint64_t plain = Call("nvnCommandBufferEndRecording", {commands});
    const std::vector<biwa::gpu::Command>& states = nvn_->state().lists.at(plain)->commands;
    ASSERT_EQ(states.size(), 4U);
    EXPECT_EQ(std::get<biwa::gpu::SetColorState>(states[0]).blended, 2U);
    EXPECT_FALSE(std::get<biwa::gpu::SetColorState>(states[0]).logic_op);
    EXPECT_EQ(std::get<biwa::gpu::SetColorState>(states[0]).alpha_test, biwa::gpu::CompareOp::kAlways);
    EXPECT_EQ(std::get<biwa::gpu::SetAlphaReference>(states[1]).reference, 0.5F);
    EXPECT_EQ(std::get<biwa::gpu::SetColorState>(states[2]).logic_op, biwa::gpu::LogicOp::kXor);
    EXPECT_FALSE(std::get<biwa::gpu::SetColorState>(states[3]).logic_op);
    EXPECT_EQ(std::get<biwa::gpu::SetColorState>(states[3]).alpha_test, biwa::gpu::CompareOp::kGreater);
}

// A depth range for each viewport, of which the first is kept, and the state that matters only to
// what is not drawn yet.
TEST_F(NvnTest, RecordsTheFirstDepthRange) {
    const std::uint64_t device = Device();
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t ranges = At(0x300);
    const std::array<float, 4> depths = {1.0F, 0.25F, 0.0F, 0.5F};  // near and far, twice
    std::memcpy(sem_host(ranges), depths.data(), sizeof depths);
    Call("nvnCommandBufferSetDepthRanges", {commands, 0, 2, ranges});
    Call("nvnCommandBufferSetDepthRanges", {commands, 1, 1, ranges + 8});
    Call("nvnCommandBufferSetDepthRanges", {commands, 0, 0, 0});
    Call("nvnCommandBufferSetSampleMask", {commands, 0xFFFF'FFFF});
    Call("nvnCommandBufferSetPatchSize", {commands, 3});
    EXPECT_EQ(Stops("nvnCommandBufferSetDepthRanges", {commands, 0, 0xFFFF'FFFF, ranges}),
              "[nvn] nvnCommandBufferSetDepthRanges: -1 depth ranges from 0");
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});
    const std::vector<biwa::gpu::Command>& list = nvn_->state().lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 2U);
    EXPECT_EQ(std::get<biwa::gpu::SetSampleMask>(list[1]).mask, 0xFFFF'FFFFU);
    EXPECT_EQ(std::get<biwa::gpu::SetDepthRange>(list[0]).min_depth, 1.0F);
    EXPECT_EQ(std::get<biwa::gpu::SetDepthRange>(list[0]).max_depth, 0.25F);
}

// A draw whose arguments the GPU reads from a buffer: TRIANGLE_STRIP (5) through 16-bit indices; and
// what stops.
TEST_F(NvnTest, RecordsIndirectDraws) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    Call("nvnCommandBufferDrawElementsIndirect", {commands, 5, 1, kPoolStorage + 0x440, kPoolStorage + 0x480});
    EXPECT_EQ(Stops("nvnCommandBufferDrawElementsIndirect", {commands, 4, 3, kPoolStorage, kPoolStorage}),
              "[nvn] nvnCommandBufferDrawElementsIndirect: indices of type 3");
    EXPECT_EQ(Stops("nvnCommandBufferDrawElementsIndirect", {commands, 4, 1, kPoolStorage, kPoolStorage + 2}),
              std::format("[nvn] nvnCommandBufferDrawElementsIndirect: arguments at {:#x}", kPoolStorage + 2));
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});
    const std::vector<biwa::gpu::Command>& list = nvn_->state().lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 1U);
    const auto& draw = std::get<biwa::gpu::DrawIndexedIndirect>(list[0]);
    const auto& game_pool = nvn_->state().Get<nvn::MemoryPool>(nvn::Kind::kMemoryPool, pool, "test").gpu;
    EXPECT_EQ(draw.primitive, biwa::gpu::Primitive::kTriangleStrip);
    EXPECT_EQ(draw.type, biwa::gpu::IndexType::kU16);
    EXPECT_EQ(draw.pool, game_pool);
    EXPECT_EQ(draw.offset, 0x440U);
    EXPECT_EQ(draw.arguments_pool, game_pool);
    EXPECT_EQ(draw.arguments, 0x480U);
}

// Multisampled textures (2D_MULTISAMPLE, 5): their samples in their descriptions, laid out as texels
// in their storage's size (2 x 1, 2 x 2 and 4 x 2 of them a texel), which nothing reads.
TEST_F(NvnTest, MakesMultisampledTextures) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t builder = At(0x880);
    Call("nvnTextureBuilderSetDevice", {builder, device});
    Call("nvnTextureBuilderSetDefaults", {builder});
    Call("nvnTextureBuilderSetFormat", {builder, 37});  // RGBA8
    Call("nvnTextureBuilderSetSize2D", {builder, 32, 8});
    const std::uint64_t one = Call("nvnTextureBuilderGetStorageSize", {builder});
    Call("nvnTextureBuilderSetSamples", {builder, 4});
    EXPECT_EQ(Call("nvnTextureBuilderGetStorageSize", {builder}), one);  // a 2D texture has one, whatever is set
    Call("nvnTextureBuilderSetTarget", {builder, 5});
    for (const std::uint64_t samples : {2U, 4U, 8U}) {
        Call("nvnTextureBuilderSetSamples", {builder, samples});
        EXPECT_EQ(Call("nvnTextureBuilderGetStorageSize", {builder}), one * samples);
    }
    Call("nvnTextureBuilderSetSamples", {builder, 4});
    Call("nvnTextureBuilderSetStorage", {builder, pool, 0});
    ASSERT_EQ(Call("nvnTextureInitialize", {At(0xA00), builder}), 1U);
    const std::shared_ptr<biwa::gpu::Texture> texture = GpuTexture(At(0xA00));
    EXPECT_EQ(texture->desc().samples, 4U);
    EXPECT_EQ(texture->desc().width, 32U);
    EXPECT_EQ(texture->desc().height, 8U);
    EXPECT_FALSE(texture->storage());
    Call("nvnTextureBuilderSetSamples", {builder, 3});
    EXPECT_EQ(Stops("nvnTextureBuilderGetStorageSize", {builder}),
              "[nvn] nvnTextureBuilderGetStorageSize: a texture of 3 samples a texel");
}

// Resolving a texture into another: a blit of all of it, which copies one of one sample a texel.
TEST_F(NvnTest, RecordsDownsamplesAsBlits) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t source = Texture(device, pool, At(0xA00), 0);
    const std::uint64_t destination = Texture(device, pool, At(0xB00), 0x200);
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    Call("nvnCommandBufferDownsample", {commands, source, destination});
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});
    const std::vector<biwa::gpu::Command>& list = nvn_->state().lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 1U);
    const auto& copy = std::get<biwa::gpu::BlitTexture>(list[0]);
    EXPECT_EQ(copy.source, GpuTexture(source));
    EXPECT_EQ(copy.destination, GpuTexture(destination));
    EXPECT_EQ(copy.from.width, GpuTexture(source)->desc().width);
    EXPECT_EQ(copy.from.height, GpuTexture(source)->desc().height);
    EXPECT_EQ(copy.to.width, copy.from.width);
    EXPECT_EQ(copy.to.height, copy.from.height);
    EXPECT_FALSE(copy.linear);
}

// Debug groups and markers record nothing, but only while recording.
TEST_F(NvnTest, RecordsNothingForDebugGroups) {
    const std::uint64_t device = Device();
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    const std::uint64_t text = At(0x300);
    std::memcpy(sem_host(text), "frame", 6);
    Call("nvnCommandBufferBeginRecording", {commands});
    Call("nvnCommandBufferPushDebugGroupStatic", {commands, 1, text});
    Call("nvnCommandBufferPushDebugGroupDynamic", {commands, 1, text});
    Call("nvnCommandBufferPushDebugGroup", {commands, text});
    Call("nvnCommandBufferInsertDebugMarkerStatic", {commands, 1, text});
    Call("nvnCommandBufferInsertDebugMarkerDynamic", {commands, 1, text});
    Call("nvnCommandBufferInsertDebugMarker", {commands, text});
    Call("nvnCommandBufferPopDebugGroup", {commands});
    Call("nvnCommandBufferPopDebugGroupId", {commands, 1});
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});
    EXPECT_TRUE(nvn_->state().lists.at(handle)->commands.empty());
    EXPECT_EQ(Stops("nvnCommandBufferPopDebugGroup", {commands}),
              "[nvn] nvnCommandBufferPopDebugGroup: the command buffer is not recording");
}

// Culling as a polygon state sets it: the faces culled and the front face, NVN's; and whether filled
// polygons' and lines' depths are offset (FILL, 4, and LINE, 2, of the offset enables).
TEST_F(NvnTest, RecordsCulling) {
    const std::uint64_t device = Device();
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t state = At(0x300);
    Call("nvnPolygonStateSetDefaults", {state});
    Call("nvnCommandBufferBindPolygonState", {commands, state});
    Call("nvnPolygonStateSetCullFace", {state, 2});   // BACK
    Call("nvnPolygonStateSetFrontFace", {state, 0});  // CW
    Call("nvnCommandBufferBindPolygonState", {commands, state});
    Call("nvnPolygonStateSetPolygonOffsetEnables", {state, 3});  // POINT | LINE
    Call("nvnCommandBufferBindPolygonState", {commands, state});
    Call("nvnPolygonStateSetPolygonOffsetEnables", {state, 4});  // FILL
    Call("nvnCommandBufferBindPolygonState", {commands, state});
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});

    const std::vector<biwa::gpu::Command>& list = nvn_->state().lists.at(handle)->commands;
    ASSERT_EQ(list.size(), 4U);
    EXPECT_FALSE(std::get<biwa::gpu::SetCullState>(list[0]).offset);
    EXPECT_FALSE(std::get<biwa::gpu::SetCullState>(list[2]).offset);
    EXPECT_TRUE(std::get<biwa::gpu::SetCullState>(list[2]).offset_lines);
    EXPECT_TRUE(std::get<biwa::gpu::SetCullState>(list[3]).offset);
    EXPECT_FALSE(std::get<biwa::gpu::SetCullState>(list[3]).offset_lines);
    const auto& defaults = std::get<biwa::gpu::SetCullState>(list[0]);
    EXPECT_EQ(defaults.cull, biwa::gpu::CullFace::kNone);
    EXPECT_TRUE(defaults.front_counter_clockwise);
    const auto& back = std::get<biwa::gpu::SetCullState>(list[1]);
    EXPECT_EQ(back.cull, biwa::gpu::CullFace::kBack);
    EXPECT_FALSE(back.front_counter_clockwise);
}

// A command handle the game finalises is gone: calling it stops, as does finalising one no command
// buffer gave; finalising one whose command buffer is finalised does nothing.
TEST_F(NvnTest, FinalizesCommandHandles) {
    const std::uint64_t device = Device();
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t first = Call("nvnCommandBufferEndRecording", {commands});
    Call("nvnCommandBufferBeginRecording", {commands});
    const std::uint64_t second = Call("nvnCommandBufferEndRecording", {commands});
    Call("nvnDeviceFinalizeCommandHandle", {device, first});
    const std::uint64_t handles = At(0x200);
    sem_write(handles, 8, first);
    Call("nvnCommandBufferBeginRecording", {commands});
    EXPECT_EQ(Stops("nvnCommandBufferCallCommands", {commands, 1, handles}),
              std::format("[nvn] nvnCommandBufferCallCommands: {:#x} is not a recorded command list", first));
    EXPECT_EQ(
        Stops("nvnDeviceFinalizeCommandHandle", {device, second + 1}),
        std::format("[nvn] nvnDeviceFinalizeCommandHandle: {:#x} is not a handle a command buffer gave", second + 1));
    Call("nvnCommandBufferFinalize", {commands});
    Call("nvnDeviceFinalizeCommandHandle", {device, second});
    EXPECT_FALSE(nvn_->state().lists.contains(second));
}

// The draw path as a game's first draws take it: vertex attributes, streams and buffers, the
// viewports, scissors and depth range, indexed draws, the depth state; fixed-function state left
// off records nothing, and turned on stops, as Biwa does not draw with it yet.
TEST_F(NvnTest, RecordsIndexedDrawsAndTheirState) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::uint64_t commands = At(0x100);
    ASSERT_EQ(Call("nvnCommandBufferInitialize", {commands, device}), 1U);
    Call("nvnCommandBufferBeginRecording", {commands});

    // NVNvertexAttribState: RG32F from stream 0, RG16SN 4 bytes into it, then RGBA8 8 bytes into
    // stream 1.
    const std::uint64_t attributes = At(0x400);
    for (std::uint64_t i = 0; i < 3; ++i) {
        Call("nvnVertexAttribStateSetDefaults", {attributes + (4 * i)});
    }
    Call("nvnVertexAttribStateSetFormat", {attributes, 0x16, 0});
    Call("nvnVertexAttribStateSetFormat", {attributes + 4, 0x13, 4});
    Call("nvnVertexAttribStateSetFormat", {attributes + 8, 0x25, 8});
    Call("nvnVertexAttribStateSetStreamIndex", {attributes + 8, 1});
    Call("nvnCommandBufferBindVertexAttribState", {commands, 3, attributes});
    const std::uint64_t streams = At(0x440);
    for (std::uint64_t i = 0; i < 2; ++i) {
        Call("nvnVertexStreamStateSetDefaults", {streams + (8 * i)});
        Call("nvnVertexStreamStateSetStride", {streams + (8 * i), 8 * (i + 1)});
    }
    Call("nvnCommandBufferBindVertexStreamState", {commands, 2, streams});
    Call("nvnCommandBufferBindVertexBuffer", {commands, 1, kPoolStorage + 0x300, 0x40});
    const std::uint64_t ranges = At(0x480);  // NVNbufferRange: address, size
    sem_write(ranges, 8, kPoolStorage + 0x340);
    sem_write(ranges + 8, 8, 0x20);
    Call("nvnCommandBufferBindVertexBuffers", {commands, 2, 1, ranges});
    const std::uint64_t rectangles = At(0x4C0);
    for (std::uint64_t i = 0; i < 4; ++i) {
        const std::array<float, 4> viewport = {0.0F, 0.0F, 1280.0F, 720.0F};
        std::memcpy(sem_host(rectangles + (4 * i)), &viewport.at(i), 4);
        sem_write(rectangles + 0x10 + (4 * i), 4, std::array<std::uint32_t, 4>{1, 2, 3, 4}.at(i));
    }
    Call("nvnCommandBufferSetViewports", {commands, 0, 1, rectangles});
    Call("nvnCommandBufferSetViewports", {commands, 1, 1, rectangles});  // for shaders that pick one: kept out
    Call("nvnCommandBufferSetScissors", {commands, 0, 1, rectangles + 0x10});
    CallFloats("nvnCommandBufferSetDepthRange", {commands}, {0.25F, 0.75F});
    Call("nvnCommandBufferDrawElementsBaseVertex", {commands, 4, 2, 6, kPoolStorage + 0x400, 0xFFFF'FFFF});
    Call("nvnCommandBufferDrawElementsInstanced", {commands, 4, 1, 3, kPoolStorage + 0x420, 0, 1, 4});

    // Fixed-function state at NVN's defaults.
    const std::uint64_t states = At(0x500);
    for (const auto& [name, at] : std::to_array<std::pair<std::string_view, std::uint64_t>>({{"Blend", 0x0},
                                                                                             {"Color", 0x10},
                                                                                             {"ChannelMask", 0x20},
                                                                                             {"DepthStencil", 0x30},
                                                                                             {"Polygon", 0x40},
                                                                                             {"Multisample", 0x50}})) {
        Call(std::format("nvn{}StateSetDefaults", name), {states + at});
        Call(std::format("nvnCommandBufferBind{}State", name), {commands, states + at});
    }
    CallFloats("nvnCommandBufferSetDepthBounds", {commands, 0}, {0.0F, 1.0F});
    for (const std::string_view name : {"nvnCommandBufferSetDepthClamp", "nvnCommandBufferSetRasterizerDiscard",
                                        "nvnCommandBufferSetConservativeRasterEnable"}) {
        Call(name, {commands, 0});
    }
    Call("nvnCommandBufferSetBlendColor", {commands, rectangles});
    CallFloats("nvnCommandBufferSetPolygonOffsetClamp", {commands}, {1.0F, 2.0F, 3.0F});
    for (const std::string_view name :
         {"nvnCommandBufferSetStencilValueMask", "nvnCommandBufferSetStencilMask", "nvnCommandBufferSetStencilRef"}) {
        Call(name, {commands, 3, 0xFF});
    }
    const std::uint64_t handle = Call("nvnCommandBufferEndRecording", {commands});

    nvn::State& state = nvn_->state();
    const auto& game_pool = state.Get<nvn::MemoryPool>(nvn::Kind::kMemoryPool, pool, "test").gpu;
    const std::vector<biwa::gpu::Command>& list = state.lists.at(handle)->commands;
    ASSERT_GT(list.size(), 12U);
    const auto& set = std::get<biwa::gpu::SetVertexAttributes>(list[0]).attributes;
    ASSERT_EQ(set.size(), 3U);
    EXPECT_EQ(set[0], (biwa::gpu::VertexAttribute{
                          .location = 0, .stream = 0, .offset = 0, .format = biwa::gpu::VertexFormat::kFloat2}));
    EXPECT_EQ(set[1], (biwa::gpu::VertexAttribute{
                          .location = 1, .stream = 0, .offset = 4, .format = biwa::gpu::VertexFormat::kRg16Snorm}));
    EXPECT_EQ(set[2], (biwa::gpu::VertexAttribute{
                          .location = 2, .stream = 1, .offset = 8, .format = biwa::gpu::VertexFormat::kRgba8Unorm}));
    EXPECT_EQ(std::get<biwa::gpu::SetVertexStreams>(list[1]).streams,
              (std::vector<biwa::gpu::VertexStream>{{.stride = 8}, {.stride = 16}}));
    const auto& first_buffer = std::get<biwa::gpu::BindVertexBuffer>(list[2]);
    EXPECT_EQ(first_buffer.stream, 1U);
    EXPECT_EQ(first_buffer.pool, game_pool);
    EXPECT_EQ(first_buffer.offset, 0x300U);
    EXPECT_EQ(first_buffer.size, 0x40U);
    const auto& second_buffer = std::get<biwa::gpu::BindVertexBuffer>(list[3]);
    EXPECT_EQ(second_buffer.stream, 2U);
    EXPECT_EQ(second_buffer.offset, 0x340U);
    EXPECT_EQ(second_buffer.size, 0x20U);
    const auto& viewport = std::get<biwa::gpu::SetViewport>(list[4]);
    EXPECT_EQ(viewport.width, 1280);
    EXPECT_EQ(viewport.height, 720);
    EXPECT_EQ(std::get<biwa::gpu::SetScissor>(list[5]).height, 4);
    EXPECT_EQ(std::get<biwa::gpu::SetDepthRange>(list[6]).min_depth, 0.25F);
    EXPECT_EQ(std::get<biwa::gpu::SetDepthRange>(list[6]).max_depth, 0.75F);
    const auto& based = std::get<biwa::gpu::DrawIndexed>(list[7]);
    EXPECT_EQ(based.type, biwa::gpu::IndexType::kU32);
    EXPECT_EQ(based.count, 6U);
    EXPECT_EQ(based.pool, game_pool);
    EXPECT_EQ(based.offset, 0x400U);
    EXPECT_EQ(based.base_vertex, -1);
    const auto& plain = std::get<biwa::gpu::DrawIndexed>(list[8]);
    EXPECT_EQ(plain.type, biwa::gpu::IndexType::kU16);
    EXPECT_EQ(plain.count, 3U);
    EXPECT_EQ(plain.base_vertex, 0);
    EXPECT_EQ(plain.instances, 4U);  // 4 instances from 1
    EXPECT_EQ(plain.first_instance, 1U);
    EXPECT_EQ(based.instances, 1U);
    // NVN's defaults: no blending, a function of ONE and ZERO.
    EXPECT_EQ(std::get<biwa::gpu::SetBlendFunction>(list[9]).target, 0U);
    EXPECT_EQ(std::get<biwa::gpu::SetBlendFunction>(list[9]).function, biwa::gpu::BlendFunction{});
    EXPECT_EQ(Only<biwa::gpu::SetColorState>(list).blended, 0U);
    const auto& depth = Only<biwa::gpu::SetDepthState>(list);
    EXPECT_FALSE(depth.test);
    EXPECT_TRUE(depth.write);
    EXPECT_EQ(depth.compare, biwa::gpu::CompareOp::kLess);
    EXPECT_EQ(Only<biwa::gpu::SetStencilState>(list), biwa::gpu::SetStencilState{});  // off; ALWAYS, KEEP
    EXPECT_EQ(Only<biwa::gpu::SetCullState>(list).cull, biwa::gpu::CullFace::kNone);  // the polygon state's
    std::array<float, 4> blend_color{};
    std::memcpy(blend_color.data(), sem_host(rectangles), sizeof blend_color);
    EXPECT_FALSE(Only<biwa::gpu::SetDepthClamp>(list).clamp);
    EXPECT_EQ(Only<biwa::gpu::SetBlendColor>(list).color, blend_color);
    const auto& bias = Only<biwa::gpu::SetDepthBias>(list);  // factor 1, units 2, clamp 3
    EXPECT_EQ(bias.slope, 1.0F);
    EXPECT_EQ(bias.constant, 2.0F);
    EXPECT_EQ(bias.clamp, 3.0F);
    for (const biwa::gpu::Command& command : std::span(list).last(3)) {
        EXPECT_EQ(std::get<biwa::gpu::SetStencilValue>(command).value, 0xFFU);
    }
    EXPECT_EQ(Only<biwa::gpu::SetChannelMasks>(list).masks, biwa::gpu::SetChannelMasks{}.masks);  // every channel

    Call("nvnCommandBufferBeginRecording", {commands});
    using biwa::gpu::VertexFormat;
    for (const auto& [format, read] :
         std::to_array<std::pair<std::uint64_t, VertexFormat>>({{0x0E, VertexFormat::kRg8Snorm},        // RG8SN
                                                                {0x0B, VertexFormat::kR32Uint},         // R32UI
                                                                {0x17, VertexFormat::kRg32Uint},        // RG32UI
                                                                {0x23, VertexFormat::kRgb32Uint},       // RGB32UI
                                                                {0x2F, VertexFormat::kRgba32Uint}})) {  // RGBA32UI
        Call("nvnVertexAttribStateSetFormat", {attributes, format, 0});
        Call("nvnCommandBufferBindVertexAttribState", {commands, 1, attributes});
        const biwa::gpu::Command& bound =
            nvn_->state().Get<nvn::CommandBuffer>(nvn::Kind::kCommandBuffer, commands, "test").commands.commands.back();
        EXPECT_EQ(std::get<biwa::gpu::SetVertexAttributes>(bound).attributes.at(0).format, read) << format;
    }
    Call("nvnVertexAttribStateSetFormat", {attributes, 0x19, 0});  // RGB8
    EXPECT_EQ(Stops("nvnCommandBufferBindVertexAttribState", {commands, 1, attributes}),
              "[nvn] nvnCommandBufferBindVertexAttribState: vertex attribute 0 in format 0x19, which Biwa does not "
              "read yet");
    Call("nvnVertexStreamStateSetDivisor", {streams, 1});
    Call("nvnCommandBufferBindVertexStreamState", {commands, 1, streams});
    EXPECT_EQ(
        std::get<biwa::gpu::SetVertexStreams>(
            nvn_->state().Get<nvn::CommandBuffer>(nvn::Kind::kCommandBuffer, commands, "test").commands.commands.back())
            .streams.at(0)
            .divisor,
        1U);
    Call("nvnVertexStreamStateSetDivisor", {streams, 2});
    EXPECT_EQ(Stops("nvnCommandBufferBindVertexStreamState", {commands, 1, streams}),
              "[nvn] nvnCommandBufferBindVertexStreamState: vertex stream 0 read once each 2 instances, which is not "
              "drawn yet");
    EXPECT_EQ(Stops("nvnCommandBufferBindVertexBuffer", {commands, 16, kPoolStorage, 0x10}),
              "[nvn] nvnCommandBufferBindVertexBuffer: vertex buffer 16");
    EXPECT_EQ(Stops("nvnCommandBufferDrawElements", {commands, 4, 3, 3, kPoolStorage}),
              "[nvn] nvnCommandBufferDrawElements: 3 indices of type 3");
    const float half = 0.5F;
    std::memcpy(sem_host(rectangles), &half, 4);
    EXPECT_EQ(Stops("nvnCommandBufferSetViewports", {commands, 0, 1, rectangles}),
              "[nvn] nvnCommandBufferSetViewports: a viewport of 1280 x 720 at (0.5, 0), not in whole texels");
    Call("nvnBlendStateSetAdvancedMode", {states, 1});
    EXPECT_EQ(Stops("nvnCommandBufferBindBlendState", {commands, states}),
              "[nvn] nvnCommandBufferBindBlendState: advanced blend modes are not drawn yet");
    Call("nvnBlendStateSetAdvancedMode", {states, 0});
    Call("nvnBlendStateSetBlendFunc", {states, 0x10, 1, 2, 1});  // SRC1_COLOR
    EXPECT_EQ(Stops("nvnCommandBufferBindBlendState", {commands, states}),
              "[nvn] nvnCommandBufferBindBlendState: blend function 0x10 is not drawn yet");
    Call("nvnChannelMaskStateSetChannelMask", {states + 0x20, 1, 1, 0, 1, 0});  // target 1's red and blue
    Call("nvnCommandBufferBindChannelMaskState", {commands, states + 0x20});
    EXPECT_EQ(
        std::get<biwa::gpu::SetChannelMasks>(
            nvn_->state().Get<nvn::CommandBuffer>(nvn::Kind::kCommandBuffer, commands, "test").commands.commands.back())
            .masks,
        (std::array<std::uint8_t, 8>{0xF, 0x5, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF}));
    sem_write(states + 0x34, 4, 0x1111'1108);  // the back stencil function 0: a state NVN never makes
    EXPECT_EQ(Stops("nvnCommandBufferBindDepthStencilState", {commands, states + 0x30}),
              "[nvn] nvnCommandBufferBindDepthStencilState: stencil setting 1 is 0");
    Call("nvnPolygonStateSetPolygonMode", {states + 0x40, 1});  // LINE
    EXPECT_EQ(Stops("nvnCommandBufferBindPolygonState", {commands, states + 0x40}),
              "[nvn] nvnCommandBufferBindPolygonState: polygons other than filled ones are not drawn yet");
    // Multisampling: the samples are the targets', whatever the state's say, but not other raster
    // samples; alpha to coverage only while multisampling is on.
    const std::uint64_t multisample = states + 0x50;
    const auto coverage = [&] {
        Call("nvnCommandBufferBindMultisampleState", {commands, multisample});
        return std::get<biwa::gpu::SetAlphaToCoverage>(
                   nvn_->state()
                       .Get<nvn::CommandBuffer>(nvn::Kind::kCommandBuffer, commands, "test")
                       .commands.commands.back())
            .enable;
    };
    Call("nvnMultisampleStateSetSamples", {multisample, 4});
    EXPECT_FALSE(coverage());
    Call("nvnMultisampleStateSetAlphaToCoverageEnable", {multisample, 1});
    EXPECT_TRUE(coverage());
    Call("nvnMultisampleStateSetMultisampleEnable", {multisample, 0});
    EXPECT_FALSE(coverage());
    Call("nvnMultisampleStateSetRasterSamples", {multisample, 8});
    EXPECT_EQ(Stops("nvnCommandBufferBindMultisampleState", {commands, multisample}),
              "[nvn] nvnCommandBufferBindMultisampleState: rasterization at samples other than the targets' is not "
              "drawn yet");
    Call("nvnMultisampleStateSetRasterSamples", {multisample, 4});
    Call("nvnMultisampleStateSetCoverageToColorEnable", {multisample, 1});
    EXPECT_EQ(Stops("nvnCommandBufferBindMultisampleState", {commands, multisample}),
              "[nvn] nvnCommandBufferBindMultisampleState: coverage to colour is not drawn yet");
    EXPECT_EQ(Stops("nvnCommandBufferSetRasterizerDiscard", {commands, 1}),
              "[nvn] nvnCommandBufferSetRasterizerDiscard: rasterizer discard is not drawn yet");
}

// Windows: their textures given in turn, the sync fenced for each, and what stops; none of it
// needs a device until a present.
TEST_F(NvnTest, GivesAWindowsTexturesInTurn) {
    const std::uint64_t device = Device();
    const std::uint64_t pool = MemoryPool(device);
    const std::array<std::uint64_t, 3> textures = {Texture(device, pool, At(0xA00), 0),
                                                   Texture(device, pool, At(0xB00), 0x200),
                                                   Texture(device, pool, At(0xC00), 0x400)};
    const std::uint64_t array = At(0x200);
    for (std::size_t i = 0; i < textures.size(); ++i) {
        sem_write(array + (8 * i), 8, textures.at(i));
    }
    const std::uint64_t builder = At(0x800);
    Call("nvnWindowBuilderSetDevice", {builder, device});
    Call("nvnWindowBuilderSetDefaults", {builder});
    EXPECT_EQ(Stops("nvnWindowInitialize", {At(0x300), builder}), "[nvn] nvnWindowInitialize: a window of 0 textures");
    Call("nvnWindowBuilderSetTextures", {builder, 3, array});
    Call("nvnWindowBuilderSetNativeWindow", {builder, 0x1234'5000});
    const std::uint64_t window = At(0x300);
    ASSERT_EQ(Call("nvnWindowInitialize", {window, builder}), 1U);
    const nvn::Window& made = nvn_->state().Get<nvn::Window>(nvn::Kind::kWindow, window, "test");
    EXPECT_EQ(made.native_window, 0x1234'5000U);
    EXPECT_EQ(made.present_interval, 1);  // SetDefaults' interval
    EXPECT_EQ(made.presented.at(2), GpuTexture(textures[2]));
    Call("nvnWindowSetPresentInterval", {window, 2});
    EXPECT_EQ(Call("nvnWindowGetPresentInterval", {window}), 2U);

    const std::uint64_t sync = At(0x80);
    ASSERT_EQ(Call("nvnSyncInitialize", {sync, device}), 1U);
    const std::uint64_t index = At(0x400);
    for (std::uint64_t i = 0; i < 4; ++i) {
        EXPECT_EQ(Call("nvnWindowAcquireTexture", {window, sync, index}), 0U);
        EXPECT_EQ(sem_read(index, 4), i % 3);
    }
    EXPECT_EQ(Call("nvnSyncWait", {sync, 0}), 0U);  // free at once: nothing submitted
    // Once the last presentation is shown: the wait for the vsync is here (a game may subtract it
    // from its work), not in presenting.
    const auto shown = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
    nvn_->state().vsync = shown;
    EXPECT_EQ(nvn_->state().vsync_sleep_ns, 0U);
    EXPECT_EQ(Call("nvnWindowAcquireTexture", {window, sync, index}), 0U);
    EXPECT_GE(std::chrono::steady_clock::now(), shown);
    EXPECT_GT(nvn_->state().vsync_sleep_ns, 0U);

    Call("nvnQueueBuilderSetDevice", {builder, device});
    Call("nvnQueueBuilderSetDefaults", {builder});
    const std::uint64_t queue = At(0x40);
    ASSERT_EQ(Call("nvnQueueInitialize", {queue, builder}), 1U);
    Call("nvnQueueWaitSync", {queue, sync});
    const std::uint64_t unfenced = At(0xC0);
    ASSERT_EQ(Call("nvnSyncInitialize", {unfenced, device}), 1U);
    EXPECT_EQ(Stops("nvnQueueWaitSync", {queue, unfenced}),
              "[nvn] nvnQueueWaitSync: the sync was never fenced, so nothing would signal it");
    EXPECT_EQ(Stops("nvnQueuePresentTexture", {queue, window, 3}),
              "[nvn] nvnQueuePresentTexture: texture 3 of a window of 3");
    EXPECT_EQ(nvn_->state().gpu, nullptr);
}

// What --stats says of a window's frames: 98 of 10 ms, one of 20 and a stall.
TEST(FrameTimesTest, SummarisesTheFramesSinceTheLastLook) {
    using std::chrono::milliseconds;
    nvn::FrameTimes frames;
    std::chrono::steady_clock::time_point at{milliseconds(1000)};
    frames.Shown(at);
    EXPECT_EQ(frames.Take().worst, milliseconds(0));  // none has ended yet
    const auto show = [&](milliseconds after) { frames.Shown(at += after); };
    show(milliseconds(500));
    show(milliseconds(20));
    for (int i = 0; i < 98; ++i) {
        show(milliseconds(10));
    }
    const nvn::FrameTimes::Summary hundred = frames.Take();
    EXPECT_EQ(hundred.p99, milliseconds(20));  // the 99th of the 100 in order
    EXPECT_EQ(hundred.worst, milliseconds(500));
    // More than it keeps: the worst is of them all.
    show(milliseconds(700));
    for (std::size_t i = 0; i < nvn::FrameTimes::kKept; ++i) {
        show(milliseconds(10));
    }
    const nvn::FrameTimes::Summary many = frames.Take();
    EXPECT_EQ(many.p99, milliseconds(10));
    EXPECT_EQ(many.worst, milliseconds(700));
    EXPECT_EQ(frames.Take().p99, milliseconds(0));
}

// What the game submits is recorded in order on the device's own thread, and known by its number.
class SubmissionsTest : public testing::Test {
   protected:
    void SetUp() override {
        biwa::Result<std::unique_ptr<biwa::gpu::Device>> made = biwa::gpu::Device::Create();
        if (!made) {
            GTEST_SKIP() << made.error();
        }
        device_ = std::move(*made);
    }
    static std::vector<std::shared_ptr<const biwa::gpu::CommandList>> Lists(std::vector<biwa::gpu::Command> commands) {
        return {
            std::make_shared<const biwa::gpu::CommandList>(biwa::gpu::CommandList{.commands = std::move(commands)})};
    }
    // Writes `value` over the pool's first byte.
    [[nodiscard]] std::vector<std::shared_ptr<const biwa::gpu::CommandList>> Write(int value) const {
        return Lists({biwa::gpu::UpdateBuffer{
            .pool = pool_, .offset = 0, .data = std::vector<std::byte>(4, static_cast<std::byte>(value))}});
    }

    static constexpr std::uint64_t kForever = ~std::uint64_t{0};
    std::shared_ptr<biwa::gpu::Pool> pool_ = std::make_shared<biwa::gpu::Pool>(std::size_t{16});
    std::unique_ptr<biwa::gpu::Device> device_;
};

TEST_F(SubmissionsTest, RunInOrderAndAreWaitedForByNumber) {
    using Wait = biwa::gpu::Device::Wait;
    nvn::Submissions submissions(*device_);
    EXPECT_EQ(submissions.last(), 0U);
    EXPECT_EQ(submissions.WaitFor(0, 0).value_or(Wait::kTimedOut), Wait::kAlreadyDone);
    EXPECT_EQ(submissions.WaitFor(1, 1'000'000).value_or(Wait::kDone), Wait::kTimedOut);  // not given yet
    constexpr int kMany = 200;
    for (int i = 1; i <= kMany; ++i) {
        const biwa::Result<std::uint64_t> number = submissions.Submit(Write(i), "test");
        ASSERT_TRUE(number) << number.error();
        EXPECT_EQ(*number, static_cast<std::uint64_t>(i));
    }
    ASSERT_NE(submissions.WaitFor(kMany, kForever).value_or(Wait::kTimedOut), Wait::kTimedOut);
    EXPECT_EQ(pool_->storage()[0], static_cast<std::byte>(kMany));
    EXPECT_NE(submissions.WaitFor(1, 0).value_or(Wait::kTimedOut), Wait::kTimedOut);  // long done
    EXPECT_EQ(submissions.last(), static_cast<std::uint64_t>(kMany));
    EXPECT_TRUE(submissions.Finish());
    EXPECT_EQ(device_->submitted(), static_cast<std::uint64_t>(kMany));
}

// Presentations and submissions are one order; what is given is done before the thread ends.
TEST_F(SubmissionsTest, PresentWhatWasDrawnBefore) {
    const auto texture = std::make_shared<biwa::gpu::Texture>(biwa::gpu::TextureDesc{.width = 4, .height = 4});
    {
        nvn::Submissions submissions(*device_);
        for (int i = 1; i <= 10; ++i) {
            const float red = static_cast<float>(i) / 10;
            ASSERT_TRUE(submissions.Submit(
                Lists({biwa::gpu::ClearTexture{.texture = texture, .color = {red, 0.0F, 0.0F, 1.0F}}}), "test"));
            ASSERT_TRUE(submissions.Present(texture, biwa::gpu::Device::Origin::kUpperLeft, {}, "test"));
        }
        ASSERT_TRUE(submissions.Finish());
        EXPECT_GT(submissions.host_times().record_ns, 0U);
        ASSERT_TRUE(submissions.Present(texture, biwa::gpu::Device::Origin::kUpperLeft, {}, "test"));
    }
    const biwa::Result<biwa::gpu::Device::Frame> frame = device_->LastFrame();
    ASSERT_TRUE(frame) << frame.error();
    EXPECT_EQ(frame->presents, 11U);
    EXPECT_EQ(frame->texels.at(0), std::byte{0xFF});
}

// What the device cannot do is told by the calls after it, by the function it was for.
TEST_F(SubmissionsTest, TellLaterWhatWentWrong) {
    nvn::Submissions submissions(*device_);
    ASSERT_TRUE(submissions.Submit(Write(7), "nvnFirst"));
    const biwa::Result<std::uint64_t> wrong = submissions.Submit(
        Lists({biwa::gpu::UpdateBuffer{.pool = pool_, .offset = 16, .data = std::vector<std::byte>(4)}}), "nvnSecond");
    ASSERT_TRUE(wrong);
    const biwa::Result<biwa::gpu::Device::Wait> waited = submissions.WaitFor(*wrong, kForever);
    ASSERT_FALSE(waited);
    EXPECT_EQ(waited.error().code(), biwa::Errc::kInvalidArgument);
    EXPECT_TRUE(waited.error().message().starts_with("nvnSecond: ")) << waited.error();
    EXPECT_EQ(submissions.Finish().error(), waited.error());
    EXPECT_EQ(submissions.Submit(Write(8), "nvnThird").error(), waited.error());
    EXPECT_EQ(submissions.Present(nullptr, biwa::gpu::Device::Origin::kUpperLeft, {}, "nvnFourth").error(),
              waited.error());
}

// What --stats says of one slow frame: the submissions' parts since the one before, and the calls of
// the thread that presents and of the others, the longest first.
TEST(SlowFrameTest, SaysWhereTheTimeWent) {
    using std::chrono::milliseconds;
    biwa::rt::CallTimes times;
    times.Add("nvnTextureInitialize", milliseconds(30));
    times.Add("nvnTextureInitialize", milliseconds(20));
    times.Add("WaitSynchronization", milliseconds(200));
    times.Add("GetSystemTick", std::chrono::microseconds(500));
    std::thread([&] { times.Add("SendSyncRequest", milliseconds(90)); }).join();
    times.Read(2'500'000);
    const biwa::gpu::Device::HostTimes before{.record_ns = 1'000'000, .uploads = 3};
    const biwa::gpu::Device::HostTimes after{.record_ns = 101'000'000,
                                             .pipeline_wait_ns = 40'000'000,
                                             .retire_ns = 7'000'000,
                                             .display_wait_ns = 11'000'000,
                                             .show_ns = 1'000'000,
                                             .allocate_ns = 3'000'000,
                                             .allocations = 9,
                                             .pipelines = 5,
                                             .uploads = 13,
                                             .upload_bytes = 1'500'000,
                                             .device_decoded_bytes = 9'000'000,
                                             .decoded_bytes = 400'000,
                                             .kept_bytes = 1'000'000};
    EXPECT_EQ(
        nvn::SlowFrame(milliseconds(650), milliseconds(633), milliseconds(50), before, after, times.Take(),
                       std::this_thread::get_id()),
        "biwa: slow frame: 650 ms, 633 late; submissions: recording on their own thread 100 ms (40 of it waiting for "
        "pipelines), making images "
        "and buffers 0 (creating images 0, binding them 0), waiting for textures 0, handing over 0, letting go 7, "
        "waiting for the GPU 0, for the display 12; "
        "9 memory allocations 3 ms, 0 freed 0 ms; 5 pipelines made, 10 textures uploaded (1.5 MB, 0.4 of it decoded, "
        "1.0 "
        "decoded before; 9.0 MB decoded by the GPU); presenting 50 ms; "
        "this thread's calls: WaitSynchronization 200 ms "
        "(1), nvnTextureInitialize 50 ms (2); its own code 350 ms; other threads': SendSyncRequest 90 ms (1); "
        "2.5 MB read from the RomFS\n");
    EXPECT_TRUE(times.Take().calls.empty());
}

// Which frames are told of: every long one, and the first late one, not those late after it.
TEST(SlowFrameTest, TellsOfStallsAndOfAStuttersFirstFrame) {
    using std::chrono::milliseconds;
    nvn::SlowFrames frames;
    const std::chrono::steady_clock::time_point start{std::chrono::seconds(100)};
    EXPECT_FALSE(frames.Tells(start, milliseconds(17), milliseconds(0)));
    EXPECT_FALSE(frames.Tells(start, milliseconds(34), milliseconds(1)));  // due then: begun a vsync later, or at 30
    EXPECT_TRUE(frames.Tells(start, milliseconds(30), milliseconds(13)));
    EXPECT_FALSE(frames.Tells(start + milliseconds(15), milliseconds(15), milliseconds(11)));  // catching up
    EXPECT_FALSE(frames.Tells(start + milliseconds(499), milliseconds(50), milliseconds(33)));
    EXPECT_TRUE(frames.Tells(start + milliseconds(499), milliseconds(100), milliseconds(83)));
    EXPECT_FALSE(frames.Tells(start + milliseconds(998), milliseconds(30), milliseconds(13)));
    EXPECT_TRUE(frames.Tells(start + milliseconds(999), milliseconds(30), milliseconds(13)));
}

// What it says of the thread that presents, over the frames since the last look.
TEST(SlowFrameTest, AddsUpTheFramesParts) {
    using std::chrono::milliseconds;
    biwa::rt::CallTimes times;
    times.Add("nvnQueueSubmitCommands", milliseconds(4));
    times.Add("WaitProcessWideKeyAtomic", milliseconds(6));
    times.Add("SendSyncRequest", milliseconds(2));
    times.Add("nvnWindowAcquireTexture", milliseconds(4));  // waits for the vsync
    std::thread([&] { times.Add("SendSyncRequest", milliseconds(90)); }).join();
    nvn::FrameParts parts;
    parts.Add(milliseconds(20), milliseconds(1), times.Take(), std::this_thread::get_id());
    parts.Add(milliseconds(16), milliseconds(3), times.Take(), std::this_thread::get_id());
    EXPECT_EQ(parts.Text(2),
              "; a frame of the thread that presents, in ms: its own code 8.0, NVN 2.0, waiting for threads 3.0, "
              "other SVCs 1.0, presenting 4.0");
}

// A wait's parts, from when the thread that ended it was signalled and ran itself.
TEST(WaitedTest, TellsAThreadAtWorkFromOneThatWakesUp) {
    using biwa::rt::Waited;
    using std::chrono::microseconds;
    const Waited::Clock::time_point zero{std::chrono::seconds(10)};
    const auto until = [&](int began, int signalled, int ran) {
        return Waited::Until(zero + microseconds(1000), zero + microseconds(began), 7, zero + microseconds(signalled),
                             zero + microseconds(ran));
    };
    // Signalled at 300, ran at 450, signalled this one at 1000.
    const Waited chain = until(100, 300, 450);
    EXPECT_EQ(chain.behind, 200'000U);
    EXPECT_EQ(chain.starting, 150'000U);
    EXPECT_EQ(chain.working, 550'000U);
    EXPECT_EQ(chain.signals, 1U);
    EXPECT_EQ(chain.by, 7U);
    // Signalled before the wait began, and running only then; at work all along; it never waited.
    const Waited waking = until(400, 300, 450);
    EXPECT_EQ(waking.behind, 0U);
    EXPECT_EQ(waking.starting, 50'000U);
    EXPECT_EQ(waking.working, 550'000U);
    EXPECT_EQ(until(600, 300, 450).working, 400'000U);
    EXPECT_EQ(Waited::Until(zero + microseconds(1000), zero, 7, {}, {}).working, 1'000'000U);
}

// Where a frame's waiting went, from those waits.
TEST(SlowFrameTest, TellsWhatItWaitedFor) {
    using biwa::rt::Waited;
    using std::chrono::milliseconds;
    biwa::rt::CallTimes times;
    times.Add("WaitProcessWideKeyAtomic", milliseconds(6),
              Waited{.working = 3'000'000,
                     .starting = 1'000'000,
                     .behind = 1'500'000,
                     .woken = 500'000,
                     .signals = 2,
                     .by = 12});
    times.Add("WaitSynchronization", milliseconds(4),
              Waited{.working = 1'000'000, .timed = 2'000'000, .late = 1'000'000, .signals = 1, .times = 1, .by = 9});
    times.Add("nvnWindowAcquireTexture", milliseconds(5), Waited{.timed = 4'000'000, .late = 1'000'000, .times = 1});
    std::thread([&] {
        times.Add("ArbitrateLock", milliseconds(9), Waited{.working = 8'000'000, .woken = 100'000, .signals = 1});
    }).join();
    nvn::FrameParts parts;
    parts.Add(milliseconds(32), milliseconds(0), times.Take(), std::this_thread::get_id());
    EXPECT_EQ(
        parts.WaitText(2),
        "; that waiting, in ms: for a thread at work 2.00, for one signalled but not awake yet 0.50, for one that "
        "waited in turn 0.75, for Biwa's own threads 0.00, for a time 1.00, then to wake up after a signal 0.25, "
        "after a time 0.50; by call: WaitProcessWideKeyAtomic 3.00 (1.0 waits) WaitSynchronization 2.00 (1.0 "
        "waits); at work: thread 12 1.50 thread 9 0.50; every thread's waking up: 2 times a frame after a "
        "signal, 150 us each, and 0 after a time, 1000 us each; 0.50 ms late for the vsync");
    EXPECT_TRUE(times.Take().workers.empty());
}

// The window's title: a game that asks for 30 frames a second is not slow at 30.
TEST(LiveTextTest, TellsTheFramesOfThoseAskedFor) {
    EXPECT_EQ(nvn::LiveText({0, 43, 0, 0}, 1.0, 765'400'000), "43 of 60 fps, GPU 17.8 ms a frame");
    EXPECT_EQ(nvn::LiveText({0, 4, 56, 0}, 2.0, 600'000'000), "30 of 30 fps, GPU 10.0 ms a frame");
    EXPECT_EQ(nvn::LiveText({}, 1.0, 5), "no frames");
    EXPECT_EQ(nvn::RunTime(std::chrono::seconds(754)), "12:34");
    EXPECT_EQ(nvn::RunTime(std::chrono::seconds(3605)), "60:05");
    EXPECT_EQ(nvn::PreparingText(1200, 2264), "preparing shaders 1200 of 2264");
    EXPECT_EQ(nvn::PreparingText(2264, 2264), "");
    EXPECT_EQ(nvn::PreparingText(0, 0), "");
}

// The GPU's time by pass, a frame of the two that made them.
TEST(GpuPassesTest, NamesTheLongest) {
    using Pass = biwa::gpu::Device::Pass;
    const std::vector<Pass> passes = {
        {.key = {.kind = Pass::Kind::kRendering,
                 .width = 100,
                 .height = 50,
                 .colors = {biwa::gpu::Format::kR11G11B10Float, biwa::gpu::Format::kRgba8Unorm},
                 .depth = true,
                 .stored = true},
         .ns = 8'000'000,
         .passes = 2,
         .draws = 20,
         .vertices = 6000,
         .fragments = 20'000,
         .general = 2,
         .programs = {{0xAB, 14}, {0x12345678, 6}}},
        {.key = {.kind = Pass::Kind::kCompute, .program = 7},
         .ns = 1'000'000,
         .passes = 2,
         .draws = 4,
         .compute = 2'000'000,
         .workgroups = 512,
         .copied = 3'000,
         .left = 2,
         .left_bytes = 16'000'000,
         .programs = {{7, 4}}},
        {.key = {.kind = Pass::Kind::kPresent}, .ns = 500'000, .passes = 2}};
    EXPECT_EQ(
        nvn::GpuPasses(passes, 2),
        "biwa: gpu passes: 4.75 ms a frame; 4.00 ms: 1.0 x 100x50 R11G11B10F RGBA8 depth (stored to elsewhere), "
        "10.0 draws, 0.003M vertices, 0.01M fragments (2.0 a texel), 1.0 textures in the general layout, shaders "
        "000000ab (7.0) 12345678 (3.0); 0.50 ms: 1.0 x compute, 2.0 dispatches of 128 workgroups, 1.00M invocations, "
        "0.002 MB of buffers copied, 1.0 buffers of 8.0 MB left in the game's memory, shaders "
        "00000007; 0.25 ms: to the window");
}

// The queue has filled when a presentation waits for the display after some that did not; where the
// waits go on, it is not told again.
TEST(DisplayQueueTest, TellsOnceWhenItFills) {
    using std::chrono::milliseconds;
    constexpr milliseconds kNone{0};
    nvn::DisplayQueue queue;
    EXPECT_FALSE(queue.Filled(std::chrono::microseconds(900), std::chrono::microseconds(900)));
    EXPECT_TRUE(queue.Filled(milliseconds(2), kNone));
    for (int i = 0; i < 100; ++i) {
        EXPECT_FALSE(queue.Filled(milliseconds(5), kNone));
    }
    EXPECT_FALSE(queue.Filled(kNone, kNone));
    EXPECT_FALSE(queue.Filled(milliseconds(5), kNone));  // one that did not wait is not enough
    EXPECT_FALSE(queue.Filled(kNone, kNone));
    EXPECT_FALSE(queue.Filled(kNone, kNone));
    EXPECT_TRUE(queue.Filled(milliseconds(5), kNone));

    // Handing frames over always takes a while: told once, and the waits for an image all the same.
    EXPECT_TRUE(queue.Filled(kNone, milliseconds(4)));
    EXPECT_FALSE(queue.Filled(kNone, milliseconds(4)));
    EXPECT_FALSE(queue.Filled(kNone, milliseconds(4)));
    EXPECT_TRUE(queue.Filled(milliseconds(2), milliseconds(4)));
}

// Ten minutes of a game with 12 ms of work a frame, paced as WindowAcquireTexture does it, on a FIFO
// swapchain of three images and a display of `display`'s period.
struct Paced {
    int over = 0;             // frames whose work, with the waits for the display in it, took a vsync or more
    int twice = 0;            // vsyncs of the display that showed a frame again
    double latency_ms = 0.0;  // from a frame's begin to the display, on average
};
Paced Pace(std::chrono::nanoseconds display, bool shortens) {
    using std::chrono::steady_clock;
    using Time = steady_clock::time_point;
    using std::chrono::milliseconds;
    constexpr milliseconds kRecording{2};
    constexpr milliseconds kDrawing{6};
    constexpr int kFrames = 36'000;
    Paced paced;
    nvn::DisplayQueue queue;
    Time vsync{std::chrono::seconds(100)};
    Time begun = vsync;
    std::array<Time, 2> shown{};  // the last two frames
    std::optional<Time> filled;   // when the game can know it
    std::chrono::nanoseconds in_work{0};
    std::chrono::nanoseconds latency{0};
    for (int frame = 0; frame < kFrames; ++frame) {
        // Work of 11 to 13 ms, and what of the last presentation's wait came after the frame began.
        const std::chrono::nanoseconds work = milliseconds(11 + (frame * 7 % 3)) + in_work;
        paced.over += work >= nvn::kVsyncPeriod ? 1 : 0;
        const Time presented = begun + work;
        const Time recorded = presented + kRecording;
        const Time acquired = std::max(recorded, shown[0]);  // the image of three frames before is free
        const Time drawn = std::max<Time>(acquired + kDrawing, shown[1] + (display / 2));
        const auto periods = (drawn.time_since_epoch() + display - std::chrono::nanoseconds(1)) / display;
        const Time at = Time(periods * display);
        paced.twice += frame > 2 && at - shown[1] > display * 3 / 2 ? 1 : 0;
        latency += at - begun;
        shown = {shown[1], at};
        if (queue.Filled(acquired - recorded, {})) {
            filled = acquired;
        }
        vsync = nvn::NextVsync(vsync, presented, 1);
        begun = std::max(presented, vsync);
        if (shortens && filled && *filled <= begun) {
            vsync = std::max(vsync, begun) + nvn::kVsyncPeriod;
            begun = vsync;
            filled.reset();
        }
        in_work = acquired > recorded ? std::max<std::chrono::nanoseconds>(acquired - begun, {}) : milliseconds(0);
    }
    paced.latency_ms = std::chrono::duration<double, std::milli>(latency).count() / kFrames;
    return paced;
}

// A display a little slower than the console's: its waits stay out of the game's work, frames are
// shown sooner than with a full queue, and none is shown twice for it. On others nothing changes.
TEST(DisplayQueueTest, KeepsTheDisplaysWaitsOutOfTheGamesWork) {
    for (const double hertz : {59.94, 59.0}) {
        SCOPED_TRACE(hertz);
        const auto period = std::chrono::nanoseconds(std::llround(1e9 / hertz));
        const Paced full = Pace(period, false);
        const Paced shortened = Pace(period, true);
        EXPECT_GT(full.over, 1000);
        EXPECT_EQ(shortened.over, 0);
        EXPECT_LT(shortened.latency_ms, full.latency_ms - 5.0);
        EXPECT_EQ(shortened.twice, 0);
    }
    for (const double hertz : {60.05, 144.0}) {
        SCOPED_TRACE(hertz);
        const auto period = std::chrono::nanoseconds(std::llround(1e9 / hertz));
        const Paced without = Pace(period, false);
        const Paced with = Pace(period, true);
        EXPECT_EQ(with.over, 0);
        EXPECT_EQ(with.twice, without.twice);
        EXPECT_EQ(with.latency_ms, without.latency_ms);
    }
}

// Presentations are shown at the console's vsyncs on the host's clock: `interval` vsyncs after the
// last, at the next vsync when more than a vsync late (counting on from then), or at once for
// interval 0. The vsyncs are the multiples of the period from the clock's epoch.
TEST(NvnVsyncTest, ShowsPresentationsAtTheConsolesVsyncs) {
    using std::chrono::steady_clock;
    const steady_clock::time_point start{std::chrono::seconds(100)};
    EXPECT_EQ(nvn::NextVsync(start, start, 1), start + nvn::kVsyncPeriod);
    EXPECT_EQ(nvn::NextVsync(start, start + std::chrono::milliseconds(5), 2), start + (2 * nvn::kVsyncPeriod));
    // Late by less than a vsync: still that vsync, so the cadence holds.
    EXPECT_EQ(nvn::NextVsync(start, start + std::chrono::milliseconds(30), 1), start + nvn::kVsyncPeriod);
    // Later: at the next vsync.
    const steady_clock::time_point late = start + std::chrono::milliseconds(40);
    const steady_clock::time_point next = biwa::rt::VsyncAtOrAfter(late);
    EXPECT_EQ(nvn::NextVsync(start, late, 1), next);
    EXPECT_EQ(nvn::NextVsync(start, late, 0), late);
    EXPECT_EQ(nvn::NextVsync(steady_clock::time_point{}, late, 1), next);  // the first
    EXPECT_GE(next, late);
    EXPECT_LT(next - late, nvn::kVsyncPeriod);
    EXPECT_EQ(next.time_since_epoch() % nvn::kVsyncPeriod, steady_clock::duration::zero());
    EXPECT_EQ(biwa::rt::VsyncAtOrAfter(next), next);
    EXPECT_EQ(biwa::rt::VsyncAtOrAfter(next + std::chrono::nanoseconds(1)), next + nvn::kVsyncPeriod);
}

TEST_F(NvnTest, LeavesDispatchWithItsSlotsWhenGone) {
    const std::uint64_t first = nvn_->ProcAddress(nvn::Functions().front().name);
    EXPECT_NE(biwa::rt::Lookup(first), nullptr);
    nvn_.reset();
    EXPECT_EQ(biwa::rt::Lookup(first), nullptr);
}

}  // namespace
