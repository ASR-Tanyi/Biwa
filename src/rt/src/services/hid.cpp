// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// hid, the input an application reads (docs/design/08-audio-input-media.md, "Input"): its shared
// memory, in the layout recent systems use (libnx's HidSharedMemory), with a wired Pro Controller
// (the console is docked) connected for each player the host has a controller for, or the handheld
// console for player 1 when the application supports that and not Pro Controllers, and the ring
// buffers their samples go into. The service itself only hands the memory out and takes the
// application's settings.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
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
constexpr std::size_t kPlayerCount = 8;
constexpr std::size_t kIndexHandheld = 8;
constexpr std::size_t kIndexOther = 9;
constexpr std::uint32_t kIdHandheld = 0x20;
constexpr std::uint32_t kIdOther = 0x10;

// NpadCondition, which newer SDKs read (GetNpadJoyHoldType, GetLastActiveNpadController): the npad
// last used and the Joy-Con hold type, each followed by a byte saying it is set (NpadNotConnected,
// 2202-0710, and 2202-0751 when not).
constexpr std::size_t kNpadCondition = 0x3E200;
constexpr std::size_t kConditionLastActive = 0x0;
constexpr std::size_t kConditionLastActiveSet = 0x4;
constexpr std::size_t kConditionHoldType = 0x8;
constexpr std::size_t kConditionHoldTypeSet = 0xC;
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
constexpr std::uint32_t kStyleHandheld = 2;
constexpr std::uint32_t kDeviceFullKey = 1;
constexpr std::uint32_t kDeviceHandheld = (1U << 2) | (1U << 3);  // HandheldLeft, HandheldRight
constexpr std::uint32_t kColorOk = 0;
constexpr std::uint32_t kColorNoController = 2;
constexpr std::uint32_t kProControllerBody = 0x2D2D2D;
constexpr std::uint32_t kProControllerButtons = 0xE6E6E6;
constexpr std::uint32_t kJoyConBody = 0x828282;
constexpr std::uint32_t kJoyConButtons = 0x0F0F0F;
// NpadAttribute: connected and wired, and for the handheld console, each Joy-Con connected and wired.
constexpr std::uint32_t kAttributesFullKey = 0x3;
constexpr std::uint32_t kAttributesHandheld = 0x3F;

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

// NpadCommonState: the input and the npad's attributes.
std::array<std::byte, kNpadStateSize> NpadState(const NpadInput& input, std::uint32_t attributes) {
    std::array<std::byte, kNpadStateSize> state{};
    Put(std::span(state), 0x08, input.buttons | StickButtons(input));
    Put(std::span(state), 0x10, input.stick_l_x);
    Put(std::span(state), 0x14, input.stick_l_y);
    Put(std::span(state), 0x18, input.stick_r_x);
    Put(std::span(state), 0x1C, input.stick_r_y);
    Put(std::span(state), 0x20, attributes);
    return state;
}

// What an npad is connected as.
enum class Connection : std::uint8_t { kNone, kFullKey, kHandheld };

std::size_t NpadOffset(std::size_t index) { return kNpads + (index * kNpadSize); }

// The ring buffer an npad's samples go into for what it is connected as.
std::size_t NpadLifo(std::size_t index, Connection as) {
    return NpadOffset(index) + kNpadFullKeyLifo + (as == Connection::kHandheld ? kNpadCommonLifoSize : 0);
}

// Where a player is (`player` 0 to 7) with what the application supports: the npad the player is on
// as a Pro Controller, or for the first npad the handheld console, or a Pro Controller there whatever
// it says when it supports neither; none otherwise.
struct Placement {
    std::size_t npad;
    Connection as;
};
std::optional<Placement> Place(const SystemState& system, std::size_t player) {
    const std::size_t npad = system.hid_player_npads.at(player);
    const bool full_key = (system.hid_styles & kStyleFullKey) != 0 && (system.hid_npads & (1U << npad)) != 0;
    const bool handheld = (system.hid_styles & kStyleHandheld) != 0 && (system.hid_npads & (1U << kIndexHandheld)) != 0;
    if (full_key) {
        return Placement{.npad = npad, .as = Connection::kFullKey};
    }
    if (npad == 0 && handheld) {
        return Placement{.npad = kIndexHandheld, .as = Connection::kHandheld};
    }
    if (npad == 0 && (system.hid_styles & (kStyleFullKey | kStyleHandheld)) == 0) {
        return Placement{.npad = 0, .as = Connection::kFullKey};
    }
    return std::nullopt;
}

