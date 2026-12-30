// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "submissions.h"

#include <algorithm>

namespace biwa::rt::nvn {
namespace {

using Clock = std::chrono::steady_clock;

std::uint64_t Since(Clock::time_point start) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
}

}  // namespace

Submissions::Submissions(gpu::Device& device) : device_(device), thread_([this] { Run(); }) {}

Submissions::~Submissions() {
    {
        const std::scoped_lock lock(mutex_);
        stopping_ = true;
    }
    given_.notify_one();
    thread_.join();
}

Result<std::uint64_t> Submissions::Submit(std::vector<std::shared_ptr<const gpu::CommandList>> lists,
                                          std::string_view function) {
    return Give({.lists = std::move(lists), .presentation = {}, .function = function});
}

Result<std::uint64_t> Submissions::Present(std::shared_ptr<gpu::Texture> texture, gpu::Device::Origin origin,
                                           std::optional<gpu::Rect> crop, std::string_view function) {
    return Give({.lists = {},
                 .presentation = Presentation{.texture = std::move(texture), .origin = origin, .crop = crop},
                 .function = function});
}

Result<std::uint64_t> Submissions::Give(Item item) {
    std::uint64_t number = 0;
    {
        std::unique_lock lock(mutex_);
        if (item.presentation) {
            const auto room = [this] { return presents_waiting_ < kMostPresents || problem_; };
            if (!room()) {
                const Clock::time_point start = Clock::now();
                passed_on_.wait(lock, room);
                waited_ns_ += Since(start);
            }
            ++presents_waiting_;
        }
        if (problem_) {
            return std::unexpected(*problem_);
        }
        items_.push_back(std::move(item));
        number = ++last_;
    }
    given_.notify_one();
    return number;
}

void Submissions::Run() {
    std::unique_lock lock(mutex_);
    while (true) {
        given_.wait(lock, [this] { return stopping_ || !items_.empty(); });
        if (items_.empty()) {
            return;
        }
        {
            const Item item = std::move(items_.front());
            items_.pop_front();
            lock.unlock();
            Result<std::uint64_t> number =
                item.presentation
                    ? device_.Present(item.presentation->texture, item.presentation->origin, item.presentation->crop)
                    : device_.Submit(item.lists);
            const std::optional<gpu::Device::HostTimes> times =
                item.presentation ? std::optional(device_.host_times()) : std::nullopt;
            lock.lock();
            if (!number) {
                problem_ = std::move(number).error().WithContext(item.function);
                items_.clear();
                passed_on_.notify_all();
                return;
            }
            // The device runs a few submissions at once, so those long before are done; a wait for one
            // waits for the first kept.
            constexpr std::size_t kKept = 64;
            device_numbers_.emplace_back(++with_device_, *number);
            if (device_numbers_.size() > kKept) {
                device_numbers_.pop_front();
            }
            if (item.presentation) {
                --presents_waiting_;
                const std::chrono::nanoseconds image(times->display_wait_ns - host_times_.display_wait_ns);
                const std::chrono::nanoseconds handing(times->show_ns - host_times_.show_ns);
                if (display_queue_.Filled(image, handing)) {
                    display_filled_ = true;
                }
                host_times_ = *times;
            }
            lock.unlock();  // what the item was the last to hold goes without it
        }
        passed_on_.notify_all();
        lock.lock();
    }
}

Result<gpu::Device::Wait> Submissions::WaitFor(std::uint64_t number, std::uint64_t timeout_ns) {
    using Wait = gpu::Device::Wait;
    if (number == 0) {
        return Wait::kAlreadyDone;
    }
    const Clock::time_point start = Clock::now();
    std::uint64_t device_number = 0;
    {
        std::unique_lock lock(mutex_);
        const auto with_device = [&] { return with_device_ >= number || problem_; };
        if (!with_device()) {
            // Longer than the clock counts from now is for good.
            constexpr auto kLong = std::chrono::hours(24);
            if (timeout_ns >= static_cast<std::uint64_t>(std::chrono::nanoseconds(kLong).count())) {
                passed_on_.wait(lock, with_device);
            } else {
                passed_on_.wait_until(lock, start + std::chrono::nanoseconds(timeout_ns), with_device);
            }
            waited_ns_ += Since(start);
        }
        if (problem_) {
            return std::unexpected(*problem_);
        }
        if (with_device_ < number) {
            return Wait::kTimedOut;
        }
        const auto at =
            std::ranges::lower_bound(device_numbers_, number, {}, &std::pair<std::uint64_t, std::uint64_t>::first);
        device_number = at->second;
    }
    const std::uint64_t waited = Since(start);
    return device_.WaitFor(device_number, timeout_ns > waited ? timeout_ns - waited : 0);
}

std::uint64_t Submissions::last() const {
    const std::scoped_lock lock(mutex_);
    return last_;
}

Status Submissions::Finish() {
    std::unique_lock lock(mutex_);
    passed_on_.wait(lock, [this] { return with_device_ == last_ || problem_; });
    if (problem_) {
        return std::unexpected(*problem_);
    }
    return {};
}

gpu::Device::HostTimes Submissions::host_times() const {
    const std::scoped_lock lock(mutex_);
    return host_times_;
}

}  // namespace biwa::rt::nvn
