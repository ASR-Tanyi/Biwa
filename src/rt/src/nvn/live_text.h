// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <string>

namespace biwa::rt::nvn {

// A run's time as --stats tells it, in the window's title and in the log: minutes and seconds.
inline std::string RunTime(std::chrono::steady_clock::duration since_start) {
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(since_start).count();
    return std::format("{}:{:02}", seconds / 60, seconds % 60);
}

// How the game runs now, for its window's title: the frames presented a second of those it asks for
// (60, or 30 where most were for two vsyncs: a game that asks for 30 is not slow at 30), and the
// GPU's time a frame. `by_interval` counts the frames of the last `seconds` by the present interval
// they asked for: 0, 1, 2 and more.
inline std::string LiveText(const std::array<std::uint64_t, 4>& by_interval, double seconds, std::uint64_t gpu_ns) {
    const std::uint64_t frames = by_interval[0] + by_interval[1] + by_interval[2] + by_interval[3];
    if (frames == 0) {
        return "no frames";
    }
    const int asked = by_interval[2] * 2 > frames ? 30 : 60;
    return std::format("{:.0f} of {} fps, GPU {:.1f} ms a frame", static_cast<double>(frames) / seconds, asked,
                       static_cast<double>(gpu_ns) / 1e6 / static_cast<double>(frames));
}

// What the window's title says while the last runs' pipelines are made ahead of the draws, `made` of
// `recorded` so far; nothing once all are. Until then a scene may stutter.
inline std::string PreparingText(std::uint64_t made, std::uint64_t recorded) {
    return made < recorded ? std::format("preparing shaders {} of {}", made, recorded) : std::string();
}

}  // namespace biwa::rt::nvn
