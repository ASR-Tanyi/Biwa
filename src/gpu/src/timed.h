// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <chrono>
#include <cstdint>

namespace biwa::gpu {

inline std::uint64_t Nanoseconds(std::chrono::steady_clock::duration duration) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count());
}
// Adds the time until it goes to `total`.
template <class T>
class Timed {
   public:
    explicit Timed(T& total) : total_(total) {}
    ~Timed() { total_ += Nanoseconds(std::chrono::steady_clock::now() - start_); }
    Timed(const Timed&) = delete;
    Timed& operator=(const Timed&) = delete;
    Timed(Timed&&) = delete;
    Timed& operator=(Timed&&) = delete;

   private:
    T& total_;
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

}  // namespace biwa::gpu
