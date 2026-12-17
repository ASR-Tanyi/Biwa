// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <string_view>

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

// The language and region (set): American English in the United States.
inline constexpr std::string_view kLanguageCode = "en-US";
inline constexpr std::int32_t kRegionCode = 1;  // RegionCode USA

// The performance configuration the console reports until one is set (switchbrew: the default of
// apm:sys GetCurrentPerformanceConfiguration): CPU 1020 MHz, GPU 307.2 MHz, memory 1331.2 MHz.
inline constexpr std::uint32_t kDefaultPerformanceConfiguration = 0x0002'0003;

// The display (vi) and its layers, which am makes too (the application's); NVN's presents signal
// its vsync event. Layer IDs count from 1; an open layer's binder in the relay service has its ID.
struct DisplayState {
    std::mutex mutex;
    std::uint64_t next_layer = 1;
    std::set<std::uint64_t> layers;
    std::set<std::uint64_t> open_layers;
    std::shared_ptr<Event> vsync;        // made when a client first asks for it
    std::shared_ptr<Event> buffer_free;  // the binders' native handle, always signaled
};

struct SystemState {
    // Docked by default, as on a desktop.
    std::atomic<bool> docked{true};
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
    std::uint32_t hid_styles = ~0U;
    std::uint32_t hid_npads = ~0U;
    std::array<bool, 10> hid_connected{};
    std::array<std::shared_ptr<Event>, 10> hid_style_events;
    // pl:u's shared memory (the shared fonts), made when a client first asks for it.
    std::mutex font_mutex;
    std::shared_ptr<SharedMemory> font_memory;
    DisplayState display;

    [[nodiscard]] std::uint32_t PerformanceMode() const {
        return docked ? kPerformanceModeBoost : kPerformanceModeNormal;
    }
};

}  // namespace biwa::rt
