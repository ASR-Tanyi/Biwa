// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <vector>

namespace biwa::rt::nvn {

// The time from each presentation to the next, for --stats: the worst since the last look, and the
// 99th percentile (of the last kKept, should there be more). A frame that misses one vsync shows as
// one vsync more; a stall as many.
class FrameTimes {
   public:
    using Time = std::chrono::steady_clock::duration;
    static constexpr std::size_t kKept = 1024;
    struct Summary {
        Time p99{};
        Time worst{};
    };

    // A presentation done at `at`, and the time since the last; the first one starts the clock.
    Time Shown(std::chrono::steady_clock::time_point at) {
        Time time{};
        if (last_ != std::chrono::steady_clock::time_point{}) {
            time = at - last_;
            times_.at(count_ % kKept) = time;
            ++count_;
            worst_ = std::max(worst_, time);
        }
        last_ = at;
        return time;
    }
    // What the frames since the last call took; zeros with none.
    Summary Take() {
        std::vector<Time> times(times_.begin(), times_.begin() + static_cast<std::ptrdiff_t>(std::min(count_, kKept)));
        Summary summary{.worst = worst_};
        if (!times.empty()) {
            const std::size_t rank = ((times.size() * 99) + 99) / 100;  // of times.size(), from 1
            const auto at = times.begin() + static_cast<std::ptrdiff_t>(rank - 1);
            std::ranges::nth_element(times, at);
            summary.p99 = *at;
        }
        count_ = 0;
        worst_ = {};
        return summary;
    }

   private:
    std::array<Time, kKept> times_{};
    std::size_t count_ = 0;
    Time worst_{};
    std::chrono::steady_clock::time_point last_{};
};

}  // namespace biwa::rt::nvn
