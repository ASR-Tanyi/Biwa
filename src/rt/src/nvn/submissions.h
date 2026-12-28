// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"

namespace biwa::rt::nvn {

// What the game submits and presents, which the device records and runs in order on a thread of its
// own: recording a frame of hundreds of draws takes milliseconds, which the console's CPU does not
// spend on it, and the game goes on meanwhile. Each has a number (from 1), its place in that order,
// which syncs and waits name. The game's memory is read as they are recorded, so the game must leave
// alone what they read until it knows them to be done, as with the console's GPU.
//
// What the device cannot do is found out later than the call that asked for it: nothing after that
// is run, and every later call fails with what went wrong, which names the NVN function it was for.
class Submissions {
   public:
    explicit Submissions(gpu::Device& device);
    // Once all given are with the device.
    ~Submissions();
    Submissions(const Submissions&) = delete;
    Submissions& operator=(const Submissions&) = delete;
    Submissions(Submissions&&) = delete;
    Submissions& operator=(Submissions&&) = delete;

    // gpu::Device's functions of the same names, for the NVN function `function` (a literal).
    Result<std::uint64_t> Submit(std::vector<std::shared_ptr<const gpu::CommandList>> lists, std::string_view function);
    // Waits while kMostPresents are not with the device yet: a game that waits for nothing does not
    // get ahead of the device for good.
    Result<std::uint64_t> Present(std::shared_ptr<gpu::Texture> texture, gpu::Device::Origin origin,
                                  std::optional<gpu::Rect> crop, std::string_view function);
    // Waits up to `timeout_ns` for the GPU to be done with number `number` (0: nothing).
    Result<gpu::Device::Wait> WaitFor(std::uint64_t number, std::uint64_t timeout_ns);

    // The last number given (0 before the first).
    [[nodiscard]] std::uint64_t last() const;
    // Waits until all given so far are with the device.
    Status Finish();

    // For --stats: the device's times after the last presentation, and how long the game has waited
    // for this thread.
    [[nodiscard]] gpu::Device::HostTimes host_times() const;
    [[nodiscard]] std::uint64_t waited_ns() const { return waited_ns_; }

   private:
    static constexpr std::size_t kMostPresents = 2;

    struct Presentation {
        std::shared_ptr<gpu::Texture> texture;
        gpu::Device::Origin origin = gpu::Device::Origin::kUpperLeft;
        std::optional<gpu::Rect> crop;
    };
    struct Item {
        std::vector<std::shared_ptr<const gpu::CommandList>> lists;
        std::optional<Presentation> presentation;
        std::string_view function;
    };
    Result<std::uint64_t> Give(Item item);
    void Run();

    gpu::Device& device_;
    mutable std::mutex mutex_;  // guards what follows
    std::condition_variable given_;
    std::condition_variable passed_on_;
    std::deque<Item> items_;
    bool stopping_ = false;
    std::size_t presents_waiting_ = 0;
    std::uint64_t last_ = 0;
    std::uint64_t with_device_ = 0;  // the last number the device has, and
    // the device's numbers for it and those before it that a wait may still name.
    std::deque<std::pair<std::uint64_t, std::uint64_t>> device_numbers_;
    std::optional<Error> problem_;
    gpu::Device::HostTimes host_times_;
    std::atomic<std::uint64_t> waited_ns_{0};
    std::thread thread_;  // last: started once the rest is made
};

}  // namespace biwa::rt::nvn
