// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The swapchain a device with a surface presents through (docs/design/06-gpu-nvn-vulkan.md,
// "Synchronisation and presentation"); the presentation itself is in submit.cpp.

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "biwa/gpu/device.h"
#include "vulkan.h"

namespace biwa::gpu {

VkPresentModeKHR PresentModeOf(const Core& core, PresentMode wanted) {
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    switch (wanted) {
        case PresentMode::kFifo:
            return VK_PRESENT_MODE_FIFO_KHR;
        case PresentMode::kMailbox:
            mode = VK_PRESENT_MODE_MAILBOX_KHR;
            break;
        case PresentMode::kImmediate:
            mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
            break;
    }
    std::uint32_t count = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(core.physical, core.surface, &count, nullptr);
    std::vector<VkPresentModeKHR> modes(count);
    vkGetPhysicalDeviceSurfacePresentModesKHR(core.physical, core.surface, &count, modes.data());
    return std::ranges::contains(modes, mode) ? mode : VK_PRESENT_MODE_FIFO_KHR;
}

void Device::Impl::DropSwapchain() {
    if (!swapchain || !core) {
        return;
    }
    const VolkDeviceTable& vk = core->vk;
    vk.vkDeviceWaitIdle(core->device);
    for (VkSemaphore semaphore : swapchain->rendered) {
        vk.vkDestroySemaphore(core->device, semaphore, nullptr);
    }
    for (VkSemaphore semaphore : swapchain->acquired) {
        vk.vkDestroySemaphore(core->device, semaphore, nullptr);
    }
    if (swapchain->handle != VK_NULL_HANDLE) {
        vk.vkDestroySwapchainKHR(core->device, swapchain->handle, nullptr);
    }
    swapchain->rendered.clear();
    swapchain->acquired.clear();
    swapchain->images.clear();
    swapchain->handle = VK_NULL_HANDLE;
    swapchain->extent = {};
    swapchain->next = 0;
}

namespace {

// A format of the surface's for the blit to write: 8-bit BGRA or RGBA in sRGB's colour space, in an
// sRGB format for sRGB textures (the blit decodes their texels and encodes them again, so their bytes
// reach the display as they are, as the console shows them) and a UNORM one for others. A surface
// with no sRGB format gets sRGB textures' texels decoded (darker than the console shows them).
std::optional<VkSurfaceFormatKHR> FormatFor(const Core& core, bool srgb) {
    std::uint32_t count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(core.physical, core.surface, &count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(core.physical, core.surface, &count, formats.data());
    constexpr std::array<VkFormat, 4> kSrgb = {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB,
                                               VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
    constexpr std::array<VkFormat, 2> kUnorm = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
    const std::span<const VkFormat> wanted =
        srgb ? std::span<const VkFormat>(kSrgb) : std::span<const VkFormat>(kUnorm);
    for (const VkFormat format : wanted) {
        for (const VkSurfaceFormatKHR& offered : formats) {
            if (offered.format == format && offered.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                return offered;
            }
        }
    }
    return std::nullopt;
}

}  // namespace

Status MakeSwapchain(Device::Impl& impl, bool srgb) {
    if (!impl.swapchain) {
        return Fail(Errc::kInvalidArgument, "a swapchain without a surface");
    }
    Device::Impl::Swapchain& chain = *impl.swapchain;
    const Core& core = *impl.core;
    const VolkDeviceTable& vk = core.vk;
    // The old one goes first: the device is idle, and what was submitted is copied back.
    vk.vkDeviceWaitIdle(core.device);
    impl.Retire(impl.submitted);
    impl.DropSwapchain();
    chain.srgb = srgb;
    chain.stale = false;
    chain.made_for = chain.size();

    VkSurfaceCapabilitiesKHR capabilities{.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR};
    if (const VkResult result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(core.physical, core.surface, &capabilities);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", result));
    }
    // The surface's size where it has one, else the window's, within what the surface allows.
    VkExtent2D extent = capabilities.currentExtent;
    if (extent.width == std::numeric_limits<std::uint32_t>::max()) {
        const auto [width, height] = chain.made_for;
        extent = {std::clamp(width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width),
                  std::clamp(height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height)};
        if (width == 0 || height == 0) {
            extent = {};
        }
    }
    if (extent.width == 0 || extent.height == 0) {
        return {};  // minimized: nothing is shown until the window has a size again
    }
    if ((capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0) {
        return Fail(Errc::kUnsupported, "a surface whose images frames cannot be blitted into");
    }
    const std::optional<VkSurfaceFormatKHR> format = FormatFor(core, srgb);
    if (!format) {
        return Fail(Errc::kUnsupported, "a surface with no 8-bit BGRA or RGBA format");
    }
    // One image more than the surface needs, so the game need not wait for the display's.
    std::uint32_t images = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount != 0) {
        images = std::min(images, capabilities.maxImageCount);
    }
    const VkSwapchainCreateInfoKHR info{.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
                                        .surface = core.surface,
                                        .minImageCount = images,
                                        .imageFormat = format->format,
                                        .imageColorSpace = format->colorSpace,
                                        .imageExtent = extent,
                                        .imageArrayLayers = 1,
                                        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                        .preTransform = capabilities.currentTransform,
                                        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
                                        .presentMode = chain.mode,
                                        .clipped = VK_TRUE};
    if ((capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) == 0) {
        return Fail(Errc::kUnsupported, "a surface that is not opaque");
    }
    if (const VkResult result = vk.vkCreateSwapchainKHR(core.device, &info, nullptr, &chain.handle);
        result != VK_SUCCESS) {
        chain.handle = VK_NULL_HANDLE;
        return std::unexpected(VulkanError("vkCreateSwapchainKHR", result));
    }
    chain.format = format->format;
    chain.extent = extent;
    std::uint32_t count = 0;
    vk.vkGetSwapchainImagesKHR(core.device, chain.handle, &count, nullptr);
    chain.images.resize(count);
    vk.vkGetSwapchainImagesKHR(core.device, chain.handle, &count, chain.images.data());

    const VkSemaphoreCreateInfo binary{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    const auto make = [&](std::vector<VkSemaphore>& semaphores, std::size_t how_many) -> Status {
        for (std::size_t i = 0; i < how_many; ++i) {
            VkSemaphore semaphore = VK_NULL_HANDLE;
            if (const VkResult result = vk.vkCreateSemaphore(core.device, &binary, nullptr, &semaphore);
                result != VK_SUCCESS) {
                return std::unexpected(VulkanError("vkCreateSemaphore", result));
            }
            semaphores.push_back(semaphore);
        }
        return {};
    };
    // An acquire semaphore is free again once the submission that waited on it is done: with at
    // most kInFlight submissions running at once, and a submission for each presentation, that one
    // is done kInFlight + 1 presentations later.
    if (Status made = make(chain.rendered, count); !made) {
        return made;
    }
    return make(chain.acquired, std::max<std::size_t>(count, Device::Impl::kInFlight) + 1);
}

}  // namespace biwa::gpu
