// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// hid, the input an application reads (docs/design/08-audio-input-media.md, "Input"): its shared
// memory, in the layout recent systems use (libnx's HidSharedMemory), with a Pro Controller
// connected as player 1 (wired, as the console is docked), and the ring buffers its samples go
// into. The service itself only hands the memory out and takes the application's settings.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>

#include "biwa/rt/kernel.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

constexpr std::size_t kHidMemorySize = 0x40000;
constexpr std::size_t kTouchScreen = 0x400;  // its ring buffer
constexpr std::size_t kKeyboard = 0x3800;    // its ring buffer
constexpr std::size_t kNpads = 0x9A00;       // NpadInternalState each, by index (No1 to No8 0-7)
constexpr std::size_t kNpadSize = 0x5000;
constexpr std::size_t kNpadCount = 10;  // No1 to No8, Handheld, Other

// A ring buffer (Lifo): a header (unused, the entry count, the tail's index, how many entries
// hold samples), then the entries, each its sample's number and the state, which starts with that
// number too.
constexpr std::size_t kLifoBufferCount = 0x08;
constexpr std::size_t kLifoTail = 0x10;
constexpr std::size_t kLifoCount = 0x18;
constexpr std::size_t kLifoEntries = 0x20;
constexpr std::uint64_t kLifoSize = 17;

// NpadInternalState.
constexpr std::size_t kNpadStyleSet = 0x0;
constexpr std::size_t kNpadFullKeyColor = 0x8;  // attribute, main colour, sub colour
constexpr std::size_t kNpadJoyColor = 0x14;     // attribute, then each Joy-Con's colours
constexpr std::size_t kNpadFullKeyLifo = 0x28;  // then Handheld, JoyDual, JoyLeft, JoyRight, Palma, SystemExt
constexpr std::size_t kNpadCommonLifos = 7;
constexpr std::size_t kNpadCommonLifoSize = 0x350;
constexpr std::size_t kNpadDeviceType = 0x4188;
constexpr std::uint32_t kStyleFullKey = 1;
constexpr std::uint32_t kDeviceFullKey = 1;
constexpr std::uint32_t kColorOk = 0;
constexpr std::uint32_t kColorNoController = 2;
constexpr std::uint32_t kProControllerBody = 0x2D2D2D;
constexpr std::uint32_t kProControllerButtons = 0xE6E6E6;
constexpr std::uint32_t kAttributeConnected = 1;
constexpr std::uint32_t kAttributeWired = 2;

constexpr std::size_t kNpadStateSize = 0x28;      // NpadCommonState
constexpr std::size_t kKeyboardStateSize = 0x30;  // KeyboardState
constexpr std::size_t kTouchStateSize = 0x290;    // TouchScreenState

template <class T>
void Put(std::span<std::byte> bytes, std::size_t offset, const T& value) {
    std::memcpy(bytes.data() + offset, &value, sizeof value);
}

template <class T>
T Get(std::span<const std::byte> bytes, std::size_t offset) {
    T value{};
    std::memcpy(&value, bytes.data() + offset, sizeof value);
    return value;
}

std::uint64_t* Word(std::span<std::byte> bytes, std::size_t offset) {
    return reinterpret_cast<std::uint64_t*>(bytes.data() + offset);
}

// Pushes a sample into the ring buffer at `lifo`, whose entries hold states of `state.size()`
// bytes: numbered after the newest sample, written whole at the entry after the tail, and only
// then the tail and count published with release stores, so that a reader starting from the tail
// never sees part of a sample.
void PushSample(std::span<std::byte> memory, std::size_t lifo, std::span<std::byte> state) {
    const std::size_t entry_size = sizeof(std::uint64_t) + state.size();
    const std::uint64_t tail = __atomic_load_n(Word(memory, lifo + kLifoTail), __ATOMIC_RELAXED);
    const std::uint64_t count = __atomic_load_n(Word(memory, lifo + kLifoCount), __ATOMIC_RELAXED);
    const std::uint64_t number =
        count == 0 ? 1 : Get<std::uint64_t>(memory, lifo + kLifoEntries + (tail * entry_size)) + 1;
    const std::uint64_t next = (tail + 1) % kLifoSize;
    const std::size_t entry = lifo + kLifoEntries + (next * entry_size);
    Put(state, 0, number);
    std::memcpy(memory.data() + entry + sizeof(std::uint64_t), state.data(), state.size());
    __atomic_store_n(Word(memory, entry), number, __ATOMIC_RELEASE);
    __atomic_store_n(Word(memory, lifo + kLifoTail), next, __ATOMIC_RELEASE);
    __atomic_store_n(Word(memory, lifo + kLifoCount), std::min(count + 1, kLifoSize), __ATOMIC_RELEASE);
}

