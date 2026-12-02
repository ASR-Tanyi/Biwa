// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>

#include "biwa/a64/lifted.h"

namespace biwa::rt {

// Host code running for guest code (an SVC's handler, a takeover, a hook, later the GPU's
// adapters) gets the host's default FP environment for its lifetime: the guest's raised flags go
// into FPSR first, and the guest's environment (its rounding mode, DAZ and FTZ in the fast path)
// comes back afterwards without the host's flags (rt_host_enter / rt_host_leave).
class HostFp {
   public:
    explicit HostFp(BiwaCpu& c) : c_(c), guest_(rt_host_enter(&c)) {}
    ~HostFp() { rt_host_leave(&c_, guest_); }
    HostFp(const HostFp&) = delete;
    HostFp& operator=(const HostFp&) = delete;
    HostFp(HostFp&&) = delete;
    HostFp& operator=(HostFp&&) = delete;

   private:
    BiwaCpu& c_;
    std::uint32_t guest_;
};

}  // namespace biwa::rt