// Connects or disconnects an npad: its style, colours and device type, and a sample at rest (with
// the attributes it has now) in its ring buffer.
void SetConnection(std::span<std::byte> bytes, std::size_t index, Connection as, Connection was) {
    const std::size_t npad = NpadOffset(index);
    switch (as) {
        case Connection::kNone:
            Put(bytes, npad + kNpadStyleSet, std::uint32_t{0});
            Put(bytes, npad + kNpadFullKeyColor, std::array<std::uint32_t, 3>{kColorNoController, 0, 0});
            Put(bytes, npad + kNpadJoyColor, std::array<std::uint32_t, 5>{kColorNoController, 0, 0, 0, 0});
            Put(bytes, npad + kNpadDeviceType, std::uint32_t{0});
            break;
        case Connection::kFullKey:
            Put(bytes, npad + kNpadStyleSet, kStyleFullKey);
            Put(bytes, npad + kNpadFullKeyColor,
                std::array<std::uint32_t, 3>{kColorOk, kProControllerBody, kProControllerButtons});
            Put(bytes, npad + kNpadJoyColor, std::array<std::uint32_t, 5>{kColorNoController, 0, 0, 0, 0});
            Put(bytes, npad + kNpadDeviceType, kDeviceFullKey);
            break;
        case Connection::kHandheld:
            Put(bytes, npad + kNpadStyleSet, kStyleHandheld);
            Put(bytes, npad + kNpadFullKeyColor, std::array<std::uint32_t, 3>{kColorOk, kJoyConBody, kJoyConButtons});
            Put(bytes, npad + kNpadJoyColor,
                std::array<std::uint32_t, 5>{kColorOk, kJoyConBody, kJoyConButtons, kJoyConBody, kJoyConButtons});
            Put(bytes, npad + kNpadDeviceType, kDeviceHandheld);
            break;
    }
    const Connection lifo = as == Connection::kNone ? was : as;
    const std::uint32_t attributes = as == Connection::kFullKey    ? kAttributesFullKey
                                     : as == Connection::kHandheld ? kAttributesHandheld
                                                                   : 0;
    std::array<std::byte, kNpadStateSize> state = NpadState({}, attributes);
    PushSample(bytes, NpadLifo(index, lifo), state);
}

// Connects the npads the players should be on and disconnects the rest, with hid_mutex held;
// returns the style-set events to signal for those that changed.
std::vector<std::shared_ptr<Event>> Reconcile(SystemState& system, std::span<std::byte> bytes) {
    std::array<Connection, kNpadCount> want{};
    for (std::size_t player = 0; player < kPlayerCount; ++player) {
        if (const auto at = system.hid_players.at(player) ? Place(system, player) : std::nullopt) {
            want.at(at->npad) = at->as;
        }
    }
    std::vector<std::shared_ptr<Event>> changed;
    for (std::size_t index = 0; index < kNpadCount; ++index) {
        if ((want.at(index) != Connection::kNone) == system.hid_connected.at(index)) {
            continue;
        }
        const Connection was = index == kIndexHandheld ? Connection::kHandheld : Connection::kFullKey;
        SetConnection(bytes, index, want.at(index), was);
        system.hid_connected.at(index) = want.at(index) != Connection::kNone;
        system.hid_vibration.at(index) = {};
        if (system.hid_connected.at(index) && (index == 0 || index == kIndexHandheld)) {
            Put(bytes, kNpadCondition + kConditionLastActive, index == 0 ? std::uint32_t{0} : kIdHandheld);
        }
        if (system.hid_style_events.at(index) != nullptr) {
            changed.push_back(system.hid_style_events.at(index));
        }
    }
    return changed;
}