// NpadCommonState of player 1's Pro Controller.
std::array<std::byte, kNpadStateSize> NpadState(const NpadInput& input) {
    std::array<std::byte, kNpadStateSize> state{};
    Put(std::span(state), 0x08, input.buttons);
    Put(std::span(state), 0x10, input.stick_l_x);
    Put(std::span(state), 0x14, input.stick_l_y);
    Put(std::span(state), 0x18, input.stick_r_x);
    Put(std::span(state), 0x1C, input.stick_r_y);
    Put(std::span(state), 0x20, kAttributeConnected | kAttributeWired);
    return state;
}

// The memory as the console has it when the application first sees it: every ring buffer
// empty but for one sample, player 1 a Pro Controller at rest.
std::shared_ptr<SharedMemory> MakeHidMemory() {
    auto memory = std::make_shared<SharedMemory>(kHidMemorySize, kPermissionRead);
    const std::span<std::byte> bytes(memory->bytes);
    for (std::size_t npad = 0; npad < kNpadCount; ++npad) {
        for (std::size_t lifo = 0; lifo < kNpadCommonLifos; ++lifo) {
            const std::size_t at = kNpads + (npad * kNpadSize) + kNpadFullKeyLifo + (lifo * kNpadCommonLifoSize);
            Put(bytes, at + kLifoBufferCount, kLifoSize);
        }
    }
    const std::size_t player1 = kNpads;
    Put(bytes, player1 + kNpadStyleSet, kStyleFullKey);
    Put(bytes, player1 + kNpadFullKeyColor,
        std::array<std::uint32_t, 3>{kColorOk, kProControllerBody, kProControllerButtons});
    Put(bytes, player1 + kNpadJoyColor, kColorNoController);
    Put(bytes, player1 + kNpadDeviceType, kDeviceFullKey);
    std::array<std::byte, kNpadStateSize> npad = NpadState({});
    PushSample(bytes, player1 + kNpadFullKeyLifo, npad);
    Put(bytes, kKeyboard + kLifoBufferCount, kLifoSize);
    std::array<std::byte, kKeyboardStateSize> keyboard{};
    PushSample(bytes, kKeyboard, keyboard);
    Put(bytes, kTouchScreen + kLifoBufferCount, kLifoSize);
    std::array<std::byte, kTouchStateSize> touch{};
    PushSample(bytes, kTouchScreen, touch);
    return memory;
}

std::shared_ptr<SharedMemory> HidMemory(Kernel& kernel) {
    SystemState& system = kernel.system();
    const std::scoped_lock lock(system.hid_mutex);
    if (system.hid_memory == nullptr) {
        system.hid_memory = MakeHidMemory();
    }
    return system.hid_memory;
}

class AppletResource final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "hid::IAppletResource"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // GetSharedMemoryHandle -> a copied handle of the shared memory
                ctx.OutCopyHandle(HidMemory(ctx.kernel()));
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

class HidServer final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "hid"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // CreateAppletResource(u64 ARUID), the client's process ID -> IAppletResource
                ctx.OutObject(std::make_shared<AppletResource>());
                return;
            case 11:   // ActivateTouchScreen(u64 ARUID), and
            case 31:   // ActivateKeyboard(u64 ARUID): their ring buffers are written already
            case 100:  // SetSupportedNpadStyleSet(u32 styles, u64 ARUID): player 1 is full key whatever it says
            case 102:  // SetSupportedNpadIdType(u64 ARUID), the IDs in a pointer buffer: player 1 is among them
            case 103:  // ActivateNpad(u64 ARUID): player 1 is connected already
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

void PushNpadInput(Kernel& kernel, const NpadInput& input) {
    const std::shared_ptr<SharedMemory> memory = HidMemory(kernel);
    std::array<std::byte, kNpadStateSize> state = NpadState(input);
    kernel.UpdateSharedMemory(*memory,
                              [&](std::span<std::byte> bytes) { PushSample(bytes, kNpads + kNpadFullKeyLifo, state); });
}

std::shared_ptr<ServiceObject> MakeHidServer() { return std::make_shared<HidServer>(); }

}  // namespace biwa::rt::services
