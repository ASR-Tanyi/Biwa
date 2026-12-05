// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The Vulkan device: the loader opened through volk, the physical device chosen, the device made
// with what Biwa needs of Vulkan 1.3.

#include "biwa/gpu/device.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "vulkan.h"

namespace biwa::gpu {
namespace {

constexpr std::string_view kNoDevice = "no Vulkan 1.3 device: ";
#if defined(_WIN32)
constexpr std::string_view kLoader = "vulkan-1.dll";
#else
constexpr std::string_view kLoader = "libvulkan.so.1";
#endif

// The device extensions Biwa needs beyond Vulkan 1.3.
constexpr std::array<const char*, 1> kExtensions = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};

std::string VersionText(std::uint32_t version) {
    return std::format("{}.{}.{}", VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version),
                       VK_API_VERSION_PATCH(version));
}

// Opens the loader once for the process.
VkResult OpenLoader() {
    static std::once_flag once;
    static VkResult opened = VK_ERROR_INITIALIZATION_FAILED;
    std::call_once(once, [] { opened = volkInitialize(); });
    return opened;
}

struct Candidate {
    VkPhysicalDevice device = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties properties{};
    std::uint32_t queue_family = 0;
    int rank = 0;  // lower is better
};

int Rank(VkPhysicalDeviceType type) {
    switch (type) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
            return 0;
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
            return 1;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
            return 2;
        case VK_PHYSICAL_DEVICE_TYPE_CPU:
            return 3;
        default:
            return 4;
    }
}

// The device as a candidate, or why it is not one.
std::expected<Candidate, std::string> Examine(VkPhysicalDevice device) {
    Candidate candidate{.device = device};
    vkGetPhysicalDeviceProperties(device, &candidate.properties);
    if (candidate.properties.apiVersion < VK_API_VERSION_1_3) {
        return std::unexpected(std::format("Vulkan {}", VersionText(candidate.properties.apiVersion)));
    }

    std::uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> extensions(count);
    vkEnumerateDeviceExtensionProperties(device, nullptr, &count, extensions.data());
    for (const char* needed : kExtensions) {
        if (std::ranges::none_of(extensions, [&](const VkExtensionProperties& extension) {
                return std::strcmp(extension.extensionName, needed) == 0;
            })) {
            return std::unexpected(std::format("no {}", needed));
        }
    }

    VkPhysicalDeviceVulkan13Features features13{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features features12{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                                .pNext = &features13};
    VkPhysicalDeviceFeatures2 features{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &features12};
    vkGetPhysicalDeviceFeatures2(device, &features);
    if (features13.dynamicRendering == VK_FALSE || features13.synchronization2 == VK_FALSE ||
        features12.timelineSemaphore == VK_FALSE) {
        return std::unexpected("no dynamic rendering, synchronization2 or timeline semaphores");
    }

    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());
    const auto graphics = std::ranges::find_if(families, [](const VkQueueFamilyProperties& family) {
        return (family.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
    });
    if (graphics == families.end()) {
        return std::unexpected("no graphics queue");
    }
    candidate.queue_family = static_cast<std::uint32_t>(graphics - families.begin());
    candidate.rank = Rank(candidate.properties.deviceType);
    return candidate;
}

}  // namespace

std::string_view ResultName(VkResult result) {
    switch (result) {
        case VK_SUCCESS:
            return "VK_SUCCESS";
        case VK_NOT_READY:
            return "VK_NOT_READY";
        case VK_TIMEOUT:
            return "VK_TIMEOUT";
        case VK_ERROR_OUT_OF_HOST_MEMORY:
            return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
            return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED:
            return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_DEVICE_LOST:
            return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_MEMORY_MAP_FAILED:
            return "VK_ERROR_MEMORY_MAP_FAILED";
        case VK_ERROR_EXTENSION_NOT_PRESENT:
            return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT:
            return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_INCOMPATIBLE_DRIVER:
            return "VK_ERROR_INCOMPATIBLE_DRIVER";
        case VK_ERROR_FORMAT_NOT_SUPPORTED:
            return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        default:
            return "a VkResult";
    }
}

