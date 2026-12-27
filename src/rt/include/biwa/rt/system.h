// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// What the console reports about itself (docs/design/05-runtime-os.md, "Reported system"), kept in
// one place so that the services answering from it agree: apm's performance mode and am's
// operation mode are both docked or both handheld.

namespace biwa::rt {

class Event;
class SharedMemory;

// apm's performance modes: Normal is handheld, Boost docked.
inline constexpr std::uint32_t kPerformanceModeNormal = 0;
inline constexpr std::uint32_t kPerformanceModeBoost = 1;

// The one user (acc): an ID that is not all zeros, which Horizon takes for none (as AccountUid:
// [0] the low half, [1] the high half), and a nickname.
inline constexpr std::array<std::uint64_t, 2> kDefaultUser = {0x9D3A'51C6'7E20'84B1, 0x5B1E'0F47'C2A8'6D93};
inline constexpr std::string_view kDefaultUserNickname = "Player";

// The languages (set), by their codes: those of the first consoles, then those later ones added,
// which replaced zh-CN and zh-TW.
inline constexpr std::array<std::string_view, 18> kLanguageCodes = {
    "ja", "en-US", "fr",    "de",    "it",    "es",     "zh-CN",   "ko",      "nl",
    "pt", "ru",    "zh-TW", "en-GB", "fr-CA", "es-419", "zh-Hans", "zh-Hant", "pt-BR"};
inline constexpr std::string_view kDefaultLanguage = "en-US";
// The region: the United States, whatever the language.
inline constexpr std::int32_t kRegionCode = 1;  // RegionCode USA

// The performance configuration the console reports until one is set (switchbrew: the default of
// apm:sys GetCurrentPerformanceConfiguration): CPU 1020 MHz, GPU 307.2 MHz, memory 1331.2 MHz.
inline constexpr std::uint32_t kDefaultPerformanceConfiguration = 0x0002'0003;

// The display (vi) and its layers, which am makes too (the application's); NVN's presents signal
// its vsync event. Layer IDs count from 1; an open layer's binder in the relay service has its ID.
// The console's display refreshes 60 times a second. Its vsyncs, on the host's clock, are the
// multiples of that period from the clock's epoch: the vsync event (Kernel::StartVsync) is
// signalled at them, and presentations are shown at them (nvn::NextVsync).
inline constexpr std::chrono::nanoseconds kVsyncPeriod{16'666'667};
// The first vsync at `time` or after it.
inline std::chrono::steady_clock::time_point VsyncAtOrAfter(std::chrono::steady_clock::time_point time) {
    const auto since = std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch());
    const auto vsyncs = (since + kVsyncPeriod - std::chrono::nanoseconds(1)) / kVsyncPeriod;
    return std::chrono::steady_clock::time_point(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(vsyncs * kVsyncPeriod));
}

struct DisplayState {
    std::mutex mutex;
    std::uint64_t next_layer = 1;
    std::set<std::uint64_t> layers;
    std::set<std::uint64_t> open_layers;
    std::shared_ptr<Event> vsync;        // made when a client first asks for it, signalled from then on
    std::shared_ptr<Event> buffer_free;  // the binders' native handle, always signaled
};

// The user's fonts for the console's six (pl:u, SharedFontType: Standard for Japan, the US and Europe,
// Chinese Simplified, Extended Chinese Simplified, Chinese Traditional, Korean, and Nintendo Extended,
// the controllers' buttons in the private use area); none where the stand-in is used.
inline constexpr std::size_t kFontTypes = 6;
using SharedFonts = std::array<std::shared_ptr<const std::vector<std::byte>>, kFontTypes>;

// Where the players choose their controllers on the host (the window's key-map editor), for the
// controller applet a game opens.
class ControllerScreen {
   public:
    ControllerScreen() = default;
    virtual ~ControllerScreen() = default;
    ControllerScreen(const ControllerScreen&) = delete;
    ControllerScreen& operator=(const ControllerScreen&) = delete;
    ControllerScreen(ControllerScreen&&) = delete;
    ControllerScreen& operator=(ControllerScreen&&) = delete;
    // Opens it, saying `message`, or closes it; and whether the players have it open.
    virtual void Open(const std::string& message) = 0;
    virtual void Close() = 0;
    [[nodiscard]] virtual bool IsOpen() const = 0;
};

struct SystemState {
    // What the user sets, before the game starts (src/settings.h): the console's language, the one the
    // game is told to run in, the fonts, and whether it is docked, as a desktop is by default.
    std::string_view language = kDefaultLanguage;  // these two of kLanguageCodes
    std::string_view game_language = kDefaultLanguage;
    SharedFonts fonts;
    std::atomic<bool> docked{true};
    // Set before the game starts, for a run with a window.
    std::shared_ptr<ControllerScreen> controller_screen;
    // apm's performance configuration for each performance mode, and its CPU overclock switch.
    std::atomic<std::uint32_t> normal_configuration{kDefaultPerformanceConfiguration};
    std::atomic<std::uint32_t> boost_configuration{kDefaultPerformanceConfiguration};
    std::atomic<bool> cpu_overclock{false};
    // The time service's shared memory (the clocks), made when a client first asks for it.
    std::mutex time_mutex;
    std::shared_ptr<SharedMemory> time_memory;
    // The save data file systems open: their folders; one file system at a time may have each.
    std::mutex save_mutex;
    std::set<std::filesystem::path> open_saves;
    // hid's shared memory (the input), made when a client first asks for it, and what decides
    // which of its npads are connected (all guarded by hid_mutex): the players the host has a
    // controller for (player 1 until it says otherwise), the styles the application supports
    // (HidNpadStyleTag bits) and the npads (bits 0-7 No1 to No8, 8 Handheld, 9 Other), the npads
    // connected now (by index: No1 to No8, Handheld, Other), and each npad's style-set event.
    std::mutex hid_mutex;
    std::shared_ptr<SharedMemory> hid_memory;
    std::array<bool, 8> hid_players = {true};
    // The npad each player is on, its own until a game swaps two (SwapNpadAssignment).
    std::array<std::uint8_t, 8> hid_player_npads = {0, 1, 2, 3, 4, 5, 6, 7};
    std::uint32_t hid_styles = ~0U;
    std::uint32_t hid_npads = ~0U;
    std::array<bool, 10> hid_connected{};
    std::array<std::shared_ptr<Event>, 10> hid_style_events;
    // How strongly the game has each npad's vibration devices (left, right, or one of no side) vibrate
    // now: the amplitudes of the low and of the high band, 0 to 1.
    std::array<std::array<std::array<float, 2>, 3>, 10> hid_vibration{};
    // pl:u's shared memory (the shared fonts), made when a client first asks for it.
    std::mutex font_mutex;
    std::shared_ptr<SharedMemory> font_memory;
    DisplayState display;

    [[nodiscard]] std::uint32_t PerformanceMode() const {
        return docked ? kPerformanceModeBoost : kPerformanceModeNormal;
    }
};

}  // namespace biwa::rt
