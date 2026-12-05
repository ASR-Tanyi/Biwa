// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <volk.h>

#include <cstdint>
#include <string>
#include <string_view>

#include "biwa/core/error.h"
#include "biwa/gpu/device.h"

// Vulkan inside the gpu module: volk's loader, and a device's own table of device functions (so
// that two devices never share one).

namespace biwa::gpu {

// "VK_ERROR_DEVICE_LOST"
std::string_view ResultName(VkResult result);

// An Errc::kIo error for a failed Vulkan call: "<what>: VK_ERROR_...".
Error VulkanError(std::string_view what, VkResult result);

struct Device::Impl {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable vk{};  // the device's functions
    std::uint32_t queue_family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    std::string description;

    Impl() = default;
    ~Impl();
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;
};

}  // namespace biwa::gpu
