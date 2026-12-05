// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>

// What the console reports about itself (docs/design/05-runtime-os.md, "Reported system"), kept in
// one place so that the services answering from it agree: apm's performance mode and am's
// operation mode are both docked or both handheld.

namespace biwa::rt {

class SharedMemory;

// apm's performance modes: Normal is handheld, Boost docked.
inline constexpr std::uint32_t kPerformanceModeNormal = 0;
inline constexpr std::uint32_t kPerformanceModeBoost = 1;

// The performance configuration the console reports until one is set (switchbrew: the default of
// apm:sys GetCurrentPerformanceConfiguration): CPU 1020 MHz, GPU 307.2 MHz, memory 1331.2 MHz.
inline constexpr std::uint32_t kDefaultPerformanceConfiguration = 0x0002'0003;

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

    [[nodiscard]] std::uint32_t PerformanceMode() const {
        return docked ? kPerformanceModeBoost : kPerformanceModeNormal;
    }
};

}  // namespace biwa::rt