// The memory as the console has it when the application first sees it, with hid_mutex held: every
// ring buffer empty, the npads of the players the host has a controller for connected with a
// sample at rest, and the keyboard and touch screen with one sample.
std::shared_ptr<SharedMemory> MakeHidMemory(SystemState& system) {
    auto memory = std::make_shared<SharedMemory>(kHidMemorySize, kPermissionRead);
    const std::span<std::byte> bytes(memory->bytes);
    for (std::size_t npad = 0; npad < kNpadCount; ++npad) {
        for (std::size_t lifo = 0; lifo < kNpadCommonLifos; ++lifo) {
            const std::size_t at = NpadOffset(npad) + kNpadFullKeyLifo + (lifo * kNpadCommonLifoSize);
            Put(bytes, at + kLifoBufferCount, kLifoSize);
        }
        Put(bytes, NpadOffset(npad) + kNpadFullKeyColor, kColorNoController);
        Put(bytes, NpadOffset(npad) + kNpadJoyColor, kColorNoController);
    }
    Put(bytes, kNpadCondition + kConditionLastActive, std::uint32_t{0});
    Put(bytes, kNpadCondition + kConditionLastActiveSet, std::uint8_t{1});
    Put(bytes, kNpadCondition + kConditionHoldType, kHoldVertical);
    Put(bytes, kNpadCondition + kConditionHoldTypeSet, std::uint8_t{1});
    system.hid_connected = {};
    Reconcile(system, bytes);  // no events yet
    Put(bytes, kKeyboard + kLifoBufferCount, kLifoSize);
    std::array<std::byte, kKeyboardStateSize> keyboard{};
    PushSample(bytes, kKeyboard, keyboard);
    Put(bytes, kTouchScreen + kLifoBufferCount, kLifoSize);
    std::array<std::byte, kTouchStateSize> touch{};
    PushSample(bytes, kTouchScreen, touch);
    return memory;
}

// An NpadIdType's index: No1 to No8 (0-7), Handheld (0x20) 8, Other (0x10) 9; stops for any other.
std::size_t NpadIndex(std::uint32_t id) {
    if (id < kPlayerCount) {
        return id;
    }
    if (id == kIdHandheld) {
        return kIndexHandheld;
    }
    if (id == kIdOther) {
        return kIndexOther;
    }
    StopRequest(std::format("hid: npad ID {:#x}", id));
}

std::shared_ptr<SharedMemory> HidMemory(Kernel& kernel) {
    SystemState& system = kernel.system();
    const std::scoped_lock lock(system.hid_mutex);
    if (system.hid_memory == nullptr) {
        system.hid_memory = MakeHidMemory(system);
    }
    return system.hid_memory;
}

