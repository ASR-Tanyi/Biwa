// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The Vulkan device: the loader opened through volk, the physical device chosen, the device made
// with what Biwa needs of Vulkan 1.3.

#include "biwa/gpu/device.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "astc.h"
#include "biwa/core/file.h"
#include "biwa/core/record_file.h"
#include "biwa/core/version.h"
#include "pipelines.h"
#include "timed.h"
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
    int rank = 0;             // lower is better
    bool bc = false;          // textureCompressionBC
    bool anisotropy = false;  // samplerAnisotropy
    // shaderStorageImageWriteWithoutFormat: translated shaders store to images in their own format
    bool storage_images = false;
    bool mirror_clamp = false;
    bool depth_bias_clamp = false;
    bool depth_clamp = false;
    bool indirect_instance = false;  // drawIndirectFirstInstance
    bool logic_ops = false;          // logicOp
    bool independent_blend = false;  // independentBlend
    bool statistics = false;         // pipelineStatisticsQuery
    // VK_EXT_graphics_pipeline_library, where it links quickly and libraries need not agree on how
    // varyings are interpolated (translated vertex stages do not know).
    bool pipeline_libraries = false;
    // What translated shaders that read storage buffers ask for (docs/design/07-shaders.md):
    bool variable_pointers = false;  // variablePointersStorageBuffer
    bool vertex_storage = false;     // vertexPipelineStoresAndAtomics
    bool fragment_storage = false;   // fragmentStoresAndAtomics
    FloatControls float_controls;
    // VK_EXT_external_memory_host's alignment of the host memory it imports (0: no such extension)
    VkDeviceSize host_import_alignment = 0;
    bool memory_budget = false;  // VK_EXT_memory_budget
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

