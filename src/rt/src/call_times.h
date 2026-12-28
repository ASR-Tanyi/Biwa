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

// For --stats: where the time of a guest thread's waits in the kernel went, in ns. What ended the wait
// was the signal of another guest thread, one of Biwa's own threads (the vsync's, audio's), or the
// time it was to last. Up to a guest thread's signal, that thread was at work (`working`) since it
// was itself woken, had been signalled but was not running yet (`starting`), and before that waited
// in its turn or did what it was woken for earlier (`behind`). Then this one had to wake up.
struct Waited {
    std::uint64_t working = 0;
    std::uint64_t starting = 0;
    std::uint64_t behind = 0;
    std::uint64_t biwa = 0;     // until a signal of Biwa's threads
    std::uint64_t timed = 0;    // until its time came
    std::uint64_t woken = 0;    // from the signal until it ran again,
    std::uint64_t late = 0;     // or from that time on
    std::uint64_t signals = 0;  // how many waits ended with a signal,
    std::uint64_t times = 0;    // and how many with their time
    std::uint64_t by = 0;       // the thread that signalled last (svcGetThreadId's number), or 0

    void Add(const Waited& other) {
        working += other.working;
        starting += other.starting;
        behind += other.behind;
        biwa += other.biwa;
        timed += other.timed;
        woken += other.woken;
        late += other.late;
        signals += other.signals;
        times += other.times;
        by = other.by;
    }

    using Clock = std::chrono::steady_clock;
    static std::uint64_t Ns(Clock::duration time) {
        return static_cast<std::uint64_t>(
            std::max<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(time).count(), 0));
    }
    // A wait from `began` that the guest thread `signaller` ends `now`, which was itself last
    // signalled at `signalled` and ran again at `ran`.
    static Waited Until(Clock::time_point now, Clock::time_point began, std::uint64_t signaller,
                        Clock::time_point signalled, Clock::time_point ran) {
        const Clock::time_point at_work = std::clamp(ran, began, now);
        const Clock::time_point start = std::clamp(signalled, began, at_work);
        return {.working = Ns(now - at_work),
                .starting = Ns(at_work - start),
                .behind = Ns(start - began),
                .signals = 1,
                .by = signaller};
    }
};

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
        Waited waited{};
    };
    // How long a thread waited for another at work.
    struct Worker {
        std::thread::id waiter;
        std::uint64_t worker = 0;  // svcGetThreadId's number
        std::uint64_t ns = 0;
    };

    [[nodiscard]] static CallTimes& Get() {
        static CallTimes times;
        return times;
    }
    // Off until --stats asks for it.
    void Start() { on_.store(true, std::memory_order_relaxed); }
    [[nodiscard]] bool on() const { return on_.load(std::memory_order_relaxed); }

    void Add(std::string_view name, std::chrono::steady_clock::duration took, const Waited& waited = {}) {
        const auto ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(took).count());
        const std::thread::id thread = std::this_thread::get_id();
        const std::scoped_lock lock(mutex_);
        if (waited.working != 0) {
            const auto last = workers_.begin() + static_cast<std::ptrdiff_t>(workers_kept_);
            const auto known = std::find_if(workers_.begin(), last, [&](const Worker& each) {
                return each.waiter == thread && each.worker == waited.by;
            });
            if (known != last) {
                known->ns += waited.working;
            } else if (last != workers_.end()) {
                *last = {.waiter = thread, .worker = waited.by, .ns = waited.working};
                ++workers_kept_;
            }
        }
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
        at->waited.Add(waited);
    }
    // A wait of this thread's, which the call it is in is told of as it ends (CallTimer).
    static void Wait(const Waited& waited) { t_waited.Add(waited); }
    [[nodiscard]] static Waited TakeWait() { return std::exchange(t_waited, {}); }
    // Bytes read from the RomFS, whoever asked.
    void Read(std::uint64_t bytes) { read_.fetch_add(bytes, std::memory_order_relaxed); }

    struct Taken {
        std::vector<Call> calls;
        std::vector<Worker> workers{};
        std::uint64_t read = 0;
    };
    // What was added since the last call.
    Taken Take() {
        const std::scoped_lock lock(mutex_);
        return {.calls = {calls_.begin(), calls_.begin() + static_cast<std::ptrdiff_t>(std::exchange(kept_, 0))},
                .workers = {workers_.begin(),
                            workers_.begin() + static_cast<std::ptrdiff_t>(std::exchange(workers_kept_, 0))},
                .read = read_.exchange(0, std::memory_order_relaxed)};
    }

   private:
    std::atomic<bool> on_{false};
    std::atomic<std::uint64_t> read_{0};
    std::mutex mutex_;
    std::array<Call, 256> calls_;  // more than the threads of a game call in a frame; others are not kept
    std::size_t kept_ = 0;
    std::array<Worker, 256> workers_{};
    std::size_t workers_kept_ = 0;
    static inline thread_local Waited t_waited;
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
            CallTimes::Get().Add(name_, std::chrono::steady_clock::now() - start_, CallTimes::TakeWait());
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
