// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "../call_times.h"
#include "biwa/gpu/device.h"
#include "biwa/rt/system.h"

namespace biwa::rt::nvn {

// Which frames --stats tells of by themselves: each that took 100 ms or more, a stall any player sees;
// and one presented more than half a vsync after the one it was due at, a stutter, but then none for
// half a second, as the frames after it are late too until the game has caught up, and in a scene that
// is slow all along every frame is (which the stats line says). A frame that nvnWindowAcquireTexture
// began a vsync later (State::display_filled) was due a vsync later, so it is not late.
class SlowFrames {
   public:
    using Clock = std::chrono::steady_clock;
    [[nodiscard]] bool Tells(Clock::time_point presented, Clock::duration took, Clock::duration late) {
        if (took < kLong && (late <= kLate || presented - told_ < kApart)) {
            return false;
        }
        told_ = presented;
        return true;
    }

   private:
    static constexpr std::chrono::milliseconds kLong{100};
    static constexpr Clock::duration kLate = kVsyncPeriod / 2;
    static constexpr std::chrono::milliseconds kApart{500};
    Clock::time_point told_{};
};

// Where the time of the thread that presents goes, added up over frames (--stats): the game's own
// code (with the recording of its commands), NVN's functions that do more than that (submissions),
// waiting in the kernel for other threads, its other SVCs (services), and presenting (with the wait
// for the vsync, which is in nvnWindowAcquireTexture).
struct FrameParts {
    std::chrono::steady_clock::duration took{};
    std::chrono::steady_clock::duration presenting{};
    std::uint64_t nvn_ns = 0;
    std::uint64_t wait_ns = 0;
    std::uint64_t service_ns = 0;
    std::uint64_t vsync_ns = 0;
    // Where wait_ns went: the parts of its waits, their time and number by call, and Waited::working by
    // the thread at work. Then how late it woke for the vsync, and every guest thread's waits.
    Waited waited;
    std::map<std::string_view, std::pair<std::uint64_t, std::uint64_t>> waits;
    std::map<std::uint64_t, std::uint64_t> workers;
    std::uint64_t vsync_late_ns = 0;
    Waited every;

