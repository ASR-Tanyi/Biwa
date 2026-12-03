// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <functional>
#include <memory>

#include "biwa/core/error.h"

// Host threads for guest threads (docs/design/05-runtime-os.md, "Threads"): recompiled calls nest
// on the host stack as guest calls do on the guest's, so each gets a large stack, reserved and
// committed only as it grows (CreateThread with STACK_SIZE_PARAM_IS_A_RESERVATION on Windows).

namespace biwa::platform {

inline constexpr std::size_t kGuestThreadStack = std::size_t{256} << 20;

class HostThread {
   public:
    HostThread() = default;
    ~HostThread();  // detaches a thread nobody joined
    HostThread(const HostThread&) = delete;
    HostThread& operator=(const HostThread&) = delete;
    HostThread(HostThread&& other) noexcept;
    HostThread& operator=(HostThread&& other) noexcept;

    // Starts `body` on a new thread with `stack_size` bytes of stack reserved, prepared for fault
    // handlers (PrepareThreadForFaults, biwa/platform/fault.h). Errc::kIo when the
    // system would not start it.
    static Result<HostThread> Start(std::function<void()> body, std::size_t stack_size = kGuestThreadStack);

    // Waits for the thread to end. Once only.
    void Join();
    [[nodiscard]] bool joinable() const { return handle_ != nullptr; }

   private:
    void* handle_ = nullptr;  // HANDLE, or a heap pthread_t
};

}  // namespace biwa::platform
