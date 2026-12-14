// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// hid, the input an application reads (docs/design/08-audio-input-media.md, "Input"): its shared
// memory, in the layout recent systems use (libnx's HidSharedMemory), with a Pro Controller
// connected as player 1 (wired, as the console is docked), and the ring buffers its samples go
// into. The service itself only hands the memory out and takes the application's settings.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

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

// NpadCondition, which newer SDKs read (GetNpadJoyHoldType, GetLastActiveNpadController): the npad
// last used and the Joy-Con hold type, each followed by a byte saying it is set (NpadNotConnected,
// 2202-0710, and 2202-0751 when not).
constexpr std::size_t kNpadCondition = 0x3E200;
constexpr std::size_t kConditionLastActive = 0x0;
constexpr std::size_t kConditionLastActiveSet = 0x4;
constexpr std::size_t kConditionHoldType = 0x8;
constexpr std::size_t kConditionHoldTypeSet = 0xC;
constexpr std::uint32_t kNpadIdNo1 = 0;
constexpr std::uint32_t kHoldVertical = 0;  // the default
constexpr std::uint32_t kHoldHorizontal = 1;

// A ring buffer (Lifo): a header (unused, the entry count, the tail's index, how many entries
// hold samples), then the entries, each a sequence word and the state, which starts with its
// sample's number. The sequence word is odd while the entry is written and twice the sample's number
// once it is: the SDK's reader retries while it is odd, and when it changed around its copy.
constexpr std::size_t kLifoBufferCount = 0x08;
constexpr std::size_t kLifoTail = 0x10;
constexpr std::size_t kLifoCount = 0x18;
constexpr std::size_t kLifoEntries = 0x20;
constexpr std::uint64_t kLifoSize = 17;

// NpadInternalState.
constexpr std::size_t kNpadStyleSet = 0x0;
constexpr std::size_t kNpadJoyAssignmentMode = 0x4;  // 0 dual (the default), 1 single
constexpr std::size_t kNpadFullKeyColor = 0x8;       // attribute, main colour, sub colour
constexpr std::size_t kNpadJoyColor = 0x14;          // attribute, then each Joy-Con's colours
constexpr std::size_t kNpadFullKeyLifo = 0x28;       // then Handheld, JoyDual, JoyLeft, JoyRight, Palma, SystemExt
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
// bytes: numbered after the newest sample, written whole at the entry after the tail between its
// sequence word's odd and even values, and only then the tail and count published with release
// stores, so that a reader starting from the tail never sees part of a sample.
void PushSample(std::span<std::byte> memory, std::size_t lifo, std::span<std::byte> state) {
    const std::size_t entry_size = sizeof(std::uint64_t) + state.size();
    const std::uint64_t tail = __atomic_load_n(Word(memory, lifo + kLifoTail), __ATOMIC_RELAXED);
    const std::uint64_t count = __atomic_load_n(Word(memory, lifo + kLifoCount), __ATOMIC_RELAXED);
    const std::uint64_t number =
        count == 0 ? 1
                   : Get<std::uint64_t>(memory, lifo + kLifoEntries + (tail * entry_size) + sizeof(std::uint64_t)) + 1;
    const std::uint64_t next = (tail + 1) % kLifoSize;
    const std::size_t entry = lifo + kLifoEntries + (next * entry_size);
    Put(state, 0, number);
    __atomic_store_n(Word(memory, entry), (2 * number) - 1, __ATOMIC_RELEASE);  // being written
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(memory.data() + entry + sizeof(std::uint64_t), state.data(), state.size());
    __atomic_store_n(Word(memory, entry), 2 * number, __ATOMIC_RELEASE);
    __atomic_store_n(Word(memory, lifo + kLifoTail), next, __ATOMIC_RELEASE);
    __atomic_store_n(Word(memory, lifo + kLifoCount), std::min(count + 1, kLifoSize), __ATOMIC_RELEASE);
}

// NpadCommonState of player 1's Pro Controller.
// The buttons hid adds for a stick held towards a side (HidNpadButton's StickLLeft, Up, Right,
// Down from bit 16, then the right stick's), as a game's menus read them: past half the stick's
// range (Biwa's threshold).
std::uint64_t StickButtons(const NpadInput& input) {
    constexpr std::int32_t kHalf = 0x4000;
    const auto sides = [](std::int32_t x, std::int32_t y, unsigned first) {
        std::uint64_t bits = 0;
        bits |= x <= -kHalf ? std::uint64_t{1} << first : 0;
        bits |= y >= kHalf ? std::uint64_t{1} << (first + 1) : 0;
        bits |= x >= kHalf ? std::uint64_t{1} << (first + 2) : 0;
        bits |= y <= -kHalf ? std::uint64_t{1} << (first + 3) : 0;
        return bits;
    };
    return sides(input.stick_l_x, input.stick_l_y, 16) | sides(input.stick_r_x, input.stick_r_y, 20);
}