// Changes what decides which npads are connected (with hid_mutex held), then connects and
// disconnects them to match and signals the style-set events of those that changed.
void UpdateNpads(Kernel& kernel, const std::function<void(SystemState&)>& change,
                 const std::function<void(SystemState&, std::span<std::byte>)>& then = {}) {
    const std::shared_ptr<SharedMemory> memory = HidMemory(kernel);
    std::vector<std::shared_ptr<Event>> changed;
    {
        SystemState& system = kernel.system();
        const std::scoped_lock lock(system.hid_mutex);
        change(system);
        kernel.UpdateSharedMemory(*memory, [&](std::span<std::byte> bytes) {
            changed = Reconcile(system, bytes);
            if (then) {
                then(system, bytes);
            }
        });
    }
    for (const std::shared_ptr<Event>& event : changed) {
        kernel.Signal(*event);
    }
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

// Keeps what a vibration device is asked for: a VibrationValue, the low band's amplitude and frequency
// (Hz) and then the high band's. A host's controller has a motor for each band, of one frequency.
constexpr std::size_t kVibrationValueSize = 0x10;
void SetVibration(SystemState& system, std::uint32_t handle, const std::array<float, 4>& value) {
    CheckVibrationHandle(handle);
    const std::size_t npad = NpadIndex((handle >> 8) & 0xFF);
    // Written so that a NaN is no vibration.
    const auto amplitude = [](float given) { return given > 0.0F ? std::min(given, 1.0F) : 0.0F; };
    const std::scoped_lock lock(system.hid_mutex);
    system.hid_vibration.at(npad).at((handle >> 16) & 0xFF) = {amplitude(value[0]), amplitude(value[2])};
}

// The vibration devices an application activates: all of them may be used at once.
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
            case 103:  // ActivateNpad(u64 ARUID): the npads are connected already, also for
            case 109:  // ActivateNpadWithRevision(s32 revision, u64 ARUID) of newer SDKs
                return;
            case 100: {  // SetSupportedNpadStyleSet(u32 styles, u64 ARUID)
                const auto styles = ctx.In<std::uint32_t>(0);
                UpdateNpads(ctx.kernel(), [&](SystemState& system) { system.hid_styles = styles; });
                return;
            }
            case 101: {  // GetSupportedNpadStyleSet(u64 ARUID), the client's process ID -> u32 styles
                SystemState& system = ctx.kernel().system();
                const std::scoped_lock lock(system.hid_mutex);
                ctx.Out(0, system.hid_styles);
                return;
            }
            case 102: {  // SetSupportedNpadIdType(u64 ARUID), the IDs (u32 each) in a pointer buffer
                const std::vector<std::byte> ids = ctx.Read(ctx.Pointer(0));
                if (ids.size() % 4 != 0) {
                    StopRequest(std::format("hid SetSupportedNpadIdType: {:#x} bytes of IDs", ids.size()));
                }
                std::uint32_t npads = 0;
                for (std::size_t i = 0; i < ids.size(); i += 4) {
                    npads |= 1U << NpadIndex(Get<std::uint32_t>(ids, i));
                }
                UpdateNpads(ctx.kernel(), [&](SystemState& system) { system.hid_npads = npads; });
                return;
            }
            case 106: {  // AcquireNpadStyleSetUpdateEventHandle(u32 ID, u64 ARUID, u64), the client's process ID
                // -> the npad's event's readable end, signaled when first acquired (the styles are
                // there to be read) and whenever the npad connects or disconnects
                const std::size_t index = NpadIndex(ctx.In<std::uint32_t>(0));
                SystemState& system = ctx.kernel().system();
                std::shared_ptr<Event> event;
                bool made = false;
                {
                    const std::scoped_lock lock(system.hid_mutex);
                    std::shared_ptr<Event>& slot = system.hid_style_events.at(index);
                    made = slot == nullptr;
                    if (made) {
                        slot = std::make_shared<Event>();
                    }
                    event = slot;
                }
                if (made) {
                    ctx.kernel().Signal(*event);
                }
                ctx.OutCopyHandle(event->readable);
                return;
            }
            case 107:  // DisconnectNpad(u32 ID, u64 ARUID), the client's process ID: a player's controller is
                       // the host's, which stays, as if it had connected again at once
                NpadIndex(ctx.In<std::uint32_t>(0));
                return;
            case 130: {  // SwapNpadAssignment(u32 ID, u32 ID, u64 ARUID), the client's process ID: the
                         // players on the two npads change places
                const std::size_t one = NpadIndex(ctx.In<std::uint32_t>(0));
                const std::size_t other = NpadIndex(ctx.In<std::uint32_t>(4));
                if (one >= kPlayerCount || other >= kPlayerCount) {
                    StopRequest(
                        std::format("hid SwapNpadAssignment of npads {} and {}: only the first eight are "
                                    "swapped yet",
                                    one, other));
                }
                UpdateNpads(ctx.kernel(), [&](SystemState& system) {
                    for (std::uint8_t& npad : system.hid_player_npads) {
                        npad = static_cast<std::uint8_t>(npad == one ? other : npad == other ? one : npad);
                    }
                });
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
            case 201:  // SendVibrationValue(VibrationDeviceHandle, VibrationValue, u64 ARUID)
                SetVibration(ctx.kernel().system(), ctx.In<std::uint32_t>(0), ctx.In<std::array<float, 4>>(4));
                return;
            case 206: {  // SendVibrationValues(u64 ARUID), the handles and their values (0x10 bytes
                // each) in pointer buffers
                const std::vector<std::byte> handles = ctx.Read(ctx.Pointer(0));
                if (handles.size() % 4 != 0 || ctx.Pointer(1).size != handles.size() / 4 * kVibrationValueSize) {
                    StopRequest(std::format("hid SendVibrationValues: {:#x} bytes of handles, {:#x} of values",
                                            handles.size(), ctx.Pointer(1).size));
                }
                const std::vector<std::byte> values = ctx.Read(ctx.Pointer(1));
                for (std::size_t i = 0; i < handles.size() / 4; ++i) {
                    SetVibration(ctx.kernel().system(), Get<std::uint32_t>(handles, 4 * i),
                                 Get<std::array<float, 4>>(values, kVibrationValueSize * i));
                }
                return;
            }
            case 203:  // CreateActiveVibrationDeviceList -> IActiveVibrationDeviceList
                ctx.OutObject(std::make_shared<ActiveVibrationDeviceList>());
                return;
            case 124: {  // SetNpadJoyAssignmentModeDual(u32 ID, u64 ARUID), the client's process ID
                const std::size_t npad = NpadOffset(NpadIndex(ctx.In<std::uint32_t>(0)));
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

void PushNpadInputs(Kernel& kernel, std::size_t first, std::span<const std::optional<NpadInput>> inputs) {
    if (first + inputs.size() > kPlayerCount) {
        StopRequest(std::format("hid: players {} to {}", first + 1, first + inputs.size()));
    }
    UpdateNpads(
        kernel,
        [&](SystemState& system) {
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                system.hid_players.at(first + i) = inputs[i].has_value();
            }
        },
        [&](SystemState& system, std::span<std::byte> bytes) {
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                const std::optional<Placement> at = inputs[i] ? Place(system, first + i) : std::nullopt;
                if (!at || !system.hid_connected.at(at->npad)) {
                    continue;
                }
                std::array<std::byte, kNpadStateSize> state =
                    NpadState(*inputs[i], at->as == Connection::kHandheld ? kAttributesHandheld : kAttributesFullKey);
                PushSample(bytes, NpadLifo(at->npad, at->as), state);
            }
        });
}

void PushNpadInput(Kernel& kernel, std::size_t player, const std::optional<NpadInput>& input) {
    PushNpadInputs(kernel, player, std::span(&input, 1));
}

std::vector<std::uint32_t> ConnectedNpads(Kernel& kernel) {
    HidMemory(kernel);  // which connects them, should the game not have asked for it yet
    SystemState& system = kernel.system();
    std::vector<std::uint32_t> connected;
    const std::scoped_lock lock(system.hid_mutex);
    if (system.hid_connected.at(kIndexHandheld)) {
        connected.push_back(kIdHandheld);
    }
    for (std::uint32_t npad = 0; npad < kPlayerCount; ++npad) {
        if (system.hid_connected.at(npad)) {
            connected.push_back(npad);
        }
    }
    return connected;
}

std::array<Vibration, 8> PlayersVibration(Kernel& kernel) {
    std::array<Vibration, 8> all{};
    SystemState& system = kernel.system();
    const std::scoped_lock lock(system.hid_mutex);
    for (std::size_t player = 0; player < kPlayerCount; ++player) {
        const std::optional<Placement> at = system.hid_players.at(player) ? Place(system, player) : std::nullopt;
        if (!at || !system.hid_connected.at(at->npad)) {
            continue;
        }
        for (const auto& [low, high] : system.hid_vibration.at(at->npad)) {
            all.at(player).low = std::max(all.at(player).low, low);
            all.at(player).high = std::max(all.at(player).high, high);
        }
    }
    return all;
}

std::shared_ptr<ServiceObject> MakeHidServer() { return std::make_shared<HidServer>(); }

}  // namespace biwa::rt::services