    void Add(std::chrono::steady_clock::duration frame, std::chrono::steady_clock::duration present,
             const CallTimes::Taken& called, std::thread::id presenter) {
        took += frame;
        presenting += present;
        for (const CallTimes::Worker& each : called.workers) {
            if (each.waiter == presenter) {
                workers[each.worker] += each.ns;
            }
        }
        for (const CallTimes::Call& call : called.calls) {
            const bool vsync = call.name == "nvnWindowAcquireTexture";
            if (!vsync) {
                every.Add(call.waited);
            }
            if (call.thread == presenter) {
                const bool waits_for =
                    call.name.starts_with("Wait") || call.name == "ArbitrateLock" || call.name == "SleepThread";
                const std::uint64_t ended = call.waited.signals + call.waited.times;
                if (vsync) {
                    vsync_late_ns += call.waited.late;
                } else if (waits_for && ended != 0) {
                    waited.Add(call.waited);
                    waits[call.name].first += call.ns;
                    waits[call.name].second += ended;
                }
                (vsync                          ? vsync_ns
                 : call.name.starts_with("nvn") ? nvn_ns
                 : waits_for                    ? wait_ns
                                                : service_ns) += call.ns;
            }
        }
    }
    // Averages of `frames` frames.
    [[nodiscard]] std::string Text(double frames) const {
        const auto of = [&](std::chrono::steady_clock::duration time) {
            return std::chrono::duration<double, std::milli>(time).count() / frames;
        };
        const auto ms = [&](std::uint64_t ns) { return static_cast<double>(ns) / 1e6 / frames; };
        const double own = of(took - presenting) - ms(nvn_ns + wait_ns + service_ns + vsync_ns);
        return std::format(
            "; a frame of the thread that presents, in ms: its own code {:.1f}, NVN {:.1f}, waiting for threads "
            "{:.1f}, other SVCs {:.1f}, presenting {:.1f}",
            std::max(own, 0.0), ms(nvn_ns), ms(wait_ns), ms(service_ns), of(presenting) + ms(vsync_ns));
    }
    // Where its waiting for threads goes, a frame: are they busy, or slow to wake up?
    [[nodiscard]] std::string WaitText(double frames) const {
        const auto ms = [&](std::uint64_t ns) { return static_cast<double>(ns) / 1e6 / frames; };
        const auto a_frame = [&](std::uint64_t count) { return static_cast<double>(count) / frames; };
        const auto us_each = [](std::uint64_t ns, std::uint64_t count) {
            return static_cast<double>(ns) / 1e3 / static_cast<double>(std::max<std::uint64_t>(count, 1));
        };
        std::string text = std::format(
            "; that waiting, in ms: for a thread at work {:.2f}, for one signalled but not awake yet {:.2f}, for one "
            "that waited in turn {:.2f}, for Biwa's own threads {:.2f}, for a time {:.2f}, then to wake up after a "
            "signal {:.2f}, after a time {:.2f}; by call:",
            ms(waited.working), ms(waited.starting), ms(waited.behind), ms(waited.biwa), ms(waited.timed),
            ms(waited.woken), ms(waited.late));
        std::vector<std::pair<std::string_view, std::pair<std::uint64_t, std::uint64_t>>> calls(waits.begin(),
                                                                                                waits.end());
        std::ranges::sort(calls, std::ranges::greater{}, [](const auto& each) { return each.second.first; });
        for (const auto& [name, call] : calls) {
            text += std::format(" {} {:.2f} ({:.1f} waits)", name, ms(call.first), a_frame(call.second));
        }
        text += "; at work:";
        constexpr std::size_t kMost = 4;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> busiest(workers.begin(), workers.end());
        std::ranges::sort(busiest, std::ranges::greater{}, &std::pair<std::uint64_t, std::uint64_t>::second);
        for (const auto& [thread, ns] : std::span(busiest).first(std::min(busiest.size(), kMost))) {
            text += std::format(" thread {} {:.2f}", thread, ms(ns));
        }
        return text + std::format(
                          "; every thread's waking up: {:.0f} times a frame after a signal, {:.0f} us each, "
                          "and {:.0f} after a time, {:.0f} us each; {:.2f} ms late for the vsync",
                          a_frame(every.signals), us_each(every.woken, every.signals), a_frame(every.times),
                          us_each(every.late, every.times), ms(vsync_late_ns));
    }
};

// Where such a frame's time went, `late` for its vsync: `gpu` between it and the one before, `called`
// by the guest's threads meanwhile, `presenter` being the one that presents (whose other time is the
// game's own code). A call's time may hold a submission's.
inline std::string SlowFrame(std::chrono::steady_clock::duration took, std::chrono::steady_clock::duration late,
                             std::chrono::steady_clock::duration presenting, const gpu::Device::HostTimes& before,
                             const gpu::Device::HostTimes& after, CallTimes::Taken called, std::thread::id presenter) {
    const auto ms = [](std::uint64_t ns) { return static_cast<double>(ns) / 1e6; };
    const auto of = [&](std::uint64_t gpu::Device::HostTimes::* time) { return ms(after.*time - before.*time); };
    const auto in_ms = [](std::chrono::steady_clock::duration time) {
        return std::chrono::duration<double, std::milli>(time).count();
    };
    using Times = gpu::Device::HostTimes;
    const auto megabytes = [&](std::uint64_t Times::* bytes) {
        return static_cast<double>(after.*bytes - before.*bytes) / 1e6;
    };
    std::string text = std::format(
        "biwa: slow frame: {:.0f} ms, {:.0f} late; submissions: recording on their own thread {:.0f} ms ({:.0f} of it "
        "waiting for "
        "pipelines), making "
        "images and buffers {:.0f} (creating images {:.0f}, binding them {:.0f}), waiting for textures {:.0f}, handing "
        "over {:.0f}, letting go {:.0f}, waiting for "
        "the GPU {:.0f}, for the display {:.0f}; {} memory allocations {:.0f} ms, {} freed {:.0f} ms; {} pipelines "
        "made, {} textures uploaded "
        "({:.1f} MB, {:.1f} of it decoded, {:.1f} decoded before; {:.1f} MB decoded by the GPU); presenting {:.0f} ms",
        in_ms(took), in_ms(late), of(&Times::record_ns), of(&Times::pipeline_wait_ns), of(&Times::make_ns),
        of(&Times::create_ns), of(&Times::bind_ns), of(&Times::upload_wait_ns), of(&Times::submit_ns),
        of(&Times::retire_ns), of(&Times::wait_ns), of(&Times::display_wait_ns) + of(&Times::show_ns),
        after.allocations - before.allocations, of(&Times::allocate_ns), after.frees - before.frees,
        of(&Times::free_ns), after.pipelines - before.pipelines, after.uploads - before.uploads,
        megabytes(&Times::upload_bytes), megabytes(&Times::decoded_bytes), megabytes(&Times::kept_bytes),
        megabytes(&Times::device_decoded_bytes), in_ms(presenting));
    // The longest calls first, those of a millisecond or more.
    constexpr std::size_t kMost = 8;
    std::ranges::sort(called.calls, std::ranges::greater{}, &CallTimes::Call::ns);
    std::uint64_t in_calls = 0;
    for (const bool presents : {true, false}) {
        text += presents ? "; this thread's calls:" : "; other threads':";
        std::size_t told = 0;
        for (const CallTimes::Call& call : called.calls) {
            if ((call.thread == presenter) != presents) {
                continue;
            }
            in_calls += presents ? call.ns : 0;
            if (call.ns >= 1'000'000 && told < kMost) {
                text += std::format("{} {} {:.0f} ms ({})", told == 0 ? "" : ",", call.name, ms(call.ns), call.count);
                ++told;
            }
        }
        if (told == 0) {
            text += " none long";
        }
        if (presents) {
            text += std::format("; its own code {:.0f} ms", std::max(in_ms(took - presenting) - ms(in_calls), 0.0));
        }
    }
    text += std::format("; {:.1f} MB read from the RomFS\n", static_cast<double>(called.read) / 1e6);
    return text;
}

}  // namespace biwa::rt::nvn
