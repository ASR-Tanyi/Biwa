// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace biwa::rt {

// For --stats: what the guest's threads called in the runtime since the last presentation (NVN's
// functions but those that only record commands, and SVCs) and how long that took, to say where a
// slow frame's time went.
class CallTimes {
   public:
    struct Call {
        std::string_view name;
        std::thread::id thread;
        std::uint64_t count = 0;
        std::uint64_t ns = 0;
    };

    [[nodiscard]] static CallTimes& Get() {
        static CallTimes times;
        return times;
    }
    // Off until --stats asks for it.
    void Start() { on_.store(true, std::memory_order_relaxed); }
    [[nodiscard]] bool on() const { return on_.load(std::memory_order_relaxed); }

    void Add(std::string_view name, std::chrono::steady_clock::duration took) {
        const auto ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(took).count());
        const std::thread::id thread = std::this_thread::get_id();
        const std::scoped_lock lock(mutex_);
        // A name is one string, wherever it is called from.
        const auto end = calls_.begin() + static_cast<std::ptrdiff_t>(kept_);
        const auto at = std::find_if(calls_.begin(), end, [&](const Call& each) {
            return each.name.data() == name.data() && each.thread == thread;
        });
        if (at == end) {
            if (kept_ == calls_.size()) {
                return;
            }
            *at = {.name = name, .thread = thread};
            ++kept_;
        }
        ++at->count;
        at->ns += ns;
    }
    // Bytes read from the RomFS, whoever asked.
    void Read(std::uint64_t bytes) { read_.fetch_add(bytes, std::memory_order_relaxed); }

    struct Taken {
        std::vector<Call> calls;
        std::uint64_t read = 0;
    };
    // What was added since the last call.
    Taken Take() {
        const std::scoped_lock lock(mutex_);
        return {.calls = {calls_.begin(), calls_.begin() + static_cast<std::ptrdiff_t>(std::exchange(kept_, 0))},
                .read = read_.exchange(0, std::memory_order_relaxed)};
    }

   private:
    std::atomic<bool> on_{false};
    std::atomic<std::uint64_t> read_{0};
    std::mutex mutex_;
    std::array<Call, 256> calls_;  // more than the threads of a game call in a frame; others are not kept
    std::size_t kept_ = 0;
};

// Adds the time until it goes to the call `name`.
class CallTimer {
   public:
    explicit CallTimer(std::string_view name) : name_(name), on_(CallTimes::Get().on()) {
        if (on_) {
            start_ = std::chrono::steady_clock::now();
        }
    }
    ~CallTimer() {
        if (on_) {
            CallTimes::Get().Add(name_, std::chrono::steady_clock::now() - start_);
        }
    }
    CallTimer(const CallTimer&) = delete;
    CallTimer& operator=(const CallTimer&) = delete;
    CallTimer(CallTimer&&) = delete;
    CallTimer& operator=(CallTimer&&) = delete;

   private:
    std::string_view name_;
    bool on_;
    std::chrono::steady_clock::time_point start_;
};

}  // namespace biwa::rt