// The device as a candidate, or why it is not one; with a surface, it must present to it.
std::expected<Candidate, std::string> Examine(VkPhysicalDevice device, VkSurfaceKHR surface) {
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
    if (surface != VK_NULL_HANDLE && std::ranges::none_of(extensions, [](const VkExtensionProperties& extension) {
            return std::strcmp(extension.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0;
        })) {
        return std::unexpected(std::format("no {}", VK_KHR_SWAPCHAIN_EXTENSION_NAME));
    }

    VkPhysicalDeviceVulkan13Features features13{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features features12{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                                .pNext = &features13};
    VkPhysicalDeviceVulkan11Features features11{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                                .pNext = &features12};
    VkPhysicalDeviceFeatures2 features{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &features11};
    vkGetPhysicalDeviceFeatures2(device, &features);
    candidate.bc = features.features.textureCompressionBC == VK_TRUE;
    candidate.anisotropy = features.features.samplerAnisotropy == VK_TRUE;
    candidate.storage_images = features.features.shaderStorageImageWriteWithoutFormat == VK_TRUE;
    candidate.mirror_clamp = features12.samplerMirrorClampToEdge == VK_TRUE;
    candidate.depth_bias_clamp = features.features.depthBiasClamp == VK_TRUE;
    candidate.depth_clamp = features.features.depthClamp == VK_TRUE;
    candidate.indirect_instance = features.features.drawIndirectFirstInstance == VK_TRUE;
    candidate.logic_ops = features.features.logicOp == VK_TRUE;
    candidate.independent_blend = features.features.independentBlend == VK_TRUE;
    candidate.statistics = features.features.pipelineStatisticsQuery == VK_TRUE;
    candidate.variable_pointers = features11.variablePointersStorageBuffer == VK_TRUE;
    candidate.vertex_storage = features.features.vertexPipelineStoresAndAtomics == VK_TRUE;
    candidate.fragment_storage = features.features.fragmentStoresAndAtomics == VK_TRUE;
    // Translated shaders declare ImageGatherExtended whatever they do (yuzu's recompiler).
    if (features.features.shaderImageGatherExtended == VK_FALSE) {
        return std::unexpected("no shaderImageGatherExtended");
    }
    // Translated shaders read the console's instance IDs as Vulkan's instance index less the base
    // instance (docs/design/07-shaders.md).
    if (features11.shaderDrawParameters == VK_FALSE) {
        return std::unexpected("no shaderDrawParameters");
    }
    // Translated shaders keep the console's 64-bit integers (docs/design/07-shaders.md).
    if (features.features.shaderInt64 == VK_FALSE) {
        return std::unexpected("no shaderInt64");
    }
    const auto has = [&](const char* name) {
        return std::ranges::any_of(extensions, [&](const VkExtensionProperties& extension) {
            return std::strcmp(extension.extensionName, name) == 0;
        });
    };
    const bool host_import = has(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    candidate.memory_budget = has(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    if (has(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) && has(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME)) {
        VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT libraries{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 with{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &libraries};
        vkGetPhysicalDeviceFeatures2(device, &with);
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT linking{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 of{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &linking};
        vkGetPhysicalDeviceProperties2(device, &of);
        candidate.pipeline_libraries = libraries.graphicsPipelineLibrary == VK_TRUE &&
                                       linking.graphicsPipelineLibraryFastLinking == VK_TRUE &&
                                       linking.graphicsPipelineLibraryIndependentInterpolationDecoration == VK_TRUE;
    }
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_memory{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceSubgroupProperties subgroups{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES,
                                                 .pNext = host_import ? &host_memory : nullptr};
    VkPhysicalDeviceFloatControlsProperties floats{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES,
                                                   .pNext = &subgroups};
    VkPhysicalDeviceProperties2 properties{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &floats};
    vkGetPhysicalDeviceProperties2(device, &properties);
    // Translated shaders read the warp through the subgroup: its votes, ballots, lane masks and
    // shuffles (docs/design/07-shaders.md).
    constexpr VkSubgroupFeatureFlags kSubgroupOperations =
        VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_VOTE_BIT | VK_SUBGROUP_FEATURE_BALLOT_BIT |
        VK_SUBGROUP_FEATURE_SHUFFLE_BIT;
    // (lavapipe has them only in fragment and compute stages, where games read the warp.)
    constexpr VkShaderStageFlags kSubgroupStages = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
    if ((subgroups.supportedOperations & kSubgroupOperations) != kSubgroupOperations ||
        (subgroups.supportedStages & kSubgroupStages) != kSubgroupStages) {
        return std::unexpected("no subgroup votes, ballots and shuffles in fragment and compute stages");
    }
    candidate.host_import_alignment = host_import ? host_memory.minImportedHostPointerAlignment : 0;
    candidate.float_controls = {
        .denorm_flush_32 = floats.shaderDenormFlushToZeroFloat32 == VK_TRUE,
        .denorm_preserve_32 = floats.shaderDenormPreserveFloat32 == VK_TRUE,
        .signed_zero_inf_nan_32 = floats.shaderSignedZeroInfNanPreserveFloat32 == VK_TRUE,
        .separate_denorms = floats.denormBehaviorIndependence != VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE,
        .separate_rounding = floats.roundingModeIndependence != VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE};
    if (features13.dynamicRendering == VK_FALSE || features13.synchronization2 == VK_FALSE ||
        features12.timelineSemaphore == VK_FALSE) {
        return std::unexpected("no dynamic rendering, synchronization2 or timeline semaphores");
    }
    // Translated shaders read uniform buffers as arrays of 4-byte words (docs/design/07-shaders.md).
    if (features12.uniformBufferStandardLayout == VK_FALSE) {
        return std::unexpected("no uniformBufferStandardLayout");
    }

    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());
    // A graphics queue, which presents to the surface too.
    const auto presents = [&](std::uint32_t family) {
        VkBool32 supported = VK_FALSE;
        return surface == VK_NULL_HANDLE ||
               (vkGetPhysicalDeviceSurfaceSupportKHR(device, family, surface, &supported) == VK_SUCCESS &&
                supported == VK_TRUE);
    };
    const auto graphics = std::ranges::find_if(families, [&](const VkQueueFamilyProperties& family) {
        return (family.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 &&
               presents(static_cast<std::uint32_t>(&family - families.data()));
    });
    if (graphics == families.end()) {
        return std::unexpected(surface == VK_NULL_HANDLE ? "no graphics queue" : "no graphics queue that presents");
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
        case VK_ERROR_SURFACE_LOST_KHR:
            return "VK_ERROR_SURFACE_LOST_KHR";
        case VK_ERROR_OUT_OF_DATE_KHR:
            return "VK_ERROR_OUT_OF_DATE_KHR";
        case VK_SUBOPTIMAL_KHR:
            return "VK_SUBOPTIMAL_KHR";
        default:
            return "a VkResult";
    }
}

Error VulkanError(std::string_view what, VkResult result) {
    return {Errc::kIo, std::format("{}: {} ({})", what, ResultName(result), static_cast<int>(result))};
}

Core::~Core() {
    pipelines.reset();  // its workers stopped, and what it made destroyed, while the device lasts
    if (pipeline_cache != VK_NULL_HANDLE) {
        vk.vkDestroyPipelineCache(device, pipeline_cache, nullptr);
    }
    for (const auto& [desc, sampler] : samplers) {
        vk.vkDestroySampler(device, sampler, nullptr);
    }
    vmaDestroyAllocator(allocator);  // nothing for none
    if (device != VK_NULL_HANDLE) {
        vk.vkDestroyDevice(device, nullptr);
    }
    if (surface != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance, surface, nullptr);
    }
    if (instance != VK_NULL_HANDLE) {
        vkDestroyInstance(instance, nullptr);
    }
}

namespace {

// The most a frame that needs a new block waits for: smaller than the allocator's own 256 MB. (The
// first blocks are smaller still.)
constexpr VkDeviceSize kMemoryBlock = VkDeviceSize{64} * 1024 * 1024;

}  // namespace

Status Core::MakeAllocator() {
    const VmaVulkanFunctions functions{.vkGetInstanceProcAddr = vkGetInstanceProcAddr,
                                       .vkGetDeviceProcAddr = vkGetDeviceProcAddr};
    const VmaDeviceMemoryCallbacks counted{.pfnAllocate = [](VmaAllocator, std::uint32_t, VkDeviceMemory, VkDeviceSize,
                                                             void* live) { ++static_cast<Live*>(live)->allocations; },
                                           .pfnFree = [](VmaAllocator, std::uint32_t, VkDeviceMemory, VkDeviceSize,
                                                         void* live) { ++static_cast<Live*>(live)->frees; },
                                           .pUserData = &live};
    const VmaAllocatorCreateInfo info{.physicalDevice = physical,
                                      .device = device,
                                      .preferredLargeHeapBlockSize = kMemoryBlock,
                                      .pDeviceMemoryCallbacks = &counted,
                                      .pVulkanFunctions = &functions,
                                      .instance = instance,
                                      .vulkanApiVersion = VK_API_VERSION_1_3};
    if (const VkResult result = vmaCreateAllocator(&info, &allocator); result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vmaCreateAllocator", result));
    }
    return {};
}

Result<VmaAllocation> Core::Allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags required,
                                     VkMemoryPropertyFlags preferred) {
    const Timed timed(live.allocate_ns);
    const bool mapped = (required & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    const VmaAllocationCreateInfo info{.flags = mapped ? VMA_ALLOCATION_CREATE_MAPPED_BIT : 0U,
                                       .requiredFlags = required,
                                       .preferredFlags = preferred};
    VmaAllocation allocation = VK_NULL_HANDLE;
    if (const VkResult result = vmaAllocateMemory(allocator, &requirements, &info, &allocation, nullptr);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError(
            std::format("memory of {:#x} bytes with properties {:#x}", requirements.size, required), result));
    }
    return allocation;
}

void Core::Free(VmaAllocation allocation) {
    const Timed timed(live.free_ns);
    vmaFreeMemory(allocator, allocation);  // nothing for none
}

VkResult Core::Allocate(const VkMemoryAllocateInfo& info, VkDeviceMemory& allocated) {
    const Timed timed(live.allocate_ns);
    ++live.allocations;
    return vk.vkAllocateMemory(device, &info, nullptr, &allocated);
}

void Core::Free(VkDeviceMemory allocated) {
    if (allocated != VK_NULL_HANDLE) {
        const Timed timed(live.free_ns);
        ++live.frees;
        vk.vkFreeMemory(device, allocated, nullptr);
    }
}

Device::Impl::~Impl() {
    if (!core) {
        return;
    }
    const VolkDeviceTable& vk = core->vk;
    vk.vkDeviceWaitIdle(core->device);  // the game's memory may be gone: nothing is copied back
    for (const Pending& submission : pending) {
        vk.vkFreeCommandBuffers(core->device, command_pool, 1, &submission.commands);
    }
    pending.clear();
    if (command_pool != VK_NULL_HANDLE) {
        vk.vkDestroyCommandPool(core->device, command_pool, nullptr);
    }
    if (timeline != VK_NULL_HANDLE) {
        vk.vkDestroySemaphore(core->device, timeline, nullptr);
    }
    if (timestamps != VK_NULL_HANDLE) {
        vk.vkDestroyQueryPool(core->device, timestamps, nullptr);
        vk.vkDestroyQueryPool(core->device, pass_ends, nullptr);
        vk.vkDestroyQueryPool(core->device, pass_statistics, nullptr);
    }
    DropSwapchain();
}

Surface HeadlessSurface(std::uint32_t width, std::uint32_t height) {
    return {.instance_extensions = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME},
            .create = [](void* instance) -> Result<std::uint64_t> {
                const VkHeadlessSurfaceCreateInfoEXT info{.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
                VkSurfaceKHR surface = VK_NULL_HANDLE;
                if (const VkResult result =
                        vkCreateHeadlessSurfaceEXT(static_cast<VkInstance>(instance), &info, nullptr, &surface);
                    result != VK_SUCCESS) {
                    return std::unexpected(VulkanError("vkCreateHeadlessSurfaceEXT", result));
                }
                return std::bit_cast<std::uint64_t>(surface);
            },
            .size = [width, height] { return std::pair{width, height}; }};
}

Placement Letterbox(std::uint32_t width, std::uint32_t height, std::uint32_t window_width,
                    std::uint32_t window_height) {
    if (width == 0 || height == 0 || window_width == 0 || window_height == 0) {
        return {};
    }
    // The window's width, if the frame's height at that width fits; else the window's height.
    const std::uint64_t fitted_height = std::uint64_t{window_width} * height / width;
    Placement placement;
    if (fitted_height <= window_height) {
        placement.width = window_width;
        placement.height = static_cast<std::uint32_t>(std::max<std::uint64_t>(fitted_height, 1));
    } else {
        placement.width =
            static_cast<std::uint32_t>(std::max<std::uint64_t>(std::uint64_t{window_height} * width / height, 1));
        placement.height = window_height;
    }
    placement.x = (window_width - placement.width) / 2;
    placement.y = (window_height - placement.height) / 2;
    return placement;
}

namespace {

// What a cache of the device's must be kept for: this Biwa, and the device and driver (Vulkan's
// pipeline cache UUID, and the device's and driver's UUIDs).
std::vector<std::byte> DeviceIdentity(VkPhysicalDevice physical) {
    VkPhysicalDeviceIDProperties ids{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &ids};
    vkGetPhysicalDeviceProperties2(physical, &properties);
    const VkPhysicalDeviceProperties& device = properties.properties;
    std::string text = std::format("biwa {}; vendor {:#x}, device {:#x}, driver {:#x}; ", Version(), device.vendorID,
                                   device.deviceID, device.driverVersion);
    const auto hex = [&](std::span<const std::uint8_t> bytes) {
        for (const std::uint8_t b : bytes) {
            text += std::format("{:02x}", b);
        }
        text += ' ';
    };
    hex(device.pipelineCacheUUID);
    hex(ids.deviceUUID);
    hex(ids.driverUUID);
    const auto bytes = std::as_bytes(std::span(text));
    return {bytes.begin(), bytes.end()};
}

// What the record of pipelines must be kept for: this Biwa, the GPU, and what the device has of the
// features that translated shaders and pipelines use. Not the driver: a record is what to make, not
// what a driver made of it, so a new driver makes the same pipelines before the draws need them, and
// one it refuses is made again as a draw needs it.
std::vector<std::byte> RecordIdentity(const Core& core, const VkPhysicalDeviceProperties& device,
                                      const VkPhysicalDeviceFeatures& features, bool variable_pointers) {
    const FloatControls& floats = core.float_controls;
    std::string text =
        std::format("biwa {}; vendor {:#x}, device {:#x}; depth {}; floats {:d}{:d}{:d}{:d}{:d}, pointers {:d}; ",
                    Version(), device.vendorID, device.deviceID, static_cast<int>(core.depth_stencil_format),
                    floats.denorm_flush_32, floats.denorm_preserve_32, floats.signed_zero_inf_nan_32,
                    floats.separate_denorms, floats.separate_rounding, variable_pointers);
    // Every feature that a device may lack and Biwa enables: a flag each.
    std::array<VkBool32, sizeof features / sizeof(VkBool32)> flags{};
    std::memcpy(flags.data(), &features, sizeof features);
    for (const VkBool32 flag : flags) {
        text += flag == VK_TRUE ? '1' : '0';
    }
    const auto bytes = std::as_bytes(std::span(text));
    return {bytes.begin(), bytes.end()};
}

// Makes the device's pipeline cache: from its file in `dir` when the file is this Biwa's, device's
// and driver's, else empty.
Status OpenPipelineCache(Device::Impl& impl, VkPhysicalDevice physical,
                         const std::optional<std::filesystem::path>& dir) {
    Core& core = *impl.core;
    std::vector<std::byte> initial;
    if (dir) {
        constexpr std::string_view kMagic = "BIWA pipeline cache 1; ";
        const auto magic = std::as_bytes(std::span(kMagic));
        impl.pipeline_cache_header.assign(magic.begin(), magic.end());
        const std::vector<std::byte> identity = DeviceIdentity(physical);
        impl.pipeline_cache_header.insert(impl.pipeline_cache_header.end(), identity.begin(), identity.end());
        impl.pipeline_cache_file = *dir / "pipeline_cache.bin";
        const RecordFile file(*impl.pipeline_cache_file, impl.pipeline_cache_header);
        impl.cache_problem = file.problem();
        if (file.records().size() == 1) {
            initial = file.records().front();
        }
        if (!file.writable()) {
            impl.pipeline_cache_file.reset();
        }
    }
    VkPipelineCacheCreateInfo info{.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                                   .initialDataSize = initial.size(),
                                   .pInitialData = initial.data()};
    VkResult result = core.vk.vkCreatePipelineCache(core.device, &info, nullptr, &core.pipeline_cache);
    if (result != VK_SUCCESS && !initial.empty()) {  // the driver refused what it wrote: start empty
        impl.cache_problem = "the driver did not take the pipeline cache's file: started again";
        info.initialDataSize = 0;
        info.pInitialData = nullptr;
        initial.clear();
        result = core.vk.vkCreatePipelineCache(core.device, &info, nullptr, &core.pipeline_cache);
    }
    if (result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreatePipelineCache", result));
    }
    impl.stats.pipeline_cache_loaded = initial.size();
    return {};
}

}  // namespace

Result<std::unique_ptr<Device>> Device::Create(DeviceOptions options) {
    if (OpenLoader() != VK_SUCCESS) {
        return Fail(Errc::kUnsupported, std::format("{}no Vulkan loader ({})", kNoDevice, kLoader));
    }
    const std::uint32_t loader = volkGetInstanceVersion();
    if (loader < VK_API_VERSION_1_3) {
        return Fail(Errc::kUnsupported, std::format("{}the Vulkan loader is {}", kNoDevice, VersionText(loader)));
    }

    auto core = std::make_shared<Core>();
    const VkApplicationInfo application{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                        .pApplicationName = "Biwa",
                                        .pEngineName = "Biwa",
                                        .apiVersion = VK_API_VERSION_1_3};
    std::vector<const char*> instance_extensions;
    if (options.surface) {
        for (const std::string& extension : options.surface->instance_extensions) {
            instance_extensions.push_back(extension.c_str());
        }
    }
    const VkInstanceCreateInfo instance_info{
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &application,
        .enabledExtensionCount = static_cast<std::uint32_t>(instance_extensions.size()),
        .ppEnabledExtensionNames = instance_extensions.data()};
    if (const VkResult result = vkCreateInstance(&instance_info, nullptr, &core->instance); result != VK_SUCCESS) {
        if (result == VK_ERROR_INCOMPATIBLE_DRIVER) {
            return Fail(Errc::kUnsupported, std::format("{}the Vulkan loader found no driver", kNoDevice));
        }
        return std::unexpected(VulkanError("vkCreateInstance", result));
    }
    volkLoadInstanceOnly(core->instance);
    if (options.surface) {
        Result<std::uint64_t> surface = options.surface->create(core->instance);
        if (!surface) {
            return std::unexpected(std::move(surface).error());
        }
        core->surface = std::bit_cast<VkSurfaceKHR>(*surface);
    }

    std::uint32_t count = 0;
    vkEnumeratePhysicalDevices(core->instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(core->instance, &count, devices.data());
    std::optional<Candidate> best;
    std::string rejected;
    for (VkPhysicalDevice device : devices) {
        std::expected<Candidate, std::string> candidate = Examine(device, core->surface);
        if (!candidate) {
            VkPhysicalDeviceProperties properties{};
            vkGetPhysicalDeviceProperties(device, &properties);
            rejected += std::format("{}{}: {}", rejected.empty() ? "" : "; ",
                                    static_cast<const char*>(properties.deviceName), candidate.error());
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
    core->pipeline_libraries = best->pipeline_libraries && options.link_pipelines;
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT libraries{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT,
        .graphicsPipelineLibrary = VK_TRUE};
    // (Vulkan 1.3 devices all demote: how translated shaders discard fragments.)
    VkPhysicalDeviceVulkan13Features features13{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                                .pNext = core->pipeline_libraries ? &libraries : nullptr,
                                                .shaderDemoteToHelperInvocation = VK_TRUE,
                                                .synchronization2 = VK_TRUE,
                                                .dynamicRendering = VK_TRUE};
    VkPhysicalDeviceVulkan12Features features12{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                                .pNext = &features13,
                                                .samplerMirrorClampToEdge = best->mirror_clamp ? VK_TRUE : VK_FALSE,
                                                .uniformBufferStandardLayout = VK_TRUE,
                                                .timelineSemaphore = VK_TRUE};
    // Robust buffer access: a game's draw that reads past its vertex or uniform buffers reads
    // zeros or bytes inside them, not other memory (every Vulkan device supports it).
    VkPhysicalDeviceVulkan11Features features11{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &features12,
        .variablePointersStorageBuffer = best->variable_pointers ? VK_TRUE : VK_FALSE,
        .shaderDrawParameters = VK_TRUE};
    const VkPhysicalDeviceFeatures2 features{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &features11,
        .features = {.robustBufferAccess = VK_TRUE,
                     .independentBlend = best->independent_blend ? VK_TRUE : VK_FALSE,
                     .logicOp = best->logic_ops ? VK_TRUE : VK_FALSE,
                     .drawIndirectFirstInstance = best->indirect_instance ? VK_TRUE : VK_FALSE,
                     .depthClamp = best->depth_clamp ? VK_TRUE : VK_FALSE,
                     .depthBiasClamp = best->depth_bias_clamp ? VK_TRUE : VK_FALSE,
                     .samplerAnisotropy = best->anisotropy ? VK_TRUE : VK_FALSE,
                     .textureCompressionBC = best->bc ? VK_TRUE : VK_FALSE,
                     .pipelineStatisticsQuery = best->statistics ? VK_TRUE : VK_FALSE,
                     .vertexPipelineStoresAndAtomics = best->vertex_storage ? VK_TRUE : VK_FALSE,
                     .fragmentStoresAndAtomics = best->fragment_storage ? VK_TRUE : VK_FALSE,
                     .shaderImageGatherExtended = VK_TRUE,
                     .shaderStorageImageWriteWithoutFormat = best->storage_images ? VK_TRUE : VK_FALSE,
                     .shaderInt64 = VK_TRUE}};
    std::vector<const char*> device_extensions(kExtensions.begin(), kExtensions.end());
    if (core->surface != VK_NULL_HANDLE) {
        device_extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    }
    if (best->host_import_alignment != 0 && options.import_pools) {
        device_extensions.push_back(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    }
    if (best->memory_budget) {
        device_extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    }
    if (core->pipeline_libraries) {
        device_extensions.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
        device_extensions.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
    }
    const VkDeviceCreateInfo device_info{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                         .pNext = &features,
                                         .queueCreateInfoCount = 1,
                                         .pQueueCreateInfos = &queue_info,
                                         .enabledExtensionCount = static_cast<std::uint32_t>(device_extensions.size()),
                                         .ppEnabledExtensionNames = device_extensions.data()};
    if (const VkResult result = vkCreateDevice(best->device, &device_info, nullptr, &core->device);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateDevice", result));
    }
    volkLoadDeviceTable(&core->vk, core->device);
    core->physical = best->device;
    core->queue_family = best->queue_family;
    core->vk.vkGetDeviceQueue(core->device, core->queue_family, 0, &core->queue);
    vkGetPhysicalDeviceMemoryProperties(core->physical, &core->memory);
    BIWA_RETURN_IF_ERROR(core->MakeAllocator());
    core->uniform_alignment = best->properties.limits.minUniformBufferOffsetAlignment;
    core->storage_alignment = best->properties.limits.minStorageBufferOffsetAlignment;
    core->storage_range = best->properties.limits.maxStorageBufferRange;
    core->bc = best->bc;
    core->max_anisotropy = best->anisotropy ? best->properties.limits.maxSamplerAnisotropy : 1.0F;
    core->storage_images = best->storage_images;
    core->mirror_clamp = best->mirror_clamp;
    core->depth_bias_clamp = best->depth_bias_clamp;
    core->depth_clamp = best->depth_clamp;
    core->indirect_instance = best->indirect_instance;
    core->logic_ops = best->logic_ops;
    core->independent_blend = best->independent_blend;
    core->statistics = best->statistics;
    core->most_allocations = best->properties.limits.maxMemoryAllocationCount;
    core->float_controls = best->float_controls;
    core->memory_budget = best->memory_budget;
    core->host_import_alignment = options.import_pools ? best->host_import_alignment : 0;
    VkFormatProperties d24s8{};
    vkGetPhysicalDeviceFormatProperties(core->physical, VK_FORMAT_D24_UNORM_S8_UINT, &d24s8);
    core->depth_stencil_format = (d24s8.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0
                                     ? VK_FORMAT_D24_UNORM_S8_UINT
                                     : VK_FORMAT_D32_SFLOAT_S8_UINT;

    auto impl = std::make_unique<Impl>();
    impl->core = core;
    impl->description = std::format("{}, Vulkan {}", static_cast<const char*>(best->properties.deviceName),
                                    VersionText(best->properties.apiVersion));
    const VkCommandPoolCreateInfo pool_info{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                            .queueFamilyIndex = core->queue_family};
    if (const VkResult result = core->vk.vkCreateCommandPool(core->device, &pool_info, nullptr, &impl->command_pool);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateCommandPool", result));
    }
    const VkSemaphoreTypeCreateInfo timeline_type{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                                  .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    const VkSemaphoreCreateInfo timeline_info{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                              .pNext = &timeline_type};
    if (const VkResult result = core->vk.vkCreateSemaphore(core->device, &timeline_info, nullptr, &impl->timeline);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateSemaphore", result));
    }
    // Timestamps for --stats' GPU time, where the queue has them.
    {
        std::uint32_t family_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(best->device, &family_count, nullptr);
        std::vector<VkQueueFamilyProperties> families(family_count);
        vkGetPhysicalDeviceQueueFamilyProperties(best->device, &family_count, families.data());
        if (core->queue_family < family_count && families[core->queue_family].timestampValidBits != 0 &&
            best->properties.limits.timestampPeriod > 0.0F) {
            const VkQueryPoolCreateInfo query_info{.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                                   .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                                   .queryCount = Impl::kTimestamps * Impl::kTimestampSlots};
            if (core->vk.vkCreateQueryPool(core->device, &query_info, nullptr, &impl->timestamps) == VK_SUCCESS) {
                impl->timestamp_period = best->properties.limits.timestampPeriod;
            }
        }
    }
    if (Status cache = OpenPipelineCache(*impl, best->device, options.cache_dir); !cache) {
        return std::unexpected(std::move(cache).error());
    }
    const unsigned threads =
        options.compile_threads != 0 ? options.compile_threads : std::max(std::thread::hardware_concurrency() / 2, 1U);
    impl->workers = std::make_unique<Workers>(threads);
    impl->astc_on_device = options.astc_on_device;
    core->pipelines = std::make_unique<PipelineStore>(
        *core, options.cache_dir, RecordIdentity(*core, best->properties, features.features, best->variable_pointers),
        threads);
    if (const std::string problem = core->pipelines->problem(); !problem.empty()) {
        impl->cache_problem += std::format("{}{}", impl->cache_problem.empty() ? "" : "; ", problem);
    }
    if (options.surface && core->surface != VK_NULL_HANDLE) {
        impl->swapchain.emplace();
        impl->swapchain->size = std::move(options.surface->size);
        impl->swapchain->mode = PresentModeOf(*core, options.present_mode);
    }
    return std::unique_ptr<Device>(new Device(std::move(impl)));
}

Device::Device(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Device::~Device() {
    try {
        SaveCaches();
    } catch (const std::exception& e) {  // out of memory: the next run starts with less in its cache
        std::fputs(e.what(), stderr);
    }
}

void Device::SaveCaches() {
    Impl& impl = *impl_;
    const std::scoped_lock lock(impl.cache_mutex);
    if (!impl.pipeline_cache_file) {
        return;
    }
    const Core& core = *impl.core;
    std::size_t size = 0;
    std::vector<std::byte> data;
    VkResult result = core.vk.vkGetPipelineCacheData(core.device, core.pipeline_cache, &size, nullptr);
    if (result == VK_SUCCESS) {
        data.resize(size);
        result = core.vk.vkGetPipelineCacheData(core.device, core.pipeline_cache, &size, data.data());
        data.resize(size);
    }
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        impl.cache_problem = VulkanError("vkGetPipelineCacheData", result).message();
        return;
    }
    std::vector<std::byte> bytes = impl.pipeline_cache_header;
    const std::vector<std::byte> framed = RecordFile::Framed(data);
    bytes.insert(bytes.end(), framed.begin(), framed.end());
    if (Status written = WriteFileAtomic(*impl.pipeline_cache_file, bytes); !written) {
        impl.cache_problem = written.error().message();
    }
}

void Device::MakeAhead(const Program& program) { gpu::MakeAhead(*impl_->core, program); }

void Device::WaitForPipelinesAhead() {
    impl_->core->pipelines->WaitAhead();
    const std::scoped_lock lock(impl_->mutex);
    if (impl_->astc != nullptr) {
        impl_->astc->Wait();
    }
}

std::string Device::cache_problem() const {
    const std::scoped_lock lock(impl_->cache_mutex);
    return impl_->cache_problem;
}

const std::string& Device::description() const { return impl_->description; }

std::uint64_t Device::uniform_alignment() const { return impl_->core->uniform_alignment; }
Device::Ahead Device::pipelines_ahead() const {
    const PipelineStore::Stats stats = impl_->core->pipelines->stats();
    return {.made = stats.ahead + stats.ahead_failed, .recorded = stats.recorded};
}

const FloatControls& Device::float_controls() const { return impl_->core->float_controls; }

}  // namespace biwa::gpu
