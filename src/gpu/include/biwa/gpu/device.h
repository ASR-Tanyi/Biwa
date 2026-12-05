// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "biwa/core/error.h"

// The Vulkan device Biwa renders with (docs/design/06-gpu-nvn-vulkan.md, "Vulkan requirements").
// The Vulkan loader is opened when the first device is made, not when the executable starts, so a
// game runs up to its first use of the GPU on a machine without Vulkan.

namespace biwa::gpu {

class Device {
   public:
    // A Vulkan 1.3 device with dynamic rendering, synchronization2, timeline semaphores and push
    // descriptors: a discrete GPU first, then an integrated one, then any other (a software
    // renderer such as lavapipe). Errc::kUnsupported, beginning "no Vulkan 1.3 device", when the
    // machine has no loader or no such device; Errc::kIo when Vulkan fails.
    static Result<std::unique_ptr<Device>> Create();
    ~Device();
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    Device(Device&&) = delete;
    Device& operator=(Device&&) = delete;

    // "llvmpipe (LLVM 20.1.2, 256 bits), Vulkan 1.4.318"
    [[nodiscard]] const std::string& description() const;

    struct Impl;  // in src/gpu/src/vulkan.h

   private:
    explicit Device(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace biwa::gpu