std::array<std::byte, kNpadStateSize> NpadState(const NpadInput& input) {
    std::array<std::byte, kNpadStateSize> state{};
    Put(std::span(state), 0x08, input.buttons | StickButtons(input));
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
    Put(bytes, kNpadCondition + kConditionLastActive, kNpadIdNo1);
    Put(bytes, kNpadCondition + kConditionLastActiveSet, std::uint8_t{1});
    Put(bytes, kNpadCondition + kConditionHoldType, kHoldVertical);
    Put(bytes, kNpadCondition + kConditionHoldTypeSet, std::uint8_t{1});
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

// An NpadIdType's npad in the shared memory: No1 to No8 (0-7), Other (0x10), Handheld (0x20);
// stops for any other.
std::size_t NpadAt(std::uint32_t id) {
    constexpr std::uint32_t kOther = 0x10;
    constexpr std::uint32_t kHandheld = 0x20;
    constexpr std::size_t kIndexHandheld = 8;
    constexpr std::size_t kIndexOther = 9;
    std::size_t index = 0;
    if (id < 8) {
        index = id;
    } else if (id == kHandheld) {
        index = kIndexHandheld;
    } else if (id == kOther) {
        index = kIndexOther;
    } else {
        StopRequest(std::format("hid: npad ID {:#x}", id));
    }
    return kNpads + (index * kNpadSize);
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

// A VibrationDeviceHandle: an npad's style index (one with vibration: full key, handheld, the
// Joy-Cons, GameCube, N64, the system's), its ID, and the device (left, right or none); stops for
// another.
void CheckVibrationHandle(std::uint32_t handle) {
    constexpr std::array<std::uint8_t, 9> kStyles = {3, 4, 5, 6, 7, 8, 13, 32, 33};
    constexpr std::uint8_t kDevices = 3;
    const auto style = static_cast<std::uint8_t>(handle);
    const auto id = static_cast<std::uint8_t>(handle >> 8);
    const auto device = static_cast<std::uint8_t>(handle >> 16);
    if (std::ranges::find(kStyles, style) == kStyles.end() || device >= kDevices ||
        (id >= 8 && id != 0x10 && id != 0x20)) {
        StopRequest(std::format("hid: vibration device handle {:#010x}", handle));
    }
}

// The vibration devices an application activates; nothing vibrates.
class ActiveVibrationDeviceList final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "hid::IActiveVibrationDeviceList"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // ActivateVibrationDevice(VibrationDeviceHandle)
                CheckVibrationHandle(ctx.In<std::uint32_t>(0));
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
            case 103:  // ActivateNpad(u64 ARUID): player 1 is connected already, also for
            case 109:  // ActivateNpadWithRevision(s32 revision, u64 ARUID) of newer SDKs
                return;
            case 106: {  // AcquireNpadStyleSetUpdateEventHandle(u32 ID, u64 ARUID, u64), the client's process ID
                // -> the event's readable end, signaled already: the styles are there to be read
                auto event = std::make_shared<Event>();
                ctx.kernel().Signal(*event);
                ctx.OutCopyHandle(event->readable);
                return;
            }
            case 120: {  // SetNpadJoyHoldType(u64 ARUID, u64 hold type), the client's process ID
                const auto hold = ctx.In<std::uint64_t>(8);
                if (hold != kHoldVertical && hold != kHoldHorizontal) {
                    StopRequest(std::format("hid SetNpadJoyHoldType({})", hold));
                }
                const auto value = static_cast<std::uint32_t>(hold);
                ctx.kernel().UpdateSharedMemory(*HidMemory(ctx.kernel()), [&](std::span<std::byte> bytes) {
                    Put(bytes, kNpadCondition + kConditionHoldType, value);
                });
                return;
            }
            case 200: {  // GetVibrationDeviceInfo(VibrationDeviceHandle) -> VibrationDeviceInfo: its type
                // (a linear resonant actuator for the Joy-Cons, full key and handheld; GameCube's
                // ERM; N64's), and for the first, its side
                const auto handle = ctx.In<std::uint32_t>(0);
                CheckVibrationHandle(handle);
                const auto style = static_cast<std::uint8_t>(handle);
                const auto device = static_cast<std::uint8_t>(handle >> 16);
                std::uint32_t type = 0;  // unknown
                std::uint32_t position = 0;
                if (style >= 3 && style <= 7) {
                    if (device == 2) {
                        StopRequest(std::format("hid GetVibrationDeviceInfo: handle {:#010x} names no side", handle));
                    }
                    type = 1;
                    position = device + 1U;  // left 1, right 2
                } else if (style == 8) {
                    type = 2;
                } else if (style == 13) {
                    type = 3;
                }
                ctx.Out(0, type);
                ctx.Out(4, position);
                return;
            }
            case 201:  // SendVibrationValue(VibrationDeviceHandle, VibrationValue, u64 ARUID): nothing vibrates
                CheckVibrationHandle(ctx.In<std::uint32_t>(0));
                return;
            case 206: {  // SendVibrationValues(u64 ARUID), the handles and their values (0x10 bytes
                // each) in pointer buffers: nothing vibrates
                const std::vector<std::byte> handles = ctx.Read(ctx.Pointer(0));
                constexpr std::size_t kValueSize = 0x10;
                if (handles.size() % 4 != 0 || ctx.Pointer(1).size != handles.size() / 4 * kValueSize) {
                    StopRequest(std::format("hid SendVibrationValues: {:#x} bytes of handles, {:#x} of values",
                                            handles.size(), ctx.Pointer(1).size));
                }
                for (std::size_t i = 0; i < handles.size(); i += 4) {
                    CheckVibrationHandle(Get<std::uint32_t>(handles, i));
                }
                return;
            }
            case 203:  // CreateActiveVibrationDeviceList -> IActiveVibrationDeviceList
                ctx.OutObject(std::make_shared<ActiveVibrationDeviceList>());
                return;
            case 124: {  // SetNpadJoyAssignmentModeDual(u32 ID, u64 ARUID), the client's process ID
                const std::size_t npad = NpadAt(ctx.In<std::uint32_t>(0));
                ctx.kernel().UpdateSharedMemory(*HidMemory(ctx.kernel()), [&](std::span<std::byte> bytes) {
                    Put(bytes, npad + kNpadJoyAssignmentMode, std::uint32_t{0});
                });
                return;
            }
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
