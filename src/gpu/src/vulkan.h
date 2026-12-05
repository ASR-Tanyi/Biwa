// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <volk.h>

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"

// Vulkan inside the gpu module: volk's loader, a device's own table of device functions (so that
// two devices never share one), what a device keeps for textures and pools, and its submissions.

namespace biwa::gpu {

// "VK_ERROR_DEVICE_LOST"
std::string_view ResultName(VkResult result);

// An Errc::kIo error for a failed Vulkan call: "<what>: VK_ERROR_... (<n>)".
Error VulkanError(std::string_view what, VkResult result);

// The Vulkan device itself, shared by the device and by every image and buffer made on it, so that
// it outlives them all.
struct Core {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable vk{};  // the device's functions
    std::uint32_t queue_family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory{};

    Core() = default;
    ~Core();
    Core(const Core&) = delete;
    Core& operator=(const Core&) = delete;
    Core(Core&&) = delete;
    Core& operator=(Core&&) = delete;

    // Memory of a type `type_bits` allows with `required`, `preferred` too where there is one.
    Result<VkDeviceMemory> Allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags required,
                                    VkMemoryPropertyFlags preferred) const;
};

// A texture's image on the device, and the layout the commands submitted so far leave it in.
struct TextureBacking final : Backing {
    std::shared_ptr<Core> core;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    ~TextureBacking() override;
};

// A pool's buffer on the device: host-visible memory the pool's bytes are copied into before a
// submission, and the bytes the GPU wrote copied back from after it.
struct PoolBacking final : Backing {
    std::shared_ptr<Core> core;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::byte* mapped = nullptr;
    ~PoolBacking() override;
};

// Bytes the GPU writes into a pool, copied back to the game's memory when the submission is done.
struct WriteBack {
    std::shared_ptr<Pool> pool;
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
};

// A submission still running: its lists (with everything they name) and what it writes.
struct Pending {
    std::uint64_t number = 0;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    std::vector<std::shared_ptr<const CommandList>> lists;
    std::vector<WriteBack> write_backs;
};

struct Device::Impl {
    std::shared_ptr<Core> core;
    std::string description;

    std::mutex mutex;  // guards everything below, and the backings of what submissions name
    VkCommandPool command_pool = VK_NULL_HANDLE;
    VkSemaphore timeline = VK_NULL_HANDLE;  // signalled with each submission's number
    std::uint64_t submitted = 0;
    std::uint64_t retired = 0;  // the last submission whose writes were copied back
    std::deque<Pending> pending;
    // The state commands set, which lasts from list to list and submission to submission, as the
    // GPU's state does.
    std::vector<std::shared_ptr<Texture>> targets;

    Impl() = default;
    ~Impl();
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    // Copies back what the submissions done by `completed` wrote, and frees them; under `mutex`.
    void Retire(std::uint64_t completed);
};

}  // namespace biwa::gpu