Error VulkanError(std::string_view what, VkResult result) {
    return {Errc::kIo, std::format("{}: {} ({})", what, ResultName(result), static_cast<int>(result))};
}

Device::Impl::~Impl() {
    if (device != VK_NULL_HANDLE) {
        vk.vkDeviceWaitIdle(device);
        vk.vkDestroyDevice(device, nullptr);
    }
    if (instance != VK_NULL_HANDLE) {
        vkDestroyInstance(instance, nullptr);
    }
}

Result<std::unique_ptr<Device>> Device::Create() {
    if (OpenLoader() != VK_SUCCESS) {
        return Fail(Errc::kUnsupported, std::format("{}no Vulkan loader ({})", kNoDevice, kLoader));
    }
    const std::uint32_t loader = volkGetInstanceVersion();
    if (loader < VK_API_VERSION_1_3) {
        return Fail(Errc::kUnsupported, std::format("{}the Vulkan loader is {}", kNoDevice, VersionText(loader)));
    }

    auto impl = std::make_unique<Impl>();
    const VkApplicationInfo application{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                        .pApplicationName = "Biwa",
                                        .pEngineName = "Biwa",
                                        .apiVersion = VK_API_VERSION_1_3};
    const VkInstanceCreateInfo instance_info{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                             .pApplicationInfo = &application};
    if (const VkResult result = vkCreateInstance(&instance_info, nullptr, &impl->instance); result != VK_SUCCESS) {
        if (result == VK_ERROR_INCOMPATIBLE_DRIVER) {
            return Fail(Errc::kUnsupported, std::format("{}the Vulkan loader found no driver", kNoDevice));
        }
        return std::unexpected(VulkanError("vkCreateInstance", result));
    }
    volkLoadInstanceOnly(impl->instance);

    std::uint32_t count = 0;
    vkEnumeratePhysicalDevices(impl->instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(impl->instance, &count, devices.data());
    std::optional<Candidate> best;
    std::string rejected;
    for (VkPhysicalDevice device : devices) {
        std::expected<Candidate, std::string> candidate = Examine(device);
        if (!candidate) {
            VkPhysicalDeviceProperties properties{};
            vkGetPhysicalDeviceProperties(device, &properties);
            rejected += std::format("{}{}: {}", rejected.empty() ? "" : "; ", properties.deviceName, candidate.error());
        } else if (!best || candidate->rank < best->rank) {
            best = *candidate;
        }
    }
    if (!best) {
        return Fail(Errc::kUnsupported,
                    std::format("{}{}", kNoDevice, rejected.empty() ? "the Vulkan loader lists none" : rejected));
    }

    const float priority = 1.0F;
    const VkDeviceQueueCreateInfo queue_info{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                             .queueFamilyIndex = best->queue_family,
                                             .queueCount = 1,
                                             .pQueuePriorities = &priority};
    VkPhysicalDeviceVulkan13Features features13{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                                .synchronization2 = VK_TRUE,
                                                .dynamicRendering = VK_TRUE};
    VkPhysicalDeviceVulkan12Features features12{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                                .pNext = &features13,
                                                .timelineSemaphore = VK_TRUE};
    const VkDeviceCreateInfo device_info{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                         .pNext = &features12,
                                         .queueCreateInfoCount = 1,
                                         .pQueueCreateInfos = &queue_info,
                                         .enabledExtensionCount = static_cast<std::uint32_t>(kExtensions.size()),
                                         .ppEnabledExtensionNames = kExtensions.data()};
    if (const VkResult result = vkCreateDevice(best->device, &device_info, nullptr, &impl->device);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateDevice", result));
    }
    volkLoadDeviceTable(&impl->vk, impl->device);
    impl->physical = best->device;
    impl->queue_family = best->queue_family;
    impl->vk.vkGetDeviceQueue(impl->device, impl->queue_family, 0, &impl->queue);
    impl->description = std::format("{}, Vulkan {}", static_cast<const char*>(best->properties.deviceName),
                                    VersionText(best->properties.apiVersion));
    return std::unique_ptr<Device>(new Device(std::move(impl)));
}

Device::Device(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Device::~Device() = default;

const std::string& Device::description() const { return impl_->description; }

}  // namespace biwa::gpu
