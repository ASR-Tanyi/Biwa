// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Submissions: the lists translated into a Vulkan command buffer, with dynamic rendering for the
// render targets and synchronization2 barriers for every change of an image's layout; the pools
// they name copied into their buffers before, and what the GPU wrote copied back once they are done.

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include "astc.h"
#include "biwa/gpu/device.h"
#include "pipelines.h"
#include "timed.h"
#include "video_core/textures/astc.h"
#include "vulkan.h"

namespace biwa::gpu {
namespace {

// B5G6R5 texels (R in the low 5 bits) are held in images of Vulkan's R5G6B5 (R in the top 5), which
// every device samples and draws to, unlike B5G6R5: R and B trade places in each 16-bit word as
// texels go from a pool into an image and back.
void SwapRedAndBlue(std::span<std::byte> texels) {
    for (std::size_t i = 0; i + 1 < texels.size(); i += 2) {
        std::uint16_t texel = 0;
        std::memcpy(&texel, &texels[i], sizeof texel);
        texel = static_cast<std::uint16_t>((texel & 0x07E0U) | (texel >> 11) | ((texel & 0x1FU) << 11));
        std::memcpy(&texels[i], &texel, sizeof texel);
    }
}

constexpr std::uint64_t kLargestUpdate = 65536;  // vkCmdUpdateBuffer's limit
constexpr int kDeepestCall = 64;
// What every Vulkan device allows: maxVertexInputAttributeOffset and maxVertexInputBindingStride.
constexpr std::uint32_t kMostVertexOffset = 2047;
constexpr std::uint32_t kMostVertexStride = 2048;
constexpr VkImageSubresourceRange kColor{.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1};

constexpr VkPipelineStageFlags2 kShaderStages = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;

// How an image in a layout is used: what a barrier waits for before leaving it and makes the image
// available to after entering it.
struct Use {
    VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 access = VK_ACCESS_2_NONE;
};
Use UseOf(VkImageLayout layout) {
    switch (layout) {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            return {kShaderStages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:  // a depth texture sampled
            return {kShaderStages | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT};
        case VK_IMAGE_LAYOUT_GENERAL:  // a texture shaders may store to: sampled, or loaded and stored
            return {kShaderStages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                                       VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            return {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:  // one aspect drawn to, the other sampled
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL:
            return {kShaderStages | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            return {VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            return {VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT};
        default:  // UNDEFINED: nothing to wait for
            return {};
    }
}

// A depth-stencil target's depth and stencil: which of the two a draw writes, or samples.
struct DepthStencilUse {
    bool depth = false;
    bool stencil = false;
};
// The layout of a depth-stencil target whose aspects in `written` can be written, the others only
// read (tested against, and sampled).
VkImageLayout TargetLayout(DepthStencilUse written) {
    if (written.depth) {
        return written.stencil ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                               : VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL;
    }
    return written.stencil ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
                           : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
}
// What such a layout lets be written; none for a layout that is not a target's.
std::optional<DepthStencilUse> WritableIn(VkImageLayout layout) {
    for (const bool depth : {false, true}) {
        for (const bool stencil : {false, true}) {
            if (layout == TargetLayout({.depth = depth, .stencil = stencil})) {
                return DepthStencilUse{.depth = depth, .stencil = stencil};
            }
        }
    }
    return std::nullopt;
}

// The texture's image, made the first time a submission uses it.
Result<TextureBacking*> ImageOf(const std::shared_ptr<Core>& core, Texture& texture) {
    if (texture.backing) {
        auto* backing = dynamic_cast<TextureBacking*>(texture.backing.get());
        if (backing == nullptr || backing->core != core) {
            return Fail(Errc::kInternal, "a texture with an image of another device");
        }
        return backing;
    }
    const Timed timed(core->live.make_ns);
    const TextureDesc& desc = texture.desc();
    if (desc.width == 0 || desc.height == 0) {
        return Fail(Errc::kInvalidArgument, std::format("a texture of {} x {}", desc.width, desc.height));
    }
    if (desc.levels == 0 || desc.layers == 0 || (desc.depth != 0 && desc.layers != 1)) {
        return Fail(Errc::kInvalidArgument, std::format("a texture of {} levels, {} layers and {} slices", desc.levels,
                                                        desc.layers, desc.depth));
    }
    const bool depth_stencil = desc.format == Format::kDepth24Stencil8;
    const bool compressed = TexelBytes(desc.format) == 0;
    const bool multisampled = desc.samples != 1;
    if (!std::has_single_bit(desc.samples) || desc.samples > 8 ||
        (multisampled && (desc.levels != 1 || desc.depth != 0 || desc.storage || compressed || texture.storage()))) {
        return Fail(Errc::kInvalidArgument,
                    std::format("a texture of {} samples a texel, of {} levels and {} slices, in format {}",
                                desc.samples, desc.levels, desc.depth, static_cast<int>(desc.format)));
    }
    switch (desc.format) {
        case Format::kBc1RgbaSrgb:
        case Format::kBc4Unorm:
        case Format::kBc5Snorm:
        case Format::kBc7Unorm:
        case Format::kBc7Srgb:
        case Format::kBc1RgbUnorm:
        case Format::kBc1RgbaUnorm:
        case Format::kBc2Unorm:
        case Format::kBc3Unorm:
        case Format::kBc1RgbSrgb:
        case Format::kBc2Srgb:
        case Format::kBc3Srgb:
        case Format::kBc4Snorm:
        case Format::kBc5Unorm:
        case Format::kBc6hSfloat:
        case Format::kBc6hUfloat:
            if (!core->bc) {
                return Fail(Errc::kUnsupported, "BC-compressed textures, which the device does not sample");
            }
            break;
        case Format::kAstcUnorm:  // decoded when uploaded (a device sampling ASTC could take it as it is)
        case Format::kAstcSrgb:
        case Format::kRgba8Unorm:
        case Format::kRgba8Srgb:
        case Format::kR11G11B10Float:
        case Format::kR8Unorm:
        case Format::kRg8Unorm:
        case Format::kB5G6R5Unorm:
        case Format::kR32Float:
        case Format::kRgba32Float:
        case Format::kDepth24Stencil8:
        case Format::kR8Snorm:
        case Format::kRg8Snorm:
        case Format::kRgba8Snorm:
        case Format::kR16Unorm:
        case Format::kRg16Unorm:
        case Format::kRgba16Unorm:
        case Format::kR16Float:
        case Format::kRg16Float:
        case Format::kRgba16Float:
        case Format::kRg32Float:
        case Format::kRgb10A2Unorm:
            break;
    }
    const VolkDeviceTable& vk = core->vk;
    auto backing = std::make_unique<TextureBacking>();
    backing->core = core;
    backing->decoded = desc.format == Format::kAstcUnorm || desc.format == Format::kAstcSrgb;
    backing->red_and_blue_swapped = desc.format == Format::kB5G6R5Unorm;
    const VkFormat format = depth_stencil                       ? core->depth_stencil_format
                            : desc.format == Format::kAstcUnorm ? VK_FORMAT_R8G8B8A8_UNORM
                            : desc.format == Format::kAstcSrgb  ? VK_FORMAT_R8G8B8A8_SRGB
                                                                : VulkanFormat(desc.format);
    backing->format = format;
    // What a texture can be used as depends on its format: a device need not draw into the signed
    // normalized and 16-bit normalized ones, nor let shaders store to every format.
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(core->physical, format, &properties);
    backing->color_target = !depth_stencil && !compressed &&
                            (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    const VkImageUsageFlags attachment = depth_stencil           ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                         : backing->color_target ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                                                                 : 0U;
    backing->storage =
        desc.storage && !depth_stencil && (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    const bool cubes = desc.layers % 6 == 0 && desc.width == desc.height && !multisampled;
    const bool volume = desc.depth != 0;  // a 3D texture
    if (depth_stencil) {
        if (volume) {
            return Fail(Errc::kInvalidArgument, "a 3D depth-stencil texture");
        }
        backing->aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    const VkImageCreateInfo image_info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                       .flags = cubes ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0U,
                                       .imageType = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
                                       .format = format,
                                       .extent = {desc.width, desc.height, volume ? desc.depth : 1},
                                       .mipLevels = desc.levels,
                                       .arrayLayers = desc.layers,
                                       .samples = static_cast<VkSampleCountFlagBits>(desc.samples),
                                       .tiling = VK_IMAGE_TILING_OPTIMAL,
                                       .usage = attachment | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                                (backing->storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0U),
                                       .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                       .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    if (multisampled) {
        VkImageFormatProperties limits{};
        if (vkGetPhysicalDeviceImageFormatProperties(core->physical, format, image_info.imageType, image_info.tiling,
                                                     image_info.usage, image_info.flags, &limits) != VK_SUCCESS ||
            (limits.sampleCounts & desc.samples) == 0) {
            return Fail(Errc::kUnsupported,
                        std::format("a texture of {} samples a texel in format {}, which the device does not have",
                                    desc.samples, static_cast<int>(desc.format)));
        }
    }
    VkMemoryRequirements requirements{};
    {
        const Timed creating(core->live.create_ns);
        if (const VkResult result = vk.vkCreateImage(core->device, &image_info, nullptr, &backing->image);
            result != VK_SUCCESS) {
            return std::unexpected(VulkanError("vkCreateImage", result));
        }
        vk.vkGetImageMemoryRequirements(core->device, backing->image, &requirements);
    }
    Result<VmaAllocation> memory = core->Allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (!memory) {
        return std::unexpected(std::move(memory).error());
    }
    backing->memory = *memory;
    backing->memory_size = requirements.size;
    ++core->live.textures;
    core->live.texture_bytes += backing->memory_size;
    {
        const Timed binding(core->live.bind_ns);
        if (const VkResult result = vmaBindImageMemory(core->allocator, backing->memory, backing->image);
            result != VK_SUCCESS) {
            return std::unexpected(VulkanError("vkBindImageMemory", result));
        }
    }
    // The view a render target is drawn to through: level 0 of layer 0 (a 3D texture is not drawn to, and has none).
    if (volume) {
        TextureBacking* const made = backing.get();
        texture.backing = std::move(backing);
        return made;
    }
    const VkImageViewCreateInfo view_info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = backing->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .subresourceRange = {.aspectMask = backing->aspects, .levelCount = 1, .layerCount = 1}};
    if (const VkResult result = vk.vkCreateImageView(core->device, &view_info, nullptr, &backing->view);
        !compressed && result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateImageView", result));
    }
    TextureBacking* const made = backing.get();
    texture.backing = std::move(backing);
    return made;
}

// The texture's image, for a transfer that handles colour images of one sample a texel only so far.
Result<TextureBacking*> ColorImageOf(const std::shared_ptr<Core>& core, Texture& texture) {
    if (texture.desc().samples != 1) {
        return Fail(Errc::kUnsupported,
                    "clears, copies and presentations of multisampled textures are not handled yet");
    }
    if (texture.desc().format == Format::kDepth24Stencil8) {
        return Fail(Errc::kUnsupported, "clears and copies to buffers of depth-stencil textures are not handled yet");
    }
    if (TexelBytes(texture.desc().format) == 0) {
        return Fail(Errc::kUnsupported, "clears, blits and copies of compressed textures are not handled yet");
    }
    if (texture.desc().depth != 0) {
        return Fail(Errc::kUnsupported, "clears, blits and copies of 3D textures are not handled yet");
    }
    return ImageOf(core, texture);
}

// The pool's buffer, made the first time a submission names the pool.
constexpr VkBufferUsageFlags kPoolBufferUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                                VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;

// The game's memory as the device's (VK_EXT_external_memory_host), if the device imports host
// memory and this is aligned as it needs; none if not, or if the device refuses it.
std::unique_ptr<PoolBacking> Import(const std::shared_ptr<Core>& core, std::span<std::byte> storage) {
    const VkDeviceSize alignment = core->host_import_alignment;
    if (alignment == 0 || storage.empty() || std::bit_cast<std::uintptr_t>(storage.data()) % alignment != 0 ||
        storage.size() % alignment != 0) {
        return nullptr;
    }
    const VolkDeviceTable& vk = core->vk;
    constexpr VkExternalMemoryHandleTypeFlagBits kHost = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkMemoryHostPointerPropertiesEXT host{.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (vk.vkGetMemoryHostPointerPropertiesEXT(core->device, kHost, storage.data(), &host) != VK_SUCCESS) {
        return nullptr;
    }
    auto backing = std::make_unique<PoolBacking>();
    backing->core = core;
    const VkExternalMemoryBufferCreateInfo external{.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                                    .handleTypes = kHost};
    const VkBufferCreateInfo buffer_info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                         .pNext = &external,
                                         .size = storage.size(),
                                         .usage = kPoolBufferUsage,
                                         .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    if (vk.vkCreateBuffer(core->device, &buffer_info, nullptr, &backing->buffer) != VK_SUCCESS) {
        return nullptr;
    }
    VkMemoryRequirements requirements{};
    vk.vkGetBufferMemoryRequirements(core->device, backing->buffer, &requirements);
    // A host-visible, coherent type the pointer and the buffer both allow (host-coherent: the
    // game's writes reach the device at each submission, and the device's the game at its end).
    const std::uint32_t allowed = requirements.memoryTypeBits & host.memoryTypeBits;
    constexpr VkMemoryPropertyFlags kHostVisible =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    std::optional<std::uint32_t> type;
    for (std::uint32_t i = 0; i < core->memory.memoryTypeCount; ++i) {
        if ((allowed & (1U << i)) != 0 && (core->memory.memoryTypes[i].propertyFlags & kHostVisible) == kHostVisible) {
            type = i;
            break;
        }
    }
    if (!type) {
        return nullptr;  // the destructor destroys the buffer
    }
    const VkImportMemoryHostPointerInfoEXT import{.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                                  .handleType = kHost,
                                                  .pHostPointer = storage.data()};
    const VkMemoryAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                        .pNext = &import,
                                        .allocationSize = storage.size(),
                                        .memoryTypeIndex = *type};
    if (core->Allocate(allocate, backing->host) != VK_SUCCESS ||
        vk.vkBindBufferMemory(core->device, backing->buffer, backing->host, 0) != VK_SUCCESS) {
        return nullptr;
    }
    backing->mapped = storage.data();
    backing->imported = true;
    backing->memory_size = storage.size();
    ++core->live.buffers;
    core->live.imported_bytes += backing->memory_size;
    return backing;
}

// A buffer of the device's own: host-visible and mapped, or in its own memory (`local`), which the
// host does not reach.
Result<std::unique_ptr<PoolBacking>> MakeBuffer(const std::shared_ptr<Core>& core, std::uint64_t size,
                                                bool local = false) {
    const VolkDeviceTable& vk = core->vk;
    auto backing = std::make_unique<PoolBacking>();
    backing->core = core;
    const VkBufferCreateInfo buffer_info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                         .size = size,
                                         .usage = kPoolBufferUsage,
                                         .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    if (const VkResult result = vk.vkCreateBuffer(core->device, &buffer_info, nullptr, &backing->buffer);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateBuffer", result));
    }
    VkMemoryRequirements requirements{};
    vk.vkGetBufferMemoryRequirements(core->device, backing->buffer, &requirements);
    Result<VmaAllocation> memory =
        local ? core->Allocate(requirements, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
              : core->Allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                               VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (!memory) {
        return std::unexpected(std::move(memory).error());
    }
    backing->memory = *memory;
    backing->memory_size = requirements.size;
    ++core->live.buffers;
    core->live.buffer_bytes += backing->memory_size;
    if (const VkResult result = vmaBindBufferMemory(core->allocator, backing->memory, backing->buffer);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkBindBufferMemory", result));
    }
    if (!local) {
        VmaAllocationInfo info{};
        vmaGetAllocationInfo(core->allocator, backing->memory, &info);
        backing->mapped = static_cast<std::byte*>(info.pMappedData);
    }
    return backing;
}

Result<PoolBacking*> BufferOf(const std::shared_ptr<Core>& core, Pool& pool) {
    if (pool.update_only()) {
        return Fail(Errc::kUnsupported, "a pool of constants used as anything but a uniform buffer");
    }
    if (pool.backing) {
        auto* backing = dynamic_cast<PoolBacking*>(pool.backing.get());
        if (backing == nullptr || backing->core != core) {
            return Fail(Errc::kInternal, "a pool with a buffer of another device");
        }
        return backing;
    }
    const Timed timed(core->live.make_ns);
    if (std::unique_ptr<PoolBacking> imported = Import(core, pool.storage())) {
        PoolBacking* const made = imported.get();
        pool.backing = std::move(imported);
        return made;
    }
    Result<std::unique_ptr<PoolBacking>> made = MakeBuffer(core, pool.storage().size());
    if (!made) {
        return std::unexpected(std::move(made).error());
    }
    PoolBacking* const buffer = made->get();
    pool.backing = *std::move(made);
    return buffer;
}

// The pools a program's constants are in.
void CollectPools(const TranslatedStage& stage, std::set<Pool*>& pools) {
    for (const StageConstants& constants : stage.constants) {
        pools.insert(constants.pool.get());
    }
}
void CollectPools(const Program& program, std::set<Pool*>& pools) {
    if (program.translated()) {
        for (const TranslatedStage& stage : *program.translated()) {
            CollectPools(stage, pools);
        }
    }
    if (program.compute()) {
        CollectPools(*program.compute(), pools);
    }
}

// The pools the state left by earlier submissions reads.
void CollectPools(const Device::Impl::State& state, std::set<Pool*>& pools) {
    if (state.program) {
        CollectPools(*state.program, pools);
    }
    if (state.compute_program) {
        CollectPools(*state.compute_program, pools);
    }
    for (const auto& stage : state.storage) {
        for (const std::optional<BindStorageBuffer>& bound : stage) {
            if (bound) {
                pools.insert(bound->pool.get());
            }
        }
    }
    for (const auto& stage : state.uniforms) {
        for (const std::optional<BindUniformBuffer>& bound : stage) {
            if (bound) {
                pools.insert(bound->pool.get());
            }
        }
    }
    for (const std::optional<BindVertexBuffer>& bound : state.vertex_buffers) {
        if (bound) {
            pools.insert(bound->pool.get());
        }
    }
}

// Every pool the lists name, each once.
void CollectPools(const CommandList& list, std::set<const CommandList*>& seen, std::set<Pool*>& pools) {
    if (!seen.insert(&list).second) {
        return;
    }
    for (const Command& command : list.commands) {
        if (const auto* update = std::get_if<UpdateBuffer>(&command)) {
            pools.insert(update->pool.get());
        } else if (const auto* copy = std::get_if<CopyTextureToBuffer>(&command)) {
            pools.insert(copy->pool.get());
        } else if (const auto* copy_in = std::get_if<CopyBufferToTexture>(&command)) {
            pools.insert(copy_in->pool.get());
        } else if (const auto* uniforms = std::get_if<BindUniformBuffer>(&command)) {
            pools.insert(uniforms->pool.get());
        } else if (const auto* storage = std::get_if<BindStorageBuffer>(&command)) {
            pools.insert(storage->pool.get());
        } else if (const auto* program = std::get_if<BindProgram>(&command)) {
            CollectPools(*program->program, pools);
        } else if (const auto* vertices = std::get_if<BindVertexBuffer>(&command)) {
            pools.insert(vertices->pool.get());
        } else if (const auto* draw = std::get_if<DrawIndexed>(&command)) {
            pools.insert(draw->pool.get());
        } else if (const auto* indirect = std::get_if<DrawIndexedIndirect>(&command)) {
            pools.insert(indirect->pool.get());
            pools.insert(indirect->arguments_pool.get());
        } else if (const auto* call = std::get_if<Call>(&command)) {
            CollectPools(*call->list, seen, pools);
        }
    }
}

// Room in a staging buffer for a texture's texels.
struct Staged {
    VkBuffer buffer = VK_NULL_HANDLE;
    std::uint64_t offset = 0;
    std::span<std::byte> bytes;
};
// The textures a submission uploads, kept should it be recorded again.
struct Uploads {
    // A level of a layer in ASTC blocks, for the device to decode.
    struct Blocks {
        VkImageSubresourceLayers level{};
        std::uint32_t width = 0;  // texels
        std::uint32_t height = 0;
        std::uint32_t columns = 0;  // blocks
        std::uint32_t rows = 0;
        std::uint32_t first = 0;  // the first of them in `staged`
    };
    struct Upload {
        Staged staged;
        std::vector<VkBufferImageCopy> regions;
        std::array<std::uint32_t, 2> block{};  // or, decoded by the device: a block's texels, across and down
        std::vector<Blocks> blocks;
        std::uint64_t hash = 0;  // of the storage's bytes
    };
    std::map<const TextureBacking*, Upload> made;
    // Those the workers decode, to be kept once they are done.
    std::vector<std::pair<DecodedTextures::Key, std::shared_ptr<const DecodedTextures::Texels>>> decoded;
    PoolBacking* staging = nullptr;  // the staging buffer with room left, and how much is taken
    std::uint64_t used = 0;
};

// Records lists into one command buffer. Draws whose pipelines are not made yet are left out, their
// pipelines begun (`missing`): once those are made, the submission is recorded again.
class Translator {
   public:
    Translator(Device::Impl& impl, VkCommandBuffer commands, Pending& pending, Uploads& uploads)
        : impl_(impl), vk_(impl.core->vk), commands_(commands), pending_(pending), uploads_(uploads) {}

    [[nodiscard]] std::span<const PipelineStore::Future> missing() const { return missing_; }

    Status Run(const CommandList& list, int depth) {
        if (depth > kDeepestCall) {
            return Fail(Errc::kUnsupported, std::format("command lists calling each other {} deep", depth));
        }
        for (const Command& command : list.commands) {
            if (Status done = std::visit([&](const auto& each) { return Do(each, depth); }, command); !done) {
                return done;
            }
        }
        return {};
    }

    // Gives the images the layouts they had before: the command buffer will not run.
    void Undo() {
        for (const Before& before : before_) {
            before.image->layout = before.layout;
            before.image->gpu_written = before.gpu_written;
            before.image->uploaded = before.uploaded;
        }
        for (const Overwritten& bytes : std::views::reverse(overwritten_)) {
            std::ranges::copy(bytes.before, bytes.pool->storage().begin() + static_cast<std::ptrdiff_t>(bytes.offset));
        }
    }

    // Blits `shown` of `texture` into an acquired swapchain image (which the submission waits for at
    // transfers), letterboxed over black and the right way up for `origin`, and leaves the image to be
    // presented.
    Status BlitToSwapchain(const std::shared_ptr<Texture>& texture, const Rect& shown, Device::Origin origin,
                           VkImage target, VkExtent2D extent) {
        Result<TextureBacking*> image = ColorImageOf(impl_.core, *texture);
        if (!image) {
            return std::unexpected(std::move(image).error());
        }
        EndRendering(Restart::kTransfer);
        Mark({.kind = Pass::Kind::kPresent});
        Transition(**image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        const VkImageSubresourceRange range{.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1};
        const auto barrier = [&](VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkImageLayout from,
                                 VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access, VkImageLayout to) {
            const VkImageMemoryBarrier2 one{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                            .srcStageMask = src_stage,
                                            .srcAccessMask = src_access,
                                            .dstStageMask = dst_stage,
                                            .dstAccessMask = dst_access,
                                            .oldLayout = from,
                                            .newLayout = to,
                                            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                            .image = target,
                                            .subresourceRange = range};
            const VkDependencyInfo dependency{
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &one};
            vk_.vkCmdPipelineBarrier2(commands_, &dependency);
        };
        // From the acquire (waited for at transfers): its old texels are not needed.
        barrier(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearColorValue black{.float32 = {0.0F, 0.0F, 0.0F, 1.0F}};
        vk_.vkCmdClearColorImage(commands_, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        barrier(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if (pending_.timestamps) {  // cleared, so the image was there
            vk_.vkCmdWriteTimestamp2(commands_, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, impl_.timestamps,
                                     *pending_.timestamps + 2);
        }
        const Placement placement = Letterbox(shown.width, shown.height, extent.width, extent.height);
        const auto left = static_cast<std::int32_t>(shown.x);
        const auto right = static_cast<std::int32_t>(shown.x + shown.width);
        const auto first = static_cast<std::int32_t>(shown.y);
        const auto end = static_cast<std::int32_t>(shown.y + shown.height);
        const bool lower_left = origin == Device::Origin::kLowerLeft;
        const VkImageBlit region{
            .srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
            .srcOffsets = {{left, lower_left ? end : first, 0}, {right, lower_left ? first : end, 1}},
            .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
            .dstOffsets = {{static_cast<std::int32_t>(placement.x), static_cast<std::int32_t>(placement.y), 0},
                           {static_cast<std::int32_t>(placement.x + placement.width),
                            static_cast<std::int32_t>(placement.y + placement.height), 1}}};
        // Filtered where the texture's format allows it, else the nearest texels.
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(impl_.core->physical, (*image)->format, &properties);
        const bool linear = (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
        vk_.vkCmdBlitImage(commands_, (*image)->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                           linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        barrier(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0,
                VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);  // before `rendered` is signalled
        return {};
    }

    // Ends the command buffer's work so that the host may read what it wrote.
    void Finish() {
        HandOut();
        EndRendering(Restart::kTransfer);
        Settle();  // for the submissions after this one
        MemoryBarrier({VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT},
                      {VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT});
        EndPass();
    }

   private:
    using Restart = Device::Stats::Restart;

    Status Do(const SetRenderTargets& set, int /*depth*/) {
        const auto is_depth = [](const std::shared_ptr<Texture>& texture) {
            return texture->desc().format == Format::kDepth24Stencil8;
        };
        if (std::ranges::any_of(set.colors, is_depth) || (set.depth_stencil && !is_depth(set.depth_stencil))) {
            return Fail(Errc::kInvalidArgument, "a depth-stencil texture as a colour target, or the reverse");
        }
        // The targets already set (a game sets them again before each pass over them): rendering goes on.
        if (set.colors == impl_.state.targets && set.depth_stencil == impl_.state.depth_target) {
            return {};
        }
        EndRendering(Restart::kTargets);
        impl_.state.targets = set.colors;
        impl_.state.depth_target = set.depth_stencil;
        return {};
    }

    Status Do(const ClearDepthStencil& clear, int /*depth*/) {
        if (!impl_.state.depth_target) {
            return Fail(Errc::kInvalidArgument, "a depth-stencil clear with no depth-stencil target");
        }
        if (clear.stencil_mask != 0 && (clear.stencil_mask & 0xFF) != 0xFF) {
            return Fail(Errc::kUnsupported,
                        std::format("a stencil clear of some bits only (mask {:#x})", clear.stencil_mask));
        }
        const VkImageAspectFlags aspects = (clear.write_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0U) |
                                           (clear.stencil_mask != 0 ? VK_IMAGE_ASPECT_STENCIL_BIT : 0U);
        if (aspects == 0) {
            return {};
        }
        if (Status begun =
                BeginRendering(DepthTargetLayout({.depth = clear.write_depth, .stencil = clear.stencil_mask != 0}, {}));
            !begun) {
            return begun;
        }
        const VkClearAttachment attachment{
            .aspectMask = aspects, .clearValue = {.depthStencil = {.depth = clear.depth, .stencil = clear.stencil}}};
        const VkClearRect rect{.rect = {.offset = {0, 0}, .extent = extent_}, .baseArrayLayer = 0, .layerCount = 1};
        vk_.vkCmdClearAttachments(commands_, 1, &attachment, 1, &rect);
        return {};
    }

    Status Do(const SetDepthState& set, int /*depth*/) {
        impl_.state.depth = set;
        return {};
    }

    Status Do(const SetStencilState& set, int /*depth*/) {
        impl_.state.stencil = set;
        return {};
    }

    Status Do(const SetStencilValue& set, int /*depth*/) {
        Device::Impl::State& state = impl_.state;
        std::array<std::uint32_t, 2>& values =
            set.which == SetStencilValue::Which::kCompareMask ? state.stencil_compare_mask
            : set.which == SetStencilValue::Which::kWriteMask ? state.stencil_write_mask
                                                              : state.stencil_reference;
        if (set.front) {
            values[0] = set.value;
        }
        if (set.back) {
            values[1] = set.value;
        }
        return {};
    }

    Status Do(const SetCullState& set, int /*depth*/) {
        impl_.state.cull = set;
        return {};
    }

    Status Do(const SetDepthClamp& set, int /*depth*/) {
        if (set.clamp && !impl_.core->depth_clamp) {
            return Fail(Errc::kUnsupported, "depth clamping, which the device does not do");
        }
        impl_.state.depth_clamp = set.clamp;
        return {};
    }

    Status Do(const SetDepthBias& set, int /*depth*/) {
        if (set.clamp != 0.0F && !impl_.core->depth_bias_clamp) {
            return Fail(Errc::kUnsupported, "a clamped polygon offset, which the device does not clamp");
        }
        impl_.state.depth_bias = set;
        return {};
    }

    Status Do(const SetColorState& set, int /*depth*/) {
        if ((set.blended >> kColorTargets) != 0) {
            return Fail(Errc::kInvalidArgument, std::format("blending of colour targets {:#x}", set.blended));
        }
        impl_.state.color = set;
        return {};
    }

    Status Do(const SetSampleMask& set, int /*depth*/) {
        impl_.state.sample_mask = set.mask;
        return {};
    }

    Status Do(const SetAlphaToCoverage& set, int /*depth*/) {
        impl_.state.alpha_to_coverage = set.enable;
        return {};
    }

    Status Do(const SetAlphaReference& set, int /*depth*/) {
        impl_.state.alpha_reference = set.reference;
        return {};
    }

    Status Do(const SetChannelMasks& set, int /*depth*/) {
        if (std::ranges::any_of(set.masks, [](std::uint8_t mask) { return mask > SetChannelMasks::kAll; })) {
            return Fail(Errc::kInvalidArgument, "a channel mask of more than four channels");
        }
        impl_.state.channels = set;
        return {};
    }

    Status Do(const SetBlendFunction& set, int /*depth*/) {
        if (set.target >= kColorTargets) {
            return Fail(Errc::kInvalidArgument, std::format("blending of colour target {}", set.target));
        }
        impl_.state.blends.at(set.target) = set.function;
        return {};
    }

    Status Do(const SetBlendColor& set, int /*depth*/) {
        impl_.state.blend_color = set.color;
        return {};
    }

    Status Do(const ClearColor& clear, int /*depth*/) {
        if (impl_.state.targets.empty()) {
            return NoTargets();
        }
        if (clear.index >= impl_.state.targets.size()) {
            return Fail(Errc::kInvalidArgument, std::format("a clear of colour target {} with {} targets", clear.index,
                                                            impl_.state.targets.size()));
        }
        if (clear.mask != 0xF) {
            return Fail(Errc::kUnsupported, std::format("a clear of some channels only (mask {:#x})", clear.mask));
        }
        if (Status begun = BeginRendering(DepthTargetLayout({}, {})); !begun) {
            return begun;
        }
        VkClearAttachment attachment{.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = clear.index};
        std::ranges::copy(clear.color, std::begin(attachment.clearValue.color.float32));
        const VkClearRect rect{.rect = {.offset = {0, 0}, .extent = extent_}, .baseArrayLayer = 0, .layerCount = 1};
        vk_.vkCmdClearAttachments(commands_, 1, &attachment, 1, &rect);
        return {};
    }

    Status Do(const UpdateBuffer& update, int /*depth*/) {
        const std::uint64_t size = update.data.size();
        if (update.offset % 4 != 0 || size % 4 != 0 || size > kLargestUpdate) {
            return Fail(Errc::kUnsupported,
                        std::format("an update of {:#x} bytes at {:#x} of a pool (Biwa updates whole 4-byte words, "
                                    "up to 64 KiB)",
                                    size, update.offset));
        }
        if (update.offset > update.pool->storage().size() || size > update.pool->storage().size() - update.offset) {
            return Fail(Errc::kInvalidArgument, std::format("an update of {:#x} bytes at {:#x} of a pool of {:#x}",
                                                            size, update.offset, update.pool->storage().size()));
        }
        if (size == 0) {
            return {};
        }
        std::erase_if(versions_, [&](const auto& version) {
            const auto& [pool, offset, bytes] = version.first;
            return pool == update.pool.get() && offset < update.offset + size && update.offset < offset + bytes;
        });
        if (update.pool->update_only()) {
            const std::span<std::byte> bytes = update.pool->storage().subspan(update.offset, size);
            overwritten_.push_back(
                {.pool = update.pool, .offset = update.offset, .before = {bytes.begin(), bytes.end()}});
            std::ranges::copy(update.data, bytes.begin());
            return {};
        }
        Result<PoolBacking*> buffer = BufferOf(impl_.core, *update.pool);
        if (!buffer) {
            return std::unexpected(std::move(buffer).error());
        }
        if (rendering_) {
            Hold({.pool = update.pool.get(), .offset = update.offset},
                 {.buffer = (*buffer)->buffer, .base = (*buffer)->base, .data = update.data});
        } else {
            Update((*buffer)->buffer, (*buffer)->base + update.offset, update.data);
        }
        WritesBack({.pool = update.pool, .offset = update.offset, .size = size});
        return {};
    }

    // Updates one after another (a game makes many of a few bytes each before a draw) need one
    // barrier before them all, and one after: another between two only where they overlap.
    void Update(VkBuffer buffer, std::uint64_t offset, std::span<const std::byte> data) {
        const auto overlaps = [&](const Updated& earlier) {
            return earlier.buffer == buffer && offset < earlier.end && earlier.begin < offset + data.size();
        };
        Mark({.kind = Pass::Kind::kUpdate});
        if (updated_.empty() || std::ranges::any_of(updated_, overlaps)) {
            barrier_owed_ = true;
            Settle();
        }
        vk_.vkCmdUpdateBuffer(commands_, buffer, offset, data.size(), data.data());
        updated_.push_back({.buffer = buffer, .begin = offset, .end = offset + data.size()});
        barrier_owed_ = true;
    }

    // Updates made while rendering, which Vulkan does not let commands do, are held until it ends:
    // what was drawn before reads the buffer as it was, and a draw that reads what they changed
    // reads a copy of its own (ReadBuffer), so that a game that updates a uniform buffer between
    // draws goes on rendering. Held in order of place, none over another: a later one takes the
    // place of what it covers.
    struct Place {
        const Pool* pool = nullptr;
        std::uint64_t offset = 0;
        auto operator<=>(const Place&) const = default;
    };
    struct Held {
        VkBuffer buffer = VK_NULL_HANDLE;
        std::uint64_t base = 0;           // where in it the pool's bytes begin
        std::span<const std::byte> data;  // the command's, which the submission's lists keep
    };
    using HeldUpdates = std::map<Place, Held>;
    // The first held update with bytes from `offset` on (that ends after it), of the pool or past it.
    HeldUpdates::iterator FirstHeld(const Pool& pool, std::uint64_t offset) {
        auto at = held_.upper_bound({.pool = &pool, .offset = offset});
        if (at != held_.begin()) {
            const auto before = std::prev(at);
            if (before->first.pool == &pool && before->first.offset + before->second.data.size() > offset) {
                return before;
            }
        }
        return at;
    }
    void Hold(Place place, Held update) {
        const std::uint64_t end = place.offset + update.data.size();
        for (auto at = FirstHeld(*place.pool, place.offset);
             at != held_.end() && at->first.pool == place.pool && at->first.offset < end;) {
            const auto [earlier, held] = *at;
            at = held_.erase(at);
            if (earlier.offset < place.offset) {
                held_.emplace(earlier, Held{.buffer = held.buffer,
                                            .base = held.base,
                                            .data = held.data.first(place.offset - earlier.offset)});
            }
            if (earlier.offset + held.data.size() > end) {
                at = held_
                         .emplace(Place{.pool = place.pool, .offset = end},
                                  Held{.buffer = held.buffer,
                                       .base = held.base,
                                       .data = held.data.subspan(end - earlier.offset)})
                         .first;
            }
        }
        held_.emplace(place, update);
    }
    bool HeldIn(const Pool& pool, std::uint64_t offset, std::uint64_t size) {
        const auto at = FirstHeld(pool, offset);
        return at != held_.end() && at->first.pool == &pool && at->first.offset < offset + size;
    }
    // Copies the bytes held updates give `out`, a pool's bytes from `offset`; whether that is all of them.
    bool CopyHeld(const Pool& pool, std::uint64_t offset, std::span<std::byte> out) {
        std::uint64_t done = offset;
        const std::uint64_t end = offset + out.size();
        for (auto at = FirstHeld(pool, offset); done < end; ++at) {
            if (at == held_.end() || at->first.pool != &pool || at->first.offset > done) {
                return false;
            }
            const std::span<const std::byte> bytes = at->second.data.subspan(done - at->first.offset);
            const std::uint64_t size = std::min<std::uint64_t>(bytes.size(), end - done);
            std::ranges::copy(bytes.first(size), out.begin() + static_cast<std::ptrdiff_t>(done - offset));
            done += size;
        }
        return true;
    }
    // Before a draw reads a pool's bytes where they are (vertices, indices, an indirect draw's
    // arguments, a storage buffer it writes): the updates held of them are made.
    void ReadInPlace(const Pool& pool, std::uint64_t offset, std::uint64_t size) {
        if (HeldIn(pool, offset, size)) {
            EndRendering(Restart::kUpdate);
        }
    }

    // Room for `size` bytes of a buffer as one draw reads them (Impl::free_versions).
    struct Room {
        std::span<std::byte> bytes;
        VkDescriptorBufferInfo where{};
    };
    Result<Room> RoomForVersion(std::uint64_t size) {
        const std::uint64_t alignment = std::max(impl_.core->uniform_alignment, impl_.core->storage_alignment);
        std::uint64_t at = (versions_used_ + alignment - 1) / alignment * alignment;
        if (pending_.versions.empty() || at + size > pending_.versions.back()->storage().size()) {
            constexpr std::uint64_t kSize = Device::Impl::kVersionsSize;
            if (size <= kSize && !impl_.free_versions.empty()) {
                pending_.versions.push_back(std::move(impl_.free_versions.back()));
                impl_.free_versions.pop_back();
            } else {
                pending_.versions.push_back(std::make_shared<Pool>(std::max(size, kSize)));
            }
            at = 0;
        }
        Result<PoolBacking*> buffer = BufferOf(impl_.core, *pending_.versions.back());
        if (!buffer) {
            return std::unexpected(std::move(buffer).error());
        }
        versions_used_ = at + size;
        return Room{.bytes = std::span((*buffer)->mapped + at, size),
                    .where = {.buffer = (*buffer)->buffer, .offset = (*buffer)->base + at, .range = size}};
    }

    // The pools' memory is the host's, which a GPU with memory of its own reaches over its bus: a
    // dispatch of many workgroups that each read the same lights, or count into one buffer, waits for
    // it. Such a dispatch works on copies in the device's memory, made before it, of the ranges it
    // writes (a counter is a few bytes, and each count another wait) and those of a KiB or more that
    // it reads, and what it wrote is copied back to the pool after it, so that the pool always has
    // the bytes. Until something else writes there, what reads those bytes
    // next in the submission (the draws a culling's lists are for) reads the copy.
    static constexpr std::uint64_t kLeastLocal = 1024;
    static constexpr std::uint64_t kManyWorkgroups = 32;  // fewer read little: copying is the slower
    struct Local {
        const Pool* pool = nullptr;
        std::uint64_t offset = 0;
        std::uint64_t size = 0;
        VkDescriptorBufferInfo from{};  // where the bytes are: the pool's buffer
        VkDescriptorBufferInfo copy{};
        bool written = false;
    };
    using Range = std::tuple<const Pool*, std::uint64_t, std::uint64_t>;  // its offset and size
    static bool Overlap(const Range& a, const Range& b) {
        const auto& [a_pool, a_offset, a_size] = a;
        const auto& [b_pool, b_offset, b_size] = b;
        return a_pool == b_pool && a_offset < b_offset + b_size && b_offset < a_offset + a_size;
    }
    // Something else writes to the range: copies of its bytes no longer hold them.
    void ForgetLocals(const Range& range) {
        std::erase_if(locals_, [&](const auto& local) { return Overlap(local.first, range); });
    }
    // The copy that holds a range's bytes, if one does.
    [[nodiscard]] std::optional<VkDescriptorBufferInfo> LocalCopy(const Range& range) const {
        const auto& [pool, offset, size] = range;
        for (auto at = locals_.lower_bound({pool, 0, 0}); at != locals_.end(); ++at) {
            const auto& [of, begin, length] = at->first;
            if (of != pool || begin > offset) {
                break;
            }
            if (offset + size <= begin + length) {
                return VkDescriptorBufferInfo{
                    .buffer = at->second.buffer, .offset = at->second.offset + (offset - begin), .range = size};
            }
        }
        return std::nullopt;
    }
    // Room for `size` bytes in the device's memory, for this submission (Impl::free_locals).
    Result<VkDescriptorBufferInfo> RoomForLocal(std::uint64_t size) {
        constexpr std::uint64_t kSize = Device::Impl::kLocalsSize;
        const std::uint64_t alignment = std::max(impl_.core->uniform_alignment, impl_.core->storage_alignment);
        std::uint64_t at = (locals_used_ + alignment - 1) / alignment * alignment;
        if (pending_.locals.empty() || at + size > kSize) {
            if (impl_.free_locals.empty()) {
                Result<std::unique_ptr<PoolBacking>> made = MakeBuffer(impl_.core, kSize, true);
                if (!made) {
                    return std::unexpected(std::move(made).error());
                }
                pending_.locals.push_back(*std::move(made));
            } else {
                pending_.locals.push_back(std::move(impl_.free_locals.back()));
                impl_.free_locals.pop_back();
            }
            at = 0;
        }
        locals_used_ = at + size;
        return VkDescriptorBufferInfo{.buffer = pending_.locals.back()->buffer, .offset = at, .range = size};
    }
    // What a dispatch reads or writes a range through: a copy, for those it is worth one (above).
    Result<VkDescriptorBufferInfo> Localize(Pool& pool, std::uint64_t offset, std::uint64_t size, bool written,
                                            std::vector<Local>& locals) {
        const auto same = std::ranges::find_if(locals, [&](const Local& local) {
            return local.pool == &pool && local.offset == offset && local.size == size;
        });
        if (same != locals.end()) {
            same->written = same->written || written;
            return same->copy;
        }
        if (const std::optional<VkDescriptorBufferInfo> copy = LocalCopy({&pool, offset, size}); copy && !written) {
            return *copy;
        }
        // The constants of a pool that only updates write are in a buffer of their own (ReadBuffer).
        const Result<VkDescriptorBufferInfo> from =
            pool.update_only() ? ReadBuffer(pool, offset, size) : BufferInPlace(pool, offset, size);
        if (!from) {
            return from;
        }
        const Result<VkDescriptorBufferInfo> copy = RoomForLocal(size);
        if (copy) {
            locals.push_back(
                {.pool = &pool, .offset = offset, .size = size, .from = *from, .copy = *copy, .written = written});
        }
        return copy;
    }
    // Copies the dispatch's ranges to the device's memory (`back`: what it wrote, from there).
    void CopyLocals(const std::vector<Local>& locals, bool back) {
        bool any = false;
        for (const Local& local : locals) {
            if (back && !local.written) {
                continue;
            }
            if (!any) {
                barrier_owed_ = true;  // what was written there is seen
                Settle();
                any = true;
            }
            const VkBufferCopy region{.srcOffset = back ? local.copy.offset : local.from.offset,
                                      .dstOffset = back ? local.from.offset : local.copy.offset,
                                      .size = local.size};
            vk_.vkCmdCopyBuffer(commands_, back ? local.copy.buffer : local.from.buffer,
                                back ? local.from.buffer : local.copy.buffer, 1, &region);
            if (!pending_.passes.empty()) {
                pending_.passes.back().copied += local.size;
            }
        }
        barrier_owed_ = barrier_owed_ || any;
    }

    // Where a draw or dispatch reads `size` bytes at `offset` of a pool as a uniform buffer, or a
    // storage buffer it does not write: the pool's buffer; or, where that does not hold them yet, a
    // copy made for it (shared by those that read the same bytes): of a pool of constants, and of a
    // range that held updates give all of. One that they give some of is updated first. Or the copy
    // a dispatch worked on, which has the pool's bytes.
    Result<VkDescriptorBufferInfo> ReadBuffer(Pool& pool, std::uint64_t offset, std::uint64_t size) {
        const bool held = !pool.update_only() && HeldIn(pool, offset, size);
        if (pool.update_only() || held) {
            const std::tuple key{static_cast<const Pool*>(&pool), offset, size};
            if (const auto found = versions_.find(key); found != versions_.end()) {
                return found->second;
            }
            Result<Room> room = RoomForVersion(size);
            if (!room) {
                return std::unexpected(std::move(room).error());
            }
            if (!held) {
                std::ranges::copy(pool.storage().subspan(offset, size), room->bytes.begin());
            }
            if (!held || CopyHeld(pool, offset, room->bytes)) {
                versions_.emplace(key, room->where);
                return room->where;
            }
            EndRendering(Restart::kUpdate);
        }
        if (const std::optional<VkDescriptorBufferInfo> copy = LocalCopy({&pool, offset, size})) {
            return *copy;
        }
        return BufferInPlace(pool, offset, size);
    }
    Result<VkDescriptorBufferInfo> BufferInPlace(Pool& pool, std::uint64_t offset, std::uint64_t size) {
        Result<PoolBacking*> buffer = BufferOf(impl_.core, pool);
        if (!buffer) {
            return std::unexpected(std::move(buffer).error());
        }
        return VkDescriptorBufferInfo{.buffer = (*buffer)->buffer, .offset = (*buffer)->base + offset, .range = size};
    }

    Status Do(const ClearTexture& clear, int /*depth*/) {
        Result<TextureBacking*> image = ColorImageOf(impl_.core, *clear.texture);
        if (!image) {
            return std::unexpected(std::move(image).error());
        }
        EndRendering(Restart::kTransfer);
        Mark({.kind = Pass::Kind::kCopy});
        Transition(**image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        Written(**image);
        VkClearColorValue color{};
        std::ranges::copy(clear.color, std::begin(color.float32));
        vk_.vkCmdClearColorImage(commands_, (*image)->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &kColor);
        return {};
    }

    Status Do(const BlitTexture& blit, int /*depth*/) {
        // Inside a level and layer of the texture.
        const auto inside = [](const Rect& rect, const TextureDesc& desc, std::uint32_t level, std::uint32_t layer) {
            if (level >= desc.levels || layer >= desc.layers) {
                return false;
            }
            const std::uint32_t width = std::max(desc.width >> level, 1U);
            const std::uint32_t height = std::max(desc.height >> level, 1U);
            return rect.width != 0 && rect.height != 0 && rect.x <= width && rect.width <= width - rect.x &&
                   rect.y <= height && rect.height <= height - rect.y;
        };
        if (!inside(blit.from, blit.source->desc(), blit.from_level, blit.from_layer) ||
            !inside(blit.to, blit.destination->desc(), blit.to_level, blit.to_layer)) {
            return Fail(Errc::kInvalidArgument,
                        std::format("a blit of {} x {} at ({}, {}) of level {}, layer {} to {} x {} at ({}, {}) of "
                                    "level {}, layer {} outside its textures",
                                    blit.from.width, blit.from.height, blit.from.x, blit.from.y, blit.from_level,
                                    blit.from_layer, blit.to.width, blit.to.height, blit.to.x, blit.to.y, blit.to_level,
                                    blit.to_layer));
        }
        if (blit.source == blit.destination) {
            return Fail(Errc::kUnsupported, "a blit within one texture");
        }
        if (blit.source->desc().samples != 1 || blit.destination->desc().samples != 1) {
            return Resolve(blit);
        }
        if (blit.source->desc().format == Format::kDepth24Stencil8 ||
            blit.destination->desc().format == Format::kDepth24Stencil8) {
            if (blit.from_level != 0 || blit.from_layer != 0 || blit.to_level != 0 || blit.to_layer != 0 ||
                blit.mirror_y) {
                return Fail(Errc::kUnsupported,
                            "a blit of depth-stencil textures of a level or layer but the first, or mirrored");
            }
            return CopyDepthStencil(blit);
        }
        Result<TextureBacking*> source = ColorImageOf(impl_.core, *blit.source);
        if (!source) {
            return std::unexpected(std::move(source).error());
        }
        Result<TextureBacking*> destination = ColorImageOf(impl_.core, *blit.destination);
        if (!destination) {
            return std::unexpected(std::move(destination).error());
        }
        EndRendering(Restart::kTransfer);
        Mark({.kind = Pass::Kind::kCopy});
        Transition(**source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Transition(**destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        Written(**destination);
        const auto corners = [](const Rect& rect) {
            return std::array<VkOffset3D, 2>{
                VkOffset3D{static_cast<std::int32_t>(rect.x), static_cast<std::int32_t>(rect.y), 0},
                VkOffset3D{static_cast<std::int32_t>(rect.x + rect.width),
                           static_cast<std::int32_t>(rect.y + rect.height), 1}};
        };
        VkImageBlit region{.srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                              .mipLevel = blit.from_level,
                                              .baseArrayLayer = blit.from_layer,
                                              .layerCount = 1},
                           .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                              .mipLevel = blit.to_level,
                                              .baseArrayLayer = blit.to_layer,
                                              .layerCount = 1}};
        std::ranges::copy(corners(blit.from), std::begin(region.srcOffsets));
        std::ranges::copy(corners(blit.to), std::begin(region.dstOffsets));
        if (blit.mirror_y) {  // the source's rows from its last: a blit reverses what it reads backwards
            std::swap(region.srcOffsets[0].y, region.srcOffsets[1].y);
        }
        vk_.vkCmdBlitImage(commands_, (*source)->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (*destination)->image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                           blit.linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        return {};
    }

    // A blit of a multisampled texture: its samples resolved into a texture of one a texel, as NVN's
    // downsample does with all of a texture.
    Status Resolve(const BlitTexture& blit) {
        const TextureDesc& from = blit.source->desc();
        const TextureDesc& to = blit.destination->desc();
        const auto whole = [](const Rect& rect, const TextureDesc& desc) {
            return rect.x == 0 && rect.y == 0 && rect.width == desc.width && rect.height == desc.height;
        };
        if (to.samples != 1 || from.format != to.format || from.width != to.width || from.height != to.height ||
            !whole(blit.from, from) || !whole(blit.to, to) || blit.from_layer != 0 || blit.to_level != 0 ||
            blit.to_layer != 0 || blit.mirror_y) {
            return Fail(
                Errc::kUnsupported,
                std::format("a blit of {} x {} texels of {} samples in format {} to {} x {} of {} in format {} "
                            "(multisampled textures are only resolved, whole, into one of their size and format)",
                            blit.from.width, blit.from.height, from.samples, static_cast<int>(from.format),
                            blit.to.width, blit.to.height, to.samples, static_cast<int>(to.format)));
        }
        Result<TextureBacking*> source = ImageOf(impl_.core, *blit.source);
        if (!source) {
            return std::unexpected(std::move(source).error());
        }
        Result<TextureBacking*> destination = ImageOf(impl_.core, *blit.destination);
        if (!destination) {
            return std::unexpected(std::move(destination).error());
        }
        EndRendering(Restart::kTransfer);
        Mark({.kind = Pass::Kind::kCopy});
        if (from.format != Format::kDepth24Stencil8) {
            Transition(**source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            Transition(**destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            Written(**destination);
            constexpr VkImageSubresourceLayers kFirst{.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1};
            const VkImageResolve region{
                .srcSubresource = kFirst, .dstSubresource = kFirst, .extent = {from.width, from.height, 1}};
            vk_.vkCmdResolveImage(commands_, (*source)->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  (*destination)->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            return {};
        }
        // Vulkan resolves depth and stencil only as rendering ends, at the colour output stage whatever
        // the attachments: a barrier of every stage on each side orders that with the rest.
        Transition(**source, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        Transition(**destination, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        Written(**destination);
        barrier_owed_ = true;
        Settle();
        const VkRenderingAttachmentInfo attachment{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = (*source)->view,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT,
            .resolveImageView = (*destination)->view,
            .resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        const VkRenderingInfo info{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                                   .renderArea = {.extent = {from.width, from.height}},
                                   .layerCount = 1,
                                   .pDepthAttachment = &attachment,
                                   .pStencilAttachment = &attachment};
        vk_.vkCmdBeginRendering(commands_, &info);
        vk_.vkCmdEndRendering(commands_);
        barrier_owed_ = true;
        return {};
    }

    // A blit between depth-stencil textures: a copy of depth and stencil (as a game copies its depth
    // target into another to sample it), or, scaled (as a game makes a smaller depth target from its
    // own), a blit of the nearest texels where the device blits its depth-stencil format.
    Status CopyDepthStencil(const BlitTexture& blit) {
        if (blit.source->desc().format != blit.destination->desc().format) {
            return Fail(Errc::kUnsupported, "a blit between a depth-stencil texture and a colour one");
        }
        const bool scaled = blit.from.width != blit.to.width || blit.from.height != blit.to.height;
        if (scaled) {
            VkFormatProperties properties{};
            vkGetPhysicalDeviceFormatProperties(impl_.core->physical, impl_.core->depth_stencil_format, &properties);
            constexpr VkFormatFeatureFlags kBlits = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
            if ((properties.optimalTilingFeatures & kBlits) != kBlits) {
                return Fail(Errc::kUnsupported,
                            "a scaled blit of depth-stencil textures, which the device does not blit");
            }
        }
        Result<TextureBacking*> source = ImageOf(impl_.core, *blit.source);
        if (!source) {
            return std::unexpected(std::move(source).error());
        }
        Result<TextureBacking*> destination = ImageOf(impl_.core, *blit.destination);
        if (!destination) {
            return std::unexpected(std::move(destination).error());
        }
        EndRendering(Restart::kTransfer);
        Mark({.kind = Pass::Kind::kCopy});
        Transition(**source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Transition(**destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        Written(**destination);
        const VkImageSubresourceLayers layers{.aspectMask = (*source)->aspects, .layerCount = 1};
        if (scaled) {  // nearest, as depth and stencil are not filtered
            const VkImageBlit region{
                .srcSubresource = layers,
                .srcOffsets = {{static_cast<std::int32_t>(blit.from.x), static_cast<std::int32_t>(blit.from.y), 0},
                               {static_cast<std::int32_t>(blit.from.x + blit.from.width),
                                static_cast<std::int32_t>(blit.from.y + blit.from.height), 1}},
                .dstSubresource = layers,
                .dstOffsets = {{static_cast<std::int32_t>(blit.to.x), static_cast<std::int32_t>(blit.to.y), 0},
                               {static_cast<std::int32_t>(blit.to.x + blit.to.width),
                                static_cast<std::int32_t>(blit.to.y + blit.to.height), 1}}};
            vk_.vkCmdBlitImage(commands_, (*source)->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (*destination)->image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
            return {};
        }
        const VkImageCopy region{
            .srcSubresource = layers,
            .srcOffset = {static_cast<std::int32_t>(blit.from.x), static_cast<std::int32_t>(blit.from.y), 0},
            .dstSubresource = layers,
            .dstOffset = {static_cast<std::int32_t>(blit.to.x), static_cast<std::int32_t>(blit.to.y), 0},
            .extent = {blit.from.width, blit.from.height, 1}};
        vk_.vkCmdCopyImage(commands_, (*source)->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (*destination)->image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        return {};
    }

    // A copy's rectangle of a texture and its rows in a pool, row_length texels apart: checked, and
    // the bytes from the first row's start to the last row's end.
    static Result<std::uint64_t> CopySpan(const TextureDesc& desc, std::uint32_t level, std::uint32_t layer,
                                          std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height,
                                          std::uint32_t row_length, const Pool& pool, std::uint64_t offset) {
        const std::uint32_t level_width = level < 32 ? std::max(desc.width >> level, 1U) : 0;
        const std::uint32_t level_height = level < 32 ? std::max(desc.height >> level, 1U) : 0;
        if (level >= desc.levels || layer >= desc.layers || width == 0 || height == 0 || x > level_width ||
            width > level_width - x || y > level_height || height > level_height - y) {
            return Fail(
                Errc::kInvalidArgument,
                std::format("a copy of {} x {} texels at ({}, {}) of level {} ({} x {}), layer {} of a texture "
                            "of {} levels, {} layers",
                            width, height, x, y, level, level_width, level_height, layer, desc.levels, desc.layers));
        }
        const std::uint64_t texel = TexelBytes(desc.format);
        if (texel == 0) {
            return Fail(Errc::kUnsupported, "compressed textures are not handled yet");
        }
        if (row_length != 0 && row_length < width) {
            return Fail(Errc::kInvalidArgument,
                        std::format("a copy of rows of {} texels {} texels apart", width, row_length));
        }
        const std::uint64_t pitch = std::uint64_t{row_length != 0 ? row_length : width} * texel;
        const std::uint64_t size = (pitch * (height - 1)) + (std::uint64_t{width} * texel);
        const std::uint64_t pool_size = pool.storage().size();
        if (offset % texel != 0 || offset > pool_size || size > pool_size - offset) {
            return Fail(Errc::kInvalidArgument,
                        std::format("a copy of {:#x} bytes at {:#x} of a pool of {:#x}", size, offset, pool_size));
        }
        return size;
    }

    Status Do(const CopyTextureToBuffer& copy, int /*depth*/) {
        const TextureDesc& desc = copy.texture->desc();
        Result<std::uint64_t> size = CopySpan(desc, copy.level, copy.layer, copy.x, copy.y, copy.width, copy.height,
                                              copy.row_length, *copy.pool, copy.offset);
        if (!size) {
            return std::unexpected(std::move(size).error());
        }
        const std::uint64_t texel = TexelBytes(desc.format);
        const std::uint64_t row_bytes = std::uint64_t{copy.width} * texel;
        const std::uint64_t pitch = copy.row_length != 0 ? std::uint64_t{copy.row_length} * texel : row_bytes;
        Result<TextureBacking*> image = ColorImageOf(impl_.core, *copy.texture);
        if (!image) {
            return std::unexpected(std::move(image).error());
        }
        Result<PoolBacking*> buffer = BufferOf(impl_.core, *copy.pool);
        if (!buffer) {
            return std::unexpected(std::move(buffer).error());
        }
        EndRendering(Restart::kTransfer);
        Mark({.kind = Pass::Kind::kCopy});
        barrier_owed_ = true;  // the pool's earlier reads and writes come before
        Transition(**image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        // Bottom up: a region for each row, the last row first.
        std::vector<VkBufferImageCopy> regions;
        const std::uint32_t rows = copy.bottom_up ? copy.height : 1;
        regions.reserve(rows);
        for (std::uint32_t row = 0; row < rows; ++row) {
            const std::uint32_t y = copy.bottom_up ? copy.y + copy.height - 1 - row : copy.y;
            regions.push_back({.bufferOffset = (*buffer)->base + copy.offset + (std::uint64_t{row} * pitch),
                               .bufferRowLength = copy.row_length,
                               .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                                    .mipLevel = copy.level,
                                                    .baseArrayLayer = copy.layer,
                                                    .layerCount = 1},
                               .imageOffset = {static_cast<std::int32_t>(copy.x), static_cast<std::int32_t>(y), 0},
                               .imageExtent = {copy.width, copy.bottom_up ? 1 : copy.height, 1}});
        }
        vk_.vkCmdCopyImageToBuffer(commands_, (*image)->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (*buffer)->buffer,
                                   static_cast<std::uint32_t>(regions.size()), regions.data());
        barrier_owed_ = true;
        // What reaches the game's memory: the rows, not the bytes between them (the game's own).
        const std::uint32_t pieces = pitch == row_bytes ? 1 : copy.height;
        for (std::uint32_t row = 0; row < pieces; ++row) {
            WritesBack({.pool = copy.pool,
                        .offset = copy.offset + (std::uint64_t{row} * pitch),
                        .size = pieces == 1 ? *size : row_bytes,
                        .red_and_blue_swapped = (*image)->red_and_blue_swapped});
        }
        return {};
    }

    Status Do(const CopyBufferToTexture& copy, int /*depth*/) {
        const TextureDesc& desc = copy.texture->desc();
        if (Result<std::uint64_t> size = CopySpan(desc, copy.level, copy.layer, copy.x, copy.y, copy.width, copy.height,
                                                  copy.row_length, *copy.pool, copy.offset);
            !size) {
            return std::unexpected(std::move(size).error());
        }
        Result<TextureBacking*> image = ColorImageOf(impl_.core, *copy.texture);
        if (!image) {
            return std::unexpected(std::move(image).error());
        }
        if ((*image)->red_and_blue_swapped) {
            return Fail(Errc::kUnsupported,
                        "copies into textures stored with red and blue swapped are not handled yet");
        }
        Result<PoolBacking*> buffer = BufferOf(impl_.core, *copy.pool);
        if (!buffer) {
            return std::unexpected(std::move(buffer).error());
        }
        // Whatever the copy leaves of the texture is the game's texels: upload them before.
        if (Status uploaded = Upload(*copy.texture, **image); !uploaded) {
            return uploaded;
        }
        EndRendering(Restart::kTransfer);
        Mark({.kind = Pass::Kind::kCopy});
        barrier_owed_ = true;  // the pool's earlier writes come before
        Transition(**image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        Written(**image);
        const VkBufferImageCopy region{
            .bufferOffset = (*buffer)->base + copy.offset,
            .bufferRowLength = copy.row_length,
            .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                 .mipLevel = copy.level,
                                 .baseArrayLayer = copy.layer,
                                 .layerCount = 1},
            .imageOffset = {static_cast<std::int32_t>(copy.x), static_cast<std::int32_t>(copy.y), 0},
            .imageExtent = {copy.width, copy.height, 1}};
        vk_.vkCmdCopyBufferToImage(commands_, (*buffer)->buffer, (*image)->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   1, &region);
        return {};
    }

    // While rendering, what a game's barrier orders among the draws is only what they write to
    // storage: what they draw is ordered already, and no draw reads it but through a copy, or in a
    // layout that ends the rendering. So with nothing stored rendering goes on, and the barrier
    // comes as it ends, for what comes after (or before a draw that stores: BeginDraw).
    Status Do(const Barrier& /*barrier*/, int /*depth*/) {
        if (rendering_ && !storage_written_) {
            barrier_held_ = true;
            return {};
        }
        EndRendering(Restart::kBarrier);
        barrier_owed_ = true;
        return {};
    }

    Status Do(const BindProgram& bind, int /*depth*/) {
        if (bind.program && bind.program->compute()) {
            impl_.state.compute_program = bind.program;
        } else {
            impl_.state.program = bind.program;
        }
        return {};
    }

    Status Do(const BindStorageBuffer& bind, int /*depth*/) {
        const std::uint64_t pool_size = bind.pool ? bind.pool->storage().size() : 0;
        if (bind.index >= kStorageBuffersPerStage || bind.offset > pool_size || bind.size > pool_size - bind.offset ||
            bind.size == 0) {
            return Fail(Errc::kInvalidArgument,
                        std::format("storage buffer {}: {:#x} bytes at {:#x} of a pool of {:#x}", bind.index, bind.size,
                                    bind.offset, pool_size));
        }
        if (bind.offset % impl_.core->storage_alignment != 0) {
            return Fail(Errc::kUnsupported, std::format("a storage buffer at {:#x} of a pool, which the device needs "
                                                        "aligned to {:#x}",
                                                        bind.offset, impl_.core->storage_alignment));
        }
        impl_.state.storage.at(static_cast<std::uint32_t>(bind.stage)).at(bind.index) = bind;
        return {};
    }

    Status Do(const Dispatch& dispatch, int /*depth*/) {
        if (!impl_.state.compute_program) {
            return Fail(Errc::kInvalidArgument, "a dispatch with no compute program bound");
        }
        Result<Program*> run = RunProgram(*impl_.state.compute_program);
        if (!run) {
            return std::unexpected(std::move(run).error());
        }
        Result<ProgramBacking*> program = ProgramOf(impl_.core, **run);
        if (!program) {
            return std::unexpected(std::move(program).error());
        }
        EndRendering(Restart::kDispatch);
        Descriptors descriptors;
        const std::uint64_t workgroups = std::uint64_t{dispatch.x} * dispatch.y * dispatch.z;
        descriptors.localized = workgroups >= kManyWorkgroups && !Aliased(**program);
        if (Status prepared = Prepare(**program, false, descriptors); !prepared) {
            return prepared;
        }
        const std::uint32_t name = NameOf(**program);
        Mark({.kind = Pass::Kind::kCompute, .program = name});
        if (!pending_.passes.empty()) {
            Pass& pass = pending_.passes.back();
            pass.workgroups += workgroups;
            pass.left += descriptors.left;
            pass.left_bytes += descriptors.left_bytes;
        }
        CopyLocals(descriptors.locals, false);
        vk_.vkCmdBindPipeline(commands_, VK_PIPELINE_BIND_POINT_COMPUTE, (*program)->compute_pipeline);
        if (!descriptors.writes.empty()) {
            vk_.vkCmdPushDescriptorSetKHR(commands_, VK_PIPELINE_BIND_POINT_COMPUTE, (*program)->layout, 0,
                                          static_cast<std::uint32_t>(descriptors.writes.size()),
                                          descriptors.writes.data());
        }
        Settle();
        vk_.vkCmdDispatch(commands_, dispatch.x, dispatch.y, dispatch.z);
        ++impl_.stats.dispatches;
        Drawn(name);
        StorageWritten();
        CopyLocals(descriptors.locals, true);
        for (const Local& local : descriptors.locals) {
            if (!local.pool->update_only()) {
                locals_.insert_or_assign({local.pool, local.offset, local.size}, local.copy);
            }
        }
        return {};
    }

    Status Do(const BindUniformBuffer& bind, int /*depth*/) {
        const auto stage = static_cast<std::uint32_t>(bind.stage);
        const std::uint64_t pool_size = bind.pool->storage().size();
        if (stage >= kStages || bind.index >= kUniformBuffersPerStage || bind.offset > pool_size ||
            bind.size > pool_size - bind.offset) {
            return Fail(Errc::kInvalidArgument, std::format("uniform buffer {} of stage {}: {:#x} bytes at {:#x} of a "
                                                            "pool of {:#x}",
                                                            bind.index, stage, bind.size, bind.offset, pool_size));
        }
        if (bind.offset % impl_.core->uniform_alignment != 0) {
            return Fail(Errc::kUnsupported, std::format("a uniform buffer at {:#x} of a pool, which the device needs "
                                                        "aligned to {:#x}",
                                                        bind.offset, impl_.core->uniform_alignment));
        }
        impl_.state.uniforms.at(stage).at(bind.index) = bind;
        return {};
    }

    Status Do(const SetViewport& viewport, int /*depth*/) {
        if (viewport.width <= 0 || viewport.height <= 0) {
            return Fail(Errc::kUnsupported, std::format("a viewport of {} x {}", viewport.width, viewport.height));
        }
        impl_.state.viewport = viewport;
        return {};
    }

    Status Do(const SetDepthRange& range, int /*depth*/) {
        const auto inside = [](float depth) { return depth >= 0.0F && depth <= 1.0F; };
        if (!inside(range.min_depth) || !inside(range.max_depth)) {
            return Fail(Errc::kUnsupported,
                        std::format("a depth range from {} to {}", range.min_depth, range.max_depth));
        }
        impl_.state.depth_range = range;
        return {};
    }

    Status Do(const SetScissor& scissor, int /*depth*/) {
        if (scissor.x < 0 || scissor.y < 0 || scissor.width < 0 || scissor.height < 0) {
            return Fail(Errc::kInvalidArgument, std::format("a scissor of {} x {} at ({}, {})", scissor.width,
                                                            scissor.height, scissor.x, scissor.y));
        }
        impl_.state.scissor = scissor;
        return {};
    }

    Status Do(const BindTexture& bind, int /*depth*/) {
        if (bind.index >= kTexturesPerStage) {
            return Fail(Errc::kInvalidArgument,
                        std::format("texture {} of a stage's {}", bind.index, kTexturesPerStage));
        }
        auto& slot = impl_.state.textures.at(static_cast<std::uint32_t>(bind.stage)).at(bind.index);
        if (!bind.texture) {
            slot.reset();
            return {};
        }
        const TextureDesc& desc = bind.texture->desc();
        const ViewDesc& view = bind.view;
        const std::uint32_t levels =
            view.levels != 0 ? view.levels : desc.levels - std::min(view.base_level, desc.levels);
        const bool cube = view.type == ViewType::kCube || view.type == ViewType::kCubeArray;
        if (view.base_level + levels > desc.levels || levels == 0 || view.layers == 0 ||
            view.base_layer + view.layers > desc.layers ||
            ((view.type == ViewType::k2D || view.type == ViewType::k3D) && view.layers != 1) ||
            (view.type == ViewType::kCube && view.layers != 6) ||
            (cube && (view.layers % 6 != 0 || desc.width != desc.height))) {
            return Fail(Errc::kInvalidArgument,
                        std::format("a view of levels {}+{}, layers {}+{} as type {} of a texture of {} levels and {} "
                                    "layers",
                                    view.base_level, levels, view.base_layer, view.layers, static_cast<int>(view.type),
                                    desc.levels, desc.layers));
        }
        slot = bind;
        return {};
    }

    Status Do(const BindImage& bind, int /*depth*/) {
        if (bind.index >= kImagesPerStage) {
            return Fail(Errc::kInvalidArgument, std::format("image {} of a stage's {}", bind.index, kImagesPerStage));
        }
        auto& slot = impl_.state.images.at(static_cast<std::uint32_t>(bind.stage)).at(bind.index);
        if (!bind.texture) {
            slot.reset();
            return {};
        }
        // An image is its view's base level, as the console's surface instructions (which take no
        // level) see it, and a cube or cube array view is its faces' layers, a 2D array.
        const TextureDesc& desc = bind.texture->desc();
        BindImage image = bind;
        ViewDesc& view = image.view;
        view.levels = 1;
        if (view.type == ViewType::kCube || view.type == ViewType::kCubeArray) {
            view.type = ViewType::k2DArray;
        }
        if (!desc.storage) {
            return Fail(Errc::kInvalidArgument, "an image of a texture not made to be one");
        }
        if (view.base_level >= desc.levels || view.layers == 0 || view.base_layer + view.layers > desc.layers ||
            (view.type != ViewType::k2D && view.type != ViewType::k2DArray && view.type != ViewType::k3D) ||
            (view.type != ViewType::k2DArray && view.layers != 1)) {
            return Fail(Errc::kUnsupported,
                        std::format("an image of level {}, layers {}+{} as type {} of a texture of {} levels and "
                                    "{} layers",
                                    view.base_level, view.base_layer, view.layers, static_cast<int>(view.type),
                                    desc.levels, desc.layers));
        }
        slot = std::move(image);
        return {};
    }

    Status Do(const SetVertexAttributes& set, int /*depth*/) {
        if (set.attributes.size() > kVertexAttributes) {
            return Fail(Errc::kUnsupported, std::format("{} vertex attributes", set.attributes.size()));
        }
        for (const VertexAttribute& attribute : set.attributes) {
            if (attribute.location >= kVertexAttributes || attribute.stream >= kVertexStreams ||
                attribute.offset > kMostVertexOffset ||
                std::ranges::count(set.attributes, attribute.location, &VertexAttribute::location) > 1) {
                return Fail(Errc::kInvalidArgument,
                            std::format("a vertex attribute at location {}, {} bytes into stream {}",
                                        attribute.location, attribute.offset, attribute.stream));
            }
        }
        impl_.state.vertex_attributes = set.attributes;
        return {};
    }

    Status Do(const SetVertexStreams& set, int /*depth*/) {
        if (set.streams.size() > kVertexStreams) {
            return Fail(Errc::kUnsupported, std::format("{} vertex streams", set.streams.size()));
        }
        for (const VertexStream& stream : set.streams) {
            if (stream.stride > kMostVertexStride) {
                return Fail(Errc::kUnsupported, std::format("vertices {} bytes apart", stream.stride));
            }
            if (stream.divisor > 1) {
                return Fail(Errc::kUnsupported,
                            std::format("a vertex stream read once each {} instances", stream.divisor));
            }
        }
        impl_.state.vertex_streams = set.streams;
        return {};
    }

    Status Do(const BindVertexBuffer& bind, int /*depth*/) {
        const std::uint64_t pool_size = bind.pool ? bind.pool->storage().size() : 0;
        if (bind.stream >= kVertexStreams || bind.offset > pool_size || bind.size > pool_size - bind.offset) {
            return Fail(Errc::kInvalidArgument, std::format("vertex buffer {}: {:#x} bytes at {:#x} of a pool of {:#x}",
                                                            bind.stream, bind.size, bind.offset, pool_size));
        }
        impl_.state.vertex_buffers.at(bind.stream) = bind;
        return {};
    }

    Status Do(const Draw& draw, int /*depth*/) {
        if (Result<bool> ready = BeginDraw(draw.primitive); !ready || !*ready) {
            return ready ? Status{} : std::unexpected(std::move(ready).error());
        }
        vk_.vkCmdDraw(commands_, draw.count, draw.instances, draw.first, draw.first_instance);
        ++impl_.stats.draws;
        return {};
    }

    Status Do(const DrawIndexed& draw, int /*depth*/) {
        const std::uint64_t pool_size = draw.pool ? draw.pool->storage().size() : 0;
        const std::uint64_t index_size = draw.type == IndexType::kU32 ? 4 : draw.type == IndexType::kU16 ? 2 : 1;
        if (draw.offset > pool_size || std::uint64_t{draw.count} * index_size > pool_size - draw.offset ||
            draw.offset % index_size != 0) {
            return Fail(Errc::kInvalidArgument, std::format("{} indices of {} bytes at {:#x} of a pool of {:#x}",
                                                            draw.count, index_size, draw.offset, pool_size));
        }
        if (draw.type == IndexType::kU8) {
            return Fail(Errc::kUnsupported, "a draw with 8-bit indices");
        }
        ReadInPlace(*draw.pool, draw.offset, std::uint64_t{draw.count} * index_size);
        Result<PoolBacking*> buffer = BufferOf(impl_.core, *draw.pool);
        if (!buffer) {
            return std::unexpected(std::move(buffer).error());
        }
        if (Result<bool> ready = BeginDraw(draw.primitive); !ready || !*ready) {
            return ready ? Status{} : std::unexpected(std::move(ready).error());
        }
        vk_.vkCmdBindIndexBuffer(commands_, (*buffer)->buffer, (*buffer)->base + draw.offset,
                                 draw.type == IndexType::kU32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        vk_.vkCmdDrawIndexed(commands_, draw.count, draw.instances, 0, draw.base_vertex, draw.first_instance);
        ++impl_.stats.draws;
        return {};
    }

    Status Do(const DrawIndexedIndirect& draw, int /*depth*/) {
        const std::uint64_t pool_size = draw.pool ? draw.pool->storage().size() : 0;
        const std::uint64_t arguments_size = draw.arguments_pool ? draw.arguments_pool->storage().size() : 0;
        const std::uint64_t index_size = draw.type == IndexType::kU32 ? 4 : draw.type == IndexType::kU16 ? 2 : 1;
        if (draw.offset > pool_size || draw.offset % index_size != 0 || draw.arguments > arguments_size ||
            kIndirectDrawBytes > arguments_size - draw.arguments || draw.arguments % 4 != 0) {
            return Fail(
                Errc::kInvalidArgument,
                std::format("an indirect draw of indices of {} bytes at {:#x} of a pool of {:#x}, its arguments "
                            "at {:#x} of a pool of {:#x}",
                            index_size, draw.offset, pool_size, draw.arguments, arguments_size));
        }
        if (draw.type == IndexType::kU8) {
            return Fail(Errc::kUnsupported, "a draw with 8-bit indices");
        }
        // Without the feature the first instance must be 0, which only the GPU may know.
        if (!impl_.core->indirect_instance) {
            return Fail(Errc::kUnsupported, "an indirect draw on a device without drawIndirectFirstInstance");
        }
        ReadInPlace(*draw.pool, draw.offset, pool_size - draw.offset);  // how many it reads only the GPU may know
        ReadInPlace(*draw.arguments_pool, draw.arguments, kIndirectDrawBytes);
        Result<PoolBacking*> buffer = BufferOf(impl_.core, *draw.pool);
        if (!buffer) {
            return std::unexpected(std::move(buffer).error());
        }
        Result<PoolBacking*> arguments = BufferOf(impl_.core, *draw.arguments_pool);
        if (!arguments) {
            return std::unexpected(std::move(arguments).error());
        }
        // What wrote the arguments comes before: the game as it submits, and the GPU by the barrier owed
        // after its writes, which rendering begins with (Settle: every stage's reads, the indirect ones).
        if (Result<bool> ready = BeginDraw(draw.primitive); !ready || !*ready) {
            return ready ? Status{} : std::unexpected(std::move(ready).error());
        }
        vk_.vkCmdBindIndexBuffer(commands_, (*buffer)->buffer, (*buffer)->base + draw.offset,
                                 draw.type == IndexType::kU32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        static_assert(sizeof(VkDrawIndexedIndirectCommand) == kIndirectDrawBytes);
        vk_.vkCmdDrawIndexedIndirect(commands_, (*arguments)->buffer, (*arguments)->base + draw.arguments, 1,
                                     kIndirectDrawBytes);
        ++impl_.stats.draws;
        return {};
    }

    Status Do(const Call& call, int depth) { return Run(*call.list, depth + 1); }

    // What shaders read where no uniform or storage buffer is bound; past its end they read zeros too
    // (robust buffer access).
    static constexpr std::uint64_t kZeroBufferSize = 256;
    Pool& ZeroBuffer() {
        if (!impl_.zero_buffer) {
            impl_.zero_buffer = std::make_shared<Pool>(kZeroBufferSize);
        }
        return *impl_.zero_buffer;
    }

    // The descriptors a program's shaders read: uniform buffers, its constants, storage buffers,
    // textures and images (uploaded and put in their layouts first, outside rendering).
    struct Descriptors {
        std::vector<VkDescriptorBufferInfo> buffers;
        std::vector<VkDescriptorImageInfo> images;
        std::vector<VkWriteDescriptorSet> writes;
        bool writes_storage = false;
        bool localized = false;  // a dispatch that works on copies of the ranges it is given
        std::uint64_t left = 0;  // of those worth a copy, the ones it works on where they are
        std::uint64_t left_bytes = 0;
        std::vector<Local> locals;  // those
        std::uint64_t general = 0;  // textures sampled in the general layout (Pass)
        // The depth target's layout for the draw: what it samples of it in place is only read there.
        VkImageLayout depth_target = VK_IMAGE_LAYOUT_UNDEFINED;
    };
    // Whether a program's buffers name bytes that one of them writes and another names too, as other
    // than the same range: a copy of each would not hold what the other writes.
    bool Aliased(const ProgramBacking& program) {
        const Device::Impl::State& state = impl_.state;
        std::vector<std::pair<Range, bool>> ranges;
        for (const ProgramBacking::Uniform& uniform : program.uniforms) {
            if (const auto& bound = state.uniforms.at(static_cast<std::uint32_t>(uniform.stage)).at(uniform.index)) {
                ranges.emplace_back(Range(bound->pool.get(), bound->offset, bound->size), false);
            }
        }
        for (const ProgramBacking::Stored& stored : program.storage) {
            const auto stage = static_cast<std::uint32_t>(stored.stage);
            if (stored.storage.uniform) {
                if (const auto& bound = state.uniforms.at(stage).at(stored.storage.index)) {
                    ranges.emplace_back(Range(bound->pool.get(), bound->offset, bound->size), stored.storage.written);
                }
            } else if (const auto& bound = state.storage.at(stage).at(stored.storage.index)) {
                ranges.emplace_back(Range(bound->pool.get(), bound->offset, bound->size), stored.storage.written);
            }
        }
        for (const auto& [written, writes] : ranges) {
            if (writes && std::ranges::any_of(ranges, [&](const auto& other) {
                    return other.first != written && Overlap(other.first, written);
                })) {
                return true;
            }
        }
        return false;
    }
    Status Prepare(ProgramBacking& program, bool graphics, Descriptors& out) {
        const Device::Impl::State& state = impl_.state;
        std::vector<VkDescriptorBufferInfo>& buffers = out.buffers;
        std::vector<VkWriteDescriptorSet>& writes = out.writes;
        buffers.reserve(program.uniforms.size() + program.constants.size() + program.storage.size());
        for (const ProgramBacking::Stored& stored : program.storage) {
            const auto stage = static_cast<std::uint32_t>(stored.stage);
            if (const auto& bound = state.storage.at(stage).at(stored.storage.index);
                bound && stored.storage.written && !stored.storage.uniform) {
                ForgetLocals({bound->pool.get(), bound->offset, bound->size});
            }
        }
        const auto write = [&](Pool& pool, std::uint64_t offset, std::uint64_t size, std::uint32_t binding,
                               VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                               bool written = false) -> Status {
            if (written) {
                ReadInPlace(pool, offset, size);
            }
            const bool localized =
                out.localized && (written || size >= kLeastLocal) && size <= Device::Impl::kLocalsSize;
            if (!localized && (written || size >= kLeastLocal)) {
                ++out.left;
                out.left_bytes += size;
            }
            Result<VkDescriptorBufferInfo> buffer = localized ? Localize(pool, offset, size, written, out.locals)
                                                    : written ? BufferInPlace(pool, offset, size)
                                                              : ReadBuffer(pool, offset, size);
            if (!buffer) {
                return std::unexpected(std::move(buffer).error());
            }
            buffers.push_back(*buffer);
            writes.push_back({.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                              .dstBinding = binding,
                              .descriptorCount = 1,
                              .descriptorType = type,
                              .pBufferInfo = &buffers.back()});
            return {};
        };
        for (const ProgramBacking::Uniform& uniform : program.uniforms) {
            const std::optional<BindUniformBuffer>& bound =
                state.uniforms.at(static_cast<std::uint32_t>(uniform.stage)).at(uniform.index);
            // None bound: zeros, as the console's GPU reads a constant buffer that is not enabled.
            // A game may declare one that it only reads on a path it does not take.
            if (!bound) {
                ++impl_.stats.uniforms_unbound;
            }
            if (Status written = bound ? write(*bound->pool, bound->offset, bound->size, uniform.binding)
                                       : write(ZeroBuffer(), 0, kZeroBufferSize, uniform.binding);
                !written) {
                return written;
            }
        }
        for (const StageConstants& constants : program.constants) {
            if (constants.offset % impl_.core->uniform_alignment != 0) {
                return Fail(Errc::kUnsupported, std::format("a program's constants at {:#x} of a pool, which the "
                                                            "device needs aligned to {:#x}",
                                                            constants.offset, impl_.core->uniform_alignment));
            }
            if (Status written = write(*constants.pool, constants.offset, constants.size, constants.binding);
                !written) {
                return written;
            }
        }
        // The storage buffers it reads and writes; what it writes goes back to the game's memory.
        for (const ProgramBacking::Stored& stored : program.storage) {
            std::optional<BindStorageBuffer> bound;
            if (stored.storage.uniform) {
                if (const std::optional<BindUniformBuffer>& uniform =
                        state.uniforms.at(static_cast<std::uint32_t>(stored.stage)).at(stored.storage.index);
                    uniform) {
                    if (uniform->offset % impl_.core->storage_alignment != 0) {
                        return Fail(Errc::kUnsupported,
                                    std::format("a uniform buffer read as a storage buffer at {:#x} of a pool, which "
                                                "the device needs aligned to {:#x}",
                                                uniform->offset, impl_.core->storage_alignment));
                    }
                    bound = BindStorageBuffer{.pool = uniform->pool, .offset = uniform->offset, .size = uniform->size};
                }
            } else {
                bound = state.storage.at(static_cast<std::uint32_t>(stored.stage)).at(stored.storage.index);
            }
            // None bound: zeros, as the console's driver leaves its entry with no address and no size,
            // which a game's shader may read on a path it does not take.
            if (Status written = bound ? write(*bound->pool, bound->offset, bound->size, stored.storage.binding,
                                               VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, stored.storage.written)
                                       : write(ZeroBuffer(), 0, kZeroBufferSize, stored.storage.binding,
                                               VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
                !written) {
                return written;
            }
            if (stored.storage.written && bound) {
                WritesBack({.pool = bound->pool, .offset = bound->offset, .size = bound->size});
                out.writes_storage = true;
            }
        }
        // What it samples of its depth target and does not write is sampled in place, in a layout
        // that only lets it be read.
        const DepthStencilUse written = graphics ? DepthStencilWrites() : DepthStencilUse{};
        if (graphics) {
            out.depth_target = DepthTargetLayout(written, SampledInPlace(program, written));
        }
        // The textures it samples: uploaded and made readable before rendering resumes.
        struct TargetCopied {
            const Texture* target = nullptr;
            std::shared_ptr<Texture> copy;
        };
        std::vector<TargetCopied> copies;
        std::vector<VkDescriptorImageInfo>& images = out.images;
        images.reserve(program.textures.size() + program.images.size());  // the writes point into it
        for (const ProgramBacking::Sampled& sampled : program.textures) {
            std::optional<BindTexture> bound;
            if (sampled.texture.image) {
                if (const std::optional<BindImage>& image =
                        state.images.at(static_cast<std::uint32_t>(sampled.stage)).at(sampled.texture.index);
                    image) {
                    bound = BindTexture{.texture = image->texture, .view = image->view};
                }
            } else {
                bound = state.textures.at(static_cast<std::uint32_t>(sampled.stage)).at(sampled.texture.index);
                if (!bound) {
                    Result<BindTexture> zero = sampled.texture.depth
                                                   ? ZeroDepth(sampled.texture.type)
                                                   : Result<BindTexture>(ZeroTexture(sampled.texture.type));
                    if (!zero) {
                        return std::unexpected(std::move(zero).error());
                    }
                    bound = *std::move(zero);
                }
            }
            if (!bound) {
                return Fail(Errc::kInvalidArgument,
                            std::format("a draw with no image at index {} of stage {}", sampled.texture.index,
                                        static_cast<int>(sampled.stage)));
            }
            if (bound->view.type != sampled.texture.type) {
                if (std::optional<ViewDesc> as = ViewAs(bound->view, sampled.texture.type, bound->texture->desc());
                    as) {
                    bound->view = *as;
                } else if (!sampled.texture.image && !sampled.texture.depth) {
                    // A texture the shader's type cannot see (a 2D texture of one layer sampled as a
                    // cube, a 3D one as 2D): zeros, as the console's GPU returns black for a
                    // descriptor of an incompatible type (yuzu's finding on hardware; a game binds a
                    // 2D texture to a cube's slot).
                    bound = ZeroTexture(sampled.texture.type);
                } else {
                    return Fail(
                        Errc::kInvalidArgument,
                        std::format("a draw sampling texture {} of stage {} as type {}, bound as type {}",
                                    sampled.texture.index, static_cast<int>(sampled.stage),
                                    static_cast<int>(sampled.texture.type), static_cast<int>(bound->view.type)));
                }
            }
            if (bound->texture->desc().samples != 1) {
                return Fail(Errc::kUnsupported, "multisampled textures are not sampled yet, only resolved");
            }
            // One of the draw's render targets: a copy of it as it is before the draw, made once for
            // the draw however many times it samples it; or the target itself, where it is the depth
            // target and the draw does not write what it samples.
            const auto is = [&](const std::shared_ptr<Texture>& target) { return target == bound->texture; };
            const bool in_place = graphics && is(state.depth_target) &&
                                  (SamplesStencil(sampled.texture, *bound) ? !written.stencil : !written.depth);
            if (in_place) {
                ++impl_.stats.targets_in_place;
            } else if (graphics && (std::ranges::any_of(state.targets, is) || is(state.depth_target))) {
                const auto copied = std::ranges::find(copies, bound->texture.get(), &TargetCopied::target);
                if (copied != copies.end()) {
                    bound->texture = copied->copy;
                } else {
                    Result<std::shared_ptr<Texture>> copy = CopyOfTarget(bound->texture);
                    if (!copy) {
                        return std::unexpected(std::move(copy).error());
                    }
                    copies.push_back({.target = bound->texture.get(), .copy = *copy});
                    bound->texture = *std::move(copy);
                }
            }
            // A depth texture is sampled through its depth; a shadow sample compares with it, with a
            // sampler that compares, and only that.
            const bool depth = bound->texture->desc().format == Format::kDepth24Stencil8;
            if (bound->view.stencil && !depth) {
                return Fail(Errc::kInvalidArgument, "sampling the stencil of a texture with none");
            }
            // The shader's sample decides whether it compares, whatever is bound: a game leaves a
            // texture and sampler bound for one draw while the next draw's shader samples that
            // handle the other way on a path it does not take then, and one shader can sample a
            // handle both ways (a binding for each). Vulkan needs a binding that suits the sample:
            // a comparison reads the depth of a depth-stencil texture, whatever the view's stencil
            // mode, with the sampler's comparison or LESS_OR_EQUAL; a plain sample drops the
            // sampler's comparison.
            if (sampled.texture.depth) {
                bound->view.stencil = false;
                if (!bound->sampler.compare) {
                    bound->sampler.compare = CompareOp::kLessOrEqual;
                }
            } else if (!sampled.texture.image) {
                bound->sampler.compare.reset();
            }
            // A stencil is sampled as the unsigned integers it is (the program's variant for it), the
            // nearest texel: integer formats are not filtered.
            if (bound->view.stencil != sampled.texture.integer) {
                return Fail(Errc::kInvalidArgument, std::format("texture {} of stage {} sampled as {}, bound as {}",
                                                                sampled.texture.index, static_cast<int>(sampled.stage),
                                                                sampled.texture.integer ? "integers" : "floats",
                                                                bound->view.stencil ? "a stencil" : "floats"));
            }
            if (sampled.texture.integer) {
                bound->sampler.min = Filter::kNearest;
                bound->sampler.mag = Filter::kNearest;
                if (bound->sampler.mip) {
                    bound->sampler.mip = Filter::kNearest;
                }
                bound->sampler.anisotropy = 1.0F;
            }
            if (sampled.texture.depth && !depth) {
                return Fail(Errc::kInvalidArgument, "a shadow sample of a texture with no depth");
            }
            Result<TextureBacking*> image = ImageOf(impl_.core, *bound->texture);
            if (!image) {
                return std::unexpected(std::move(image).error());
            }
            if (Status uploaded = Upload(*bound->texture, **image); !uploaded) {
                return uploaded;
            }
            const VkImageLayout layout = in_place ? out.depth_target : ShaderLayout(**image);
            out.general += layout == VK_IMAGE_LAYOUT_GENERAL ? 1 : 0;
            if (!in_place && (*image)->layout != layout) {  // the target gets its as rendering begins
                EndRendering(Restart::kLayout);
                Transition(**image, layout);
            }
            Result<VkImageView> view = ViewOf(*bound->texture, **image, bound->view);
            if (!view) {
                return std::unexpected(std::move(view).error());
            }
            Result<VkSampler> sampler = SamplerOf(bound->sampler);
            if (!sampler) {
                return std::unexpected(std::move(sampler).error());
            }
            images.push_back({.sampler = *sampler, .imageView = *view, .imageLayout = layout});
            writes.push_back({.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                              .dstBinding = sampled.texture.binding,
                              .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                              .pImageInfo = &images.back()});
        }
        // The images it stores to, in the GENERAL layout (as their textures are sampled too); a
        // texture stored to is the GPU's from here on, every level and layer of it.
        for (const ProgramBacking::Imaged& imaged : program.images) {
            const std::optional<BindImage>& bound =
                state.images.at(static_cast<std::uint32_t>(imaged.stage)).at(imaged.image.index);
            if (!bound) {
                return Fail(Errc::kInvalidArgument, std::format("no image at index {} of stage {}", imaged.image.index,
                                                                static_cast<int>(imaged.stage)));
            }
            if (bound->view.type != imaged.image.type) {
                return Fail(Errc::kInvalidArgument,
                            std::format("image {} of stage {} stored to as type {}, bound as type {}",
                                        imaged.image.index, static_cast<int>(imaged.stage),
                                        static_cast<int>(imaged.image.type), static_cast<int>(bound->view.type)));
            }
            const auto is = [&](const std::shared_ptr<Texture>& target) { return target == bound->texture; };
            if (graphics && std::ranges::any_of(state.targets, is)) {
                return Fail(Errc::kUnsupported, "a draw storing to a texture it draws into");
            }
            Result<TextureBacking*> image = ImageOf(impl_.core, *bound->texture);
            if (!image) {
                return std::unexpected(std::move(image).error());
            }
            if (!(*image)->storage) {
                return Fail(Errc::kUnsupported, std::format("an image in format {}, which the device does not store to",
                                                            static_cast<int>(bound->texture->desc().format)));
            }
            if (Status uploaded = Upload(*bound->texture, **image); !uploaded) {
                return uploaded;
            }
            if ((*image)->layout != VK_IMAGE_LAYOUT_GENERAL) {
                EndRendering(Restart::kLayout);
                Transition(**image, VK_IMAGE_LAYOUT_GENERAL);
            }
            ViewDesc identity = bound->view;  // storage images are not swizzled
            identity.swizzle = ViewDesc{}.swizzle;
            Result<VkImageView> view = ViewOf(*bound->texture, **image, identity);
            if (!view) {
                return std::unexpected(std::move(view).error());
            }
            images.push_back({.imageView = *view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL});
            writes.push_back({.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                              .dstBinding = imaged.image.binding,
                              .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                              .pImageInfo = &images.back()});
            if (imaged.image.written) {
                Written(**image);
                out.writes_storage = true;
            }
        }
        return {};
    }

    // The depth target's aspects the state's draws write: the depth where the test and its writes
    // are on, the stencil where a face's test is on, changes it and has bits to write.
    DepthStencilUse DepthStencilWrites() const {
        const Device::Impl::State& state = impl_.state;
        const auto changes = [](const StencilFace& face, std::uint32_t mask) {
            return (mask & 0xFF) != 0 && (face.fail != StencilOp::kKeep || face.depth_fail != StencilOp::kKeep ||
                                          face.pass != StencilOp::kKeep);
        };
        return {.depth = state.depth.test && state.depth.write,
                .stencil = state.stencil.test && (changes(state.stencil.front, state.stencil_write_mask[0]) ||
                                                  changes(state.stencil.back, state.stencil_write_mask[1]))};
    }
    // Whether a sample reads a depth-stencil texture's stencil: through a view of it, unless the
    // sample compares, which reads the depth whatever the view.
    static bool SamplesStencil(const StageTexture& texture, const BindTexture& bound) {
        return bound.view.stencil && !texture.depth;
    }
    // The depth target's aspects the program samples and the draw does not write.
    DepthStencilUse SampledInPlace(const ProgramBacking& program, DepthStencilUse written) const {
        DepthStencilUse out;
        const Device::Impl::State& state = impl_.state;
        if (!state.depth_target) {
            return out;
        }
        for (const ProgramBacking::Sampled& sampled : program.textures) {
            if (sampled.texture.image) {  // an image is never a depth-stencil texture
                continue;
            }
            const std::optional<BindTexture>& bound =
                state.textures.at(static_cast<std::uint32_t>(sampled.stage)).at(sampled.texture.index);
            if (!bound || bound->texture != state.depth_target) {
                continue;
            }
            if (SamplesStencil(sampled.texture, *bound)) {
                out.stencil = out.stencil || !written.stencil;
            } else {
                out.depth = out.depth || !written.depth;
            }
        }
        return out;
    }
    // The layout for a draw that writes and samples these aspects of its depth target: the one it is
    // in where that will do, so that rendering goes on; else every aspect writable where it samples
    // none, and where it samples one, only what it writes.
    VkImageLayout DepthTargetLayout(DepthStencilUse written, DepthStencilUse sampled) const {
        const std::shared_ptr<Texture>& target = impl_.state.depth_target;
        if (target && target->backing) {
            const VkImageLayout now = static_cast<const TextureBacking&>(*target->backing).layout;
            const std::optional<DepthStencilUse> writable = WritableIn(now);
            if (writable && writable->depth >= written.depth && writable->stencil >= written.stencil &&
                !(writable->depth && sampled.depth) && !(writable->stencil && sampled.stencil)) {
                return now;
            }
        }
        return sampled.depth || sampled.stencil ? TargetLayout(written)
                                                : TargetLayout({.depth = true, .stencil = true});
    }

    // A render target a draw samples, copied as it is before the draw for the draw to sample instead:
    // a game samples its target while drawing into it where each fragment reads the texel it writes
    // (after a barrier that makes the texture's earlier writes visible), or texels the draw does not
    // write, and either reads what the texture held before the draw. A copy for each target, made
    // again for each such draw, as each changes the targets it draws into; a depth target it does not
    // write is sampled in place instead (SampledInPlace).
    Result<std::shared_ptr<Texture>> CopyOfTarget(const std::shared_ptr<Texture>& target) {
        Device::Impl::TargetCopy& entry = impl_.target_copies[target.get()];
        if (entry.of.lock() != target || !entry.copy) {
            entry = {.of = target, .copy = std::make_shared<Texture>(target->desc())};
        }
        entry.last_use = pending_.number;
        Result<TextureBacking*> source = ImageOf(impl_.core, *target);
        if (!source) {
            return std::unexpected(std::move(source).error());
        }
        Result<TextureBacking*> destination = ImageOf(impl_.core, *entry.copy);
        if (!destination) {
            return std::unexpected(std::move(destination).error());
        }
        if (Status uploaded = Upload(*target, **source); !uploaded) {
            return std::unexpected(std::move(uploaded).error());
        }
        EndRendering(Restart::kTargetCopy);
        Mark({.kind = Pass::Kind::kTargetCopy});
        Transition(**source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Transition(**destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        Written(**destination);
        const TextureDesc& desc = target->desc();  // a render target: one level and one layer
        const VkImageSubresourceLayers layers{.aspectMask = (*source)->aspects, .layerCount = 1};
        const VkImageCopy region{
            .srcSubresource = layers, .dstSubresource = layers, .extent = {desc.width, desc.height, 1}};
        vk_.vkCmdCopyImage(commands_, (*source)->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (*destination)->image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        ++impl_.stats.target_copies;
        impl_.stats.depth_target_copies += desc.format == Format::kDepth24Stencil8 ? 1 : 0;
        impl_.stats.target_copy_bytes +=
            std::uint64_t{desc.width} * desc.height * std::max(TexelBytes(desc.format), 4U);
        pending_.textures.push_back(entry.copy);
        return entry.copy;
    }

    // A bound view seen as the type a shader samples it as: the console's GPU samples a texture as
    // its instruction says, whatever its descriptor's type (a game samples a 2D texture through a 2D
    // array instruction, which reads its one layer, and a cube's handle as 2D, which reads a face),
    // so the view is made again of that type over the layers it can have: one for 2D, the view's
    // own for a 2D array, 6 (or a multiple) from a texture that can be cubes for a cube (array). 3D
    // views and textures stay as they are.
    static std::optional<ViewDesc> ViewAs(ViewDesc view, ViewType type, const TextureDesc& desc) {
        if (view.type == ViewType::k3D || type == ViewType::k3D) {
            return std::nullopt;
        }
        const bool cubes = desc.layers % 6 == 0 && desc.width == desc.height;
        switch (type) {
            case ViewType::k2D:
                view.layers = 1;
                break;
            case ViewType::k2DArray:
                break;
            case ViewType::kCube:
                if (!cubes || view.layers < 6 || view.base_layer % 6 != 0) {
                    return std::nullopt;
                }
                view.layers = 6;
                break;
            case ViewType::kCubeArray:
                if (!cubes || view.layers % 6 != 0 || view.base_layer % 6 != 0) {
                    return std::nullopt;
                }
                break;
            case ViewType::k3D:
                return std::nullopt;
        }
        view.type = type;
        return view;
    }

    // The layout shaders use a texture in: GENERAL for one they may store to, so that it can be
    // sampled and stored to alike (even by one draw, a level each); a depth texture's read-only for
    // depth.
    static VkImageLayout ShaderLayout(const TextureBacking& image) {
        if ((image.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0) {
            return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        }
        return image.storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    // The program a draw or dispatch runs: the bound one, or that one translated again (a variant,
    // made the first time one needs it) where a vertex stage reads vertex attributes that are not all
    // floats (as integer formats reach a vertex shader only as integers, and a location the draw has
    // no attribute at reads (0, 0, 0, 1)), or a stage samples a depth-stencil texture's stencil (as
    // unsigned integers).
    Result<Program*> RunProgram(Program& bound) {
        const std::optional<TranslatedStage>& compute_stage = bound.compute();
        const std::optional<std::array<TranslatedStage, kGraphicsStages>>& graphics = bound.translated();
        std::span<const TranslatedStage> stages;
        if (compute_stage) {
            stages = std::span(&*compute_stage, 1);
        } else if (graphics) {
            stages = *graphics;
        } else if (impl_.state.color.alpha_test != CompareOp::kAlways) {
            return Fail(Errc::kUnsupported, "the alpha test in one of Biwa's own programs");
        } else {
            return &bound;
        }
        const bool compute = compute_stage.has_value();
        ProgramVariant variant;
        bool plain = true;
        if (!compute && impl_.state.color.alpha_test != CompareOp::kAlways) {
            variant.alpha_test = {.compare = impl_.state.color.alpha_test,
                                  .reference = std::bit_cast<std::uint32_t>(impl_.state.alpha_reference)};
            plain = false;
        }
        std::optional<std::uint32_t> missing;
        if (!compute) {
            for (const std::uint32_t location : stages[0].inputs) {
                if (location >= kVertexAttributes) {
                    continue;  // refused as the draw begins
                }
                const auto attribute =
                    std::ranges::find(impl_.state.vertex_attributes, location, &VertexAttribute::location);
                variant.inputs.at(location) = attribute != impl_.state.vertex_attributes.end()
                                                  ? InputKindOf(attribute->format)
                                                  : InputKind::kNone;
                if (variant.inputs.at(location) == InputKind::kNone && !missing) {
                    missing = location;
                }
                plain = plain && variant.inputs.at(location) == InputKind::kFloat;
            }
        }
        for (std::size_t i = 0; i < stages.size(); ++i) {
            const Stage stage = compute ? Stage::kCompute : (i == 0 ? Stage::kVertex : Stage::kFragment);
            std::vector<std::uint32_t>& integers = variant.integer_textures.at(i);
            for (const StageTexture& texture : stages[i].textures) {
                const std::optional<BindTexture>& bind =
                    impl_.state.textures.at(static_cast<std::uint32_t>(stage)).at(texture.index);
                if (!texture.image && !texture.depth && bind && bind->view.stencil) {
                    integers.push_back(texture.index);
                }
            }
            std::ranges::sort(integers);
            integers.erase(std::ranges::unique(integers).begin(), integers.end());
            plain = plain && integers.empty();
        }
        if (plain) {
            return &bound;
        }
        if (!bound.retranslate()) {
            if (missing) {
                return Fail(Errc::kInvalidArgument,
                            std::format("a draw whose vertex shader reads location {}, where no vertex attribute is",
                                        *missing));
            }
            const bool stencil =
                std::ranges::any_of(variant.integer_textures, [](const auto& indices) { return !indices.empty(); });
            if (stencil) {
                return Fail(Errc::kUnsupported, "a stencil sampled by a program that samples floats only");
            }
            return Fail(Errc::kUnsupported, variant.alpha_test
                                                ? "the alpha test for a program that is not translated again for it"
                                                : "integer vertex attributes for a vertex stage that reads floats");
        }
        Result<ProgramBacking*> backing = ProgramOf(impl_.core, bound);
        if (!backing) {
            return std::unexpected(std::move(backing).error());
        }
        std::map<ProgramVariant, std::shared_ptr<Program>>& variants = (*backing)->variants;
        if (const auto found = variants.find(variant); found != variants.end()) {
            return found->second.get();
        }
        Result<std::vector<std::vector<std::uint32_t>>> spirv = bound.retranslate()(variant);
        if (!spirv) {
            return std::unexpected(std::move(spirv).error());
        }
        if (spirv->size() != stages.size()) {
            return Fail(Errc::kInvalidArgument,
                        std::format("{} stages translated again for a program of {}", spirv->size(), stages.size()));
        }
        std::vector<TranslatedStage> again(stages.begin(), stages.end());
        for (std::size_t i = 0; i < again.size(); ++i) {
            again[i].spirv = std::move(spirv->at(i));
            for (StageTexture& texture : again[i].textures) {
                texture.integer = !texture.image && !texture.depth &&
                                  std::ranges::binary_search(variant.integer_textures.at(i), texture.index);
            }
        }
        if (compute) {
            return variants.emplace(variant, std::make_shared<Program>(std::move(again[0]))).first->second.get();
        }
        std::erase_if(again[0].inputs, [&](std::uint32_t location) {
            return location < kVertexAttributes && variant.inputs.at(location) == InputKind::kNone;
        });
        return variants.emplace(variant, std::make_shared<Program>(std::move(again[0]), std::move(again[1])))
            .first->second.get();
    }

    // Everything a draw needs but its vertices: the pipeline for the program, the targets and the
    // vertex input; the viewport and scissor; the descriptors and the vertex buffers.
    // Whether there is a draw to make: not where its pipeline is missing.
    Result<bool> BeginDraw(Primitive primitive) {
        const Device::Impl::State& state = impl_.state;
        if (!state.program) {
            return Fail(Errc::kInvalidArgument, "a draw with no program bound");
        }
        if (!state.viewport || !state.scissor) {
            return Fail(Errc::kInvalidArgument, "a draw before the viewport and the scissor were set");
        }
        Result<Program*> drawn = RunProgram(*state.program);
        if (!drawn) {
            return std::unexpected(std::move(drawn).error());
        }
        Result<ProgramBacking*> program = ProgramOf(impl_.core, **drawn);
        if (!program) {
            return std::unexpected(std::move(program).error());
        }
        Descriptors descriptors;
        if (Status prepared = Prepare(**program, true, descriptors); !prepared) {
            return std::unexpected(std::move(prepared).error());
        }
        if (descriptors.writes_storage && barrier_held_) {
            EndRendering(Restart::kBarrier);
        }
        std::vector<VkWriteDescriptorSet>& writes = descriptors.writes;
        PipelineKey key;
        std::vector<VkBuffer> vertex_buffers;
        std::vector<VkDeviceSize> vertex_offsets;
        for (const std::uint32_t location : (*program)->inputs) {
            const auto attribute = std::ranges::find(state.vertex_attributes, location, &VertexAttribute::location);
            if (attribute == state.vertex_attributes.end()) {
                return Fail(Errc::kInvalidArgument,
                            std::format("a draw whose vertex shader reads location {}, where no vertex attribute is",
                                        location));
            }
            key.vertex.attributes.push_back(*attribute);
            if (std::ranges::none_of(key.vertex.streams,
                                     [&](const auto& stream) { return stream.first == attribute->stream; })) {
                if (attribute->stream >= state.vertex_streams.size()) {
                    return Fail(Errc::kInvalidArgument, std::format("a draw reading vertex stream {} of {}",
                                                                    attribute->stream, state.vertex_streams.size()));
                }
                const std::optional<BindVertexBuffer>& bound = state.vertex_buffers.at(attribute->stream);
                if (!bound || bound->size == 0) {
                    return Fail(Errc::kInvalidArgument,
                                std::format("a draw with no vertex buffer for stream {}", attribute->stream));
                }
                ReadInPlace(*bound->pool, bound->offset, bound->size);
                Result<PoolBacking*> buffer = BufferOf(impl_.core, *bound->pool);
                if (!buffer) {
                    return std::unexpected(std::move(buffer).error());
                }
                key.vertex.streams.emplace_back(attribute->stream, state.vertex_streams.at(attribute->stream));
                vertex_buffers.push_back((*buffer)->buffer);
                vertex_offsets.push_back((*buffer)->base + bound->offset);
            }
        }
        if (Status begun = BeginRendering(descriptors.depth_target); !begun) {
            return std::unexpected(std::move(begun).error());
        }
        storage_written_ = storage_written_ || descriptors.writes_storage;
        key.formats.reserve(state.targets.size());
        for (std::size_t i = 0; i < state.targets.size(); ++i) {
            key.formats.push_back(VulkanFormat(state.targets[i]->desc().format));
            // A logic op takes blending's place.
            const bool blended = !state.color.logic_op && ((state.color.blended >> i) & 1) != 0;
            if (blended) {
                VkFormatProperties properties{};
                vkGetPhysicalDeviceFormatProperties(impl_.core->physical, key.formats.back(), &properties);
                if ((properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) == 0) {
                    return Fail(Errc::kUnsupported,
                                std::format("blending into a target of format {}, which the device does not blend",
                                            static_cast<int>(state.targets[i]->desc().format)));
                }
            }
            key.blends.push_back(blended ? std::optional(state.blends.at(i)) : std::nullopt);
            key.masks.push_back(state.channels.masks.at(i));
        }
        key.logic_op = state.color.logic_op;
        key.samples = samples_;
        if (samples_ != 1) {  // neither does anything to targets of one sample a texel
            key.sample_mask = state.sample_mask & ((1U << samples_) - 1);
            key.alpha_to_coverage = state.alpha_to_coverage;
        }
        if (state.depth_target) {
            key.depth_stencil = impl_.core->depth_stencil_format;
        }
        key.depth_clamp = state.depth_clamp;
        key.primitive = primitive;
        const PipelineStore::Future made = impl_.core->pipelines->Begin((*program)->shape, key);
        if (made.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            missing_.push_back(made);
            return false;
        }
        const Result<VkPipeline>& pipeline = made.get();
        if (!pipeline) {
            return std::unexpected(pipeline.error());
        }
        Drawn(NameOf(**program), descriptors.general);
        vk_.vkCmdBindPipeline(commands_, VK_PIPELINE_BIND_POINT_GRAPHICS, *pipeline);
        const VkViewport viewport{.x = static_cast<float>(state.viewport->x),
                                  .y = static_cast<float>(state.viewport->y),
                                  .width = static_cast<float>(state.viewport->width),
                                  .height = static_cast<float>(state.viewport->height),
                                  .minDepth = state.depth_range.min_depth,
                                  .maxDepth = state.depth_range.max_depth};
        vk_.vkCmdSetViewport(commands_, 0, 1, &viewport);
        const VkRect2D scissor{.offset = {state.scissor->x, state.scissor->y},
                               .extent = {static_cast<std::uint32_t>(state.scissor->width),
                                          static_cast<std::uint32_t>(state.scissor->height)}};
        vk_.vkCmdSetScissor(commands_, 0, 1, &scissor);
        vk_.vkCmdSetDepthTestEnable(commands_, state.depth.test ? VK_TRUE : VK_FALSE);
        vk_.vkCmdSetDepthWriteEnable(commands_, state.depth.test && state.depth.write ? VK_TRUE : VK_FALSE);
        vk_.vkCmdSetDepthCompareOp(commands_, static_cast<VkCompareOp>(state.depth.compare));
        vk_.vkCmdSetStencilTestEnable(commands_, state.stencil.test ? VK_TRUE : VK_FALSE);
        const bool writes_stencil = DepthStencilWrites().stencil;
        for (const auto& [face, which, index] :
             {std::tuple{VK_STENCIL_FACE_FRONT_BIT, &state.stencil.front, std::size_t{0}},
              std::tuple{VK_STENCIL_FACE_BACK_BIT, &state.stencil.back, std::size_t{1}}}) {
            // A draw that writes no stencil keeps it by its ops too, as a layout that only lets it be
            // read asks (a write mask of 0 would do the same).
            const auto op = [&](StencilOp wanted) {
                return writes_stencil ? static_cast<VkStencilOp>(wanted) : VK_STENCIL_OP_KEEP;
            };
            vk_.vkCmdSetStencilOp(commands_, face, op(which->fail), op(which->pass), op(which->depth_fail),
                                  static_cast<VkCompareOp>(which->compare));
            vk_.vkCmdSetStencilCompareMask(commands_, face, state.stencil_compare_mask.at(index));
            vk_.vkCmdSetStencilWriteMask(commands_, face, state.stencil_write_mask.at(index));
            vk_.vkCmdSetStencilReference(commands_, face, state.stencil_reference.at(index));
        }
        constexpr std::array<VkCullModeFlags, 4> kCull = {VK_CULL_MODE_NONE, VK_CULL_MODE_FRONT_BIT,
                                                          VK_CULL_MODE_BACK_BIT, VK_CULL_MODE_FRONT_AND_BACK};
        vk_.vkCmdSetCullMode(commands_, kCull.at(static_cast<std::size_t>(state.cull.cull)));
        const bool lines = primitive == Primitive::kLines || primitive == Primitive::kLineStrip;
        vk_.vkCmdSetDepthBiasEnable(commands_,
                                    (lines ? state.cull.offset_lines : state.cull.offset) ? VK_TRUE : VK_FALSE);
        vk_.vkCmdSetDepthBias(commands_, state.depth_bias.constant, state.depth_bias.clamp, state.depth_bias.slope);
        vk_.vkCmdSetBlendConstants(commands_, state.blend_color.data());
        // NVN's counter-clockwise, on the same rows, is clockwise in Vulkan's framebuffer coordinates.
        vk_.vkCmdSetFrontFace(
            commands_, state.cull.front_counter_clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
        if (!writes.empty()) {
            vk_.vkCmdPushDescriptorSetKHR(commands_, VK_PIPELINE_BIND_POINT_GRAPHICS, (*program)->layout, 0,
                                          static_cast<std::uint32_t>(writes.size()), writes.data());
        }
        // Bound to the end of their pools: lavapipe leaks an allocation for each draw from buffers
        // bound with sizes (vkCmdBindVertexBuffers2), which LeakSanitizer reports. A draw reading
        // past its vertex buffer reads the rest of the pool, as robust buffer access allows.
        for (std::size_t i = 0; i < vertex_buffers.size(); ++i) {
            vk_.vkCmdBindVertexBuffers(commands_, key.vertex.streams[i].first, 1, &vertex_buffers[i],
                                       &vertex_offsets[i]);
        }
        return true;
    }

    // A texture whose texels are still its storage's: uploaded, untiled level by level and layer by
    // layer through a staging buffer, unless its storage's bytes are what was uploaded last.
    // A depth-stencil texture's texels are the GPU's from the start: Biwa does not convert a game's.
    // What a shader samples where no texture is bound: zeros, as a texture of one zero texel seen as
    // the shader's type (the console's GPU reads the handle its driver leaves there, which a game's
    // shader may sample on a path it does not use).
    BindTexture ZeroTexture(ViewType type) {
        const bool volume = type == ViewType::k3D;
        std::shared_ptr<Texture>& zero = volume ? impl_.zero_volume : impl_.zero_layers;
        if (!zero) {
            constexpr std::uint32_t kLayers = 6;
            const BlockLinear layout{.layers = volume ? 1 : kLayers};
            zero = std::make_shared<Texture>(
                TextureDesc{.width = 1, .height = 1, .layers = layout.layers, .depth = volume ? 1U : 0U},
                TextureStorage{.pool = std::make_shared<Pool>(LayoutOf(layout).size), .layout = layout});
        }
        const bool cube = type == ViewType::kCube || type == ViewType::kCubeArray;
        return BindTexture{.texture = zero, .view = {.type = type, .layers = cube ? zero->desc().layers : 1}};
    }
    // The same for a shadow sample: a depth of zero to compare with, cleared where it is first needed.
    Result<BindTexture> ZeroDepth(ViewType type) {
        std::shared_ptr<Texture>& zero = impl_.zero_depth;
        if (!zero) {
            zero = std::make_shared<Texture>(
                TextureDesc{.width = 1, .height = 1, .format = Format::kDepth24Stencil8, .layers = 6});
        }
        Result<TextureBacking*> image = ImageOf(impl_.core, *zero);
        if (!image) {
            return std::unexpected(std::move(image).error());
        }
        if ((*image)->layout == VK_IMAGE_LAYOUT_UNDEFINED) {
            EndRendering(Restart::kTransfer);
            Mark({.kind = Pass::Kind::kCopy});
            Transition(**image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkClearDepthStencilValue value{};
            const VkImageSubresourceRange range{
                .aspectMask = (*image)->aspects, .levelCount = 1, .layerCount = zero->desc().layers};
            vk_.vkCmdClearDepthStencilImage(commands_, (*image)->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1,
                                            &range);
        }
        const bool cube = type == ViewType::kCube || type == ViewType::kCubeArray;
        return BindTexture{.texture = zero, .view = {.type = type, .layers = cube ? zero->desc().layers : 1}};
    }

    // A texture's storage is checked (hashed) once a submission, however many draws sample it: the
    // submission is recorded from what the game's memory holds as it submits. In a pool the game's
    // CPU does not reach it is not checked again once uploaded, unless something wrote to it (a
    // texture made again, or a pool, is another object, uploaded for itself).
    Status Upload(Texture& texture, TextureBacking& image) {
        const std::optional<TextureStorage>& stored = texture.storage();
        if (image.gpu_written || (image.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0 || checked_.contains(&image)) {
            return {};
        }
        if (!stored) {
            return {};
        }
        const TextureStorage& storage = *stored;
        checked_.insert(&image);
        if (const auto made = uploads_.made.find(&image); made != uploads_.made.end()) {
            CopyUp(image, made->second);
            return {};
        }
        if (image.uploaded && storage.pool && storage.pool->Constant(storage.offset, image.storage_size)) {
            impl_.stats.constant_bytes += image.storage_size;
            return {};
        }
        const TextureDesc& desc = texture.desc();
        const BlockLinear& tiled = storage.layout;
        if (tiled.width != desc.width || tiled.height != desc.height || tiled.levels != desc.levels ||
            tiled.layers != desc.layers || tiled.depth != std::max(desc.depth, 1U) ||
            (TexelBytes(desc.format) != 0 && tiled.bytes != TexelBytes(desc.format))) {
            return Fail(Errc::kInvalidArgument, "a texture whose storage is laid out for another texture");
        }
        if (storage.pitch != 0) {
            return UploadLinear(storage, image);
        }
        const auto layout = std::make_shared<const Layout>(LayoutOf(tiled));
        const std::span<const std::byte> pool = storage.pool ? storage.pool->storage() : std::span<const std::byte>{};
        if (storage.offset > pool.size() || layout->size > pool.size() - storage.offset) {
            return Fail(Errc::kInvalidArgument, std::format("a texture of {:#x} bytes at {:#x} of a pool of {:#x}",
                                                            layout->size, storage.offset, pool.size()));
        }
        const std::span<const std::byte> bytes = pool.subspan(storage.offset, layout->size);
        const std::optional<std::uint64_t> hash = Changed(bytes, image);
        if (!hash) {
            return {};
        }
        const std::uint32_t across = tiled.block;
        const std::uint32_t down = BlockDown(tiled);
        if (image.decoded && (desc.depth != 0 || tiled.bytes != kAstcBlockBytes ||
                              !std::ranges::contains(kAstcBlocks, std::pair{across, down}))) {
            return Fail(Errc::kUnsupported,
                        std::format("an ASTC texture of {} slices, blocks of {} x {} texels and {} bytes", desc.depth,
                                    across, down, tiled.bytes));
        }
        // ASTC blocks go up as they are where the device decodes them, else the workers' texels do.
        const auto blocks_size = [&] {
            std::uint64_t size = 0;
            for (const LevelLayout& level : std::span(layout->levels).first(tiled.levels)) {
                size += std::uint64_t{level.columns} * level.rows * kAstcBlockBytes * tiled.layers;
            }
            return size;
        };
        const bool on_device = image.decoded && DeviceDecodes(blocks_size());
        const bool by_workers = image.decoded && !on_device;
        // What a level's texels are in the buffer: its rows of blocks as they are, or rows of RGBA8
        // texels where the workers decode them.
        struct Rows {
            std::uint32_t width = 0;
            std::uint32_t height = 0;
            std::uint64_t bytes = 0;  // of one
            std::uint32_t count = 0;  // in each slice
        };
        const auto rows_of = [&](std::uint32_t level) {
            const LevelLayout& shape = layout->levels[level];
            Rows rows{.width = std::max(desc.width >> level, 1U), .height = std::max(desc.height >> level, 1U)};
            rows.bytes =
                by_workers ? std::uint64_t{rows.width} * kRgba8Bytes : std::uint64_t{shape.columns} * tiled.bytes;
            rows.count = by_workers ? rows.height : shape.rows;
            return rows;
        };
        std::uint64_t total = 0;
        for (std::uint32_t level = 0; level < tiled.levels; ++level) {
            const Rows rows = rows_of(level);
            total += rows.bytes * rows.count * layout->levels[level].slices * tiled.layers;
        }
        Result<Staged> staged = StagingFor(total);
        if (!staged) {
            return std::unexpected(std::move(staged).error());
        }
        // The texels as the workers decoded them before, or room to keep them as they do now.
        std::shared_ptr<const DecodedTextures::Texels> known;
        std::shared_ptr<DecodedTextures::Texels> kept;
        if (by_workers) {
            const DecodedTextures::Key key{.hash = *hash, .size = bytes.size(), .format = desc.format, .layout = tiled};
            known = impl_.decoded.Find(key);
            if (known == nullptr && impl_.decoded.Keeps(total)) {
                kept = std::make_shared<DecodedTextures::Texels>(total);
                uploads_.decoded.emplace_back(key, kept);
            }
            (known != nullptr ? impl_.stats.kept_bytes : impl_.stats.decoded_bytes) += total;
        }
        for (std::uint64_t from = 0; known != nullptr && from < total; from += kPieceBytes) {
            const std::uint64_t size = std::min(kPieceBytes, total - from);
            Add({.to = staged->bytes.subspan(from, size), .known = known, .at = from});
        }
        Uploads::Upload upload{.staged = *staged, .block = {across, down}, .hash = *hash};
        std::uint64_t at = 0;
        for (std::uint32_t layer = 0; layer < tiled.layers; ++layer) {
            for (std::uint32_t level = 0; level < tiled.levels; ++level) {
                const LevelLayout& shape = layout->levels[level];
                const Rows rows = rows_of(level);
                // Some rows of blocks at a time, for the workers to share a large level.
                const std::uint64_t block_row = rows.bytes * (by_workers ? down : 1);
                const auto most = static_cast<std::uint32_t>(std::max<std::uint64_t>(kPieceBytes / block_row, 1));
                for (std::uint32_t slice = 0; slice < shape.slices; ++slice) {
                    for (std::uint32_t row = 0; known == nullptr && row < shape.rows; row += most) {
                        const std::uint32_t taken = std::min(most, shape.rows - row);
                        Piece piece{.layout = layout,
                                    .tiled = tiled,
                                    .level = level,
                                    .layer = layer,
                                    .region = {.y = row, .z = slice, .width = shape.columns, .height = taken},
                                    .from = bytes,
                                    .red_and_blue_swapped = image.red_and_blue_swapped};
                        std::uint64_t size = block_row * taken;
                        if (by_workers) {
                            piece.width = rows.width;
                            piece.height = std::min(taken * down, rows.height - (row * down));
                            size = rows.bytes * piece.height;
                        }
                        piece.at = at + (rows.bytes * rows.count * slice) + (block_row * row);
                        piece.to = staged->bytes.subspan(piece.at, size);
                        piece.kept = kept;
                        Add(std::move(piece));
                    }
                }
                const VkImageSubresourceLayers place{.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                                     .mipLevel = level,
                                                     .baseArrayLayer = layer,
                                                     .layerCount = 1};
                if (on_device) {
                    upload.blocks.push_back({.level = place,
                                             .width = rows.width,
                                             .height = rows.height,
                                             .columns = shape.columns,
                                             .rows = shape.rows,
                                             .first = static_cast<std::uint32_t>(at / kAstcBlockBytes)});
                    impl_.stats.device_decoded_bytes += std::uint64_t{rows.width} * rows.height * kRgba8Bytes;
                } else {
                    upload.regions.push_back({.bufferOffset = staged->offset + at,
                                              .bufferRowLength = by_workers ? 0 : shape.columns * tiled.block,
                                              .bufferImageHeight = by_workers ? 0 : shape.rows * down,
                                              .imageSubresource = place,
                                              .imageExtent = {rows.width, rows.height, shape.slices}});
                }
                at += rows.bytes * rows.count * shape.slices;
            }
        }
        CopyUp(image, uploads_.made[&image] = std::move(upload));
        return {};
    }

    // Whether the device decodes an ASTC texture of so many bytes of blocks. The first one has its
    // decoder begun, and is decoded by the workers, as are those that come before it is there.
    bool DeviceDecodes(std::uint64_t size) {
        if (!impl_.astc_on_device || size > impl_.core->storage_range) {
            return false;
        }
        if (impl_.astc == nullptr) {
            impl_.astc = std::make_unique<AstcDecoder>(*impl_.core);
            return false;
        }
        if (!impl_.astc->Ready()) {
            return false;
        }
        if (impl_.astc_texels == nullptr) {
            Result<std::unique_ptr<PoolBacking>> made = MakeBuffer(impl_.core, Device::Impl::kAstcTexelsSize, true);
            if (!made) {  // no room for it: the workers go on
                impl_.astc_on_device = false;
                return false;
            }
            impl_.astc_texels = *std::move(made);
        }
        return true;
    }

    // Texels on their way to a texture: untiled, and decoded if the workers decode them (`width` not 0:
    // that many RGBA8 texels in each of `height` rows; yuzu's decoder, third_party/yuzu/UPSTREAM.md).
    static constexpr std::uint64_t kAstcBlockBytes = 16;
    static constexpr std::uint64_t kRgba8Bytes = 4;
    // ASTC's 2D block sizes, across x down.
    static constexpr auto kAstcBlocks = std::to_array<std::pair<std::uint32_t, std::uint32_t>>({{4, 4},
                                                                                                {5, 4},
                                                                                                {5, 5},
                                                                                                {6, 5},
                                                                                                {6, 6},
                                                                                                {8, 5},
                                                                                                {8, 6},
                                                                                                {8, 8},
                                                                                                {10, 5},
                                                                                                {10, 6},
                                                                                                {10, 8},
                                                                                                {10, 10},
                                                                                                {12, 10},
                                                                                                {12, 12}});
    static constexpr std::uint64_t kPieceBytes = std::uint64_t{256} * 1024;
    struct Piece {
        std::shared_ptr<const Layout> layout;
        BlockLinear tiled;
        std::uint32_t level = 0;
        std::uint32_t layer = 0;
        Region region;
        std::span<const std::byte> from;  // the texture's whole storage
        std::span<std::byte> to;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        bool red_and_blue_swapped = false;
        // Decoded before: `to` is copied from `at` of these instead. Or to be kept there.
        std::shared_ptr<const DecodedTextures::Texels> known;
        std::shared_ptr<DecodedTextures::Texels> kept;
        std::uint64_t at = 0;
    };
    static void Move(const Piece& piece) {
        if (piece.known != nullptr) {
            std::ranges::copy(piece.known->bytes().subspan(piece.at, piece.to.size()), piece.to.begin());
            return;
        }
        // Its storage holds the layout and `to` the region, so neither copy can fail.
        if (piece.width == 0) {
            static_cast<void>(
                Untile(piece.tiled, *piece.layout, piece.level, piece.layer, piece.region, piece.from, piece.to));
            if (piece.red_and_blue_swapped) {
                SwapRedAndBlue(piece.to);
            }
            return;
        }
        std::vector<std::byte> blocks(std::uint64_t{piece.region.width} * piece.region.height * kAstcBlockBytes);
        static_cast<void>(
            Untile(piece.tiled, *piece.layout, piece.level, piece.layer, piece.region, piece.from, blocks));
        // Decoded into the memory they are kept in, then copied: reading a staging buffer may be slow.
        const std::span<std::byte> texels =
            piece.kept != nullptr ? piece.kept->bytes().subspan(piece.at, piece.to.size()) : piece.to;
        Tegra::Texture::ASTC::Decompress(std::span(reinterpret_cast<const std::uint8_t*>(blocks.data()), blocks.size()),
                                         piece.width, piece.height, 1, piece.tiled.block, BlockDown(piece.tiled),
                                         std::span(reinterpret_cast<std::uint8_t*>(texels.data()), texels.size()));
        if (piece.kept != nullptr) {
            std::ranges::copy(texels, piece.to.begin());
        }
    }
    // Hands a piece to the workers, small ones together. The game's memory stays as it is until the
    // submission returns, before which they are done (MoveAll).
    void Add(Piece piece) {
        pieces_bytes_ += piece.to.size();
        pieces_.push_back(std::move(piece));
        if (pieces_bytes_ >= kPieceBytes) {
            HandOut();
        }
    }
    void HandOut() {
        if (!pieces_.empty()) {
            impl_.workers->Run([pieces = std::exchange(pieces_, {})] { std::ranges::for_each(pieces, Move); });
            pieces_bytes_ = 0;
        }
    }

    Result<Staged> StagingFor(std::uint64_t size) {
        constexpr std::uint64_t kSize = Device::Impl::kStagingSize;
        constexpr std::uint64_t kAlignment =
            256;  // a multiple of every format's block, and what devices copy best from
        const std::uint64_t at = (uploads_.used + kAlignment - 1) / kAlignment * kAlignment;
        const bool own = size > kSize;
        if (own || uploads_.staging == nullptr || at + size > kSize) {
            std::unique_ptr<PoolBacking> made;
            if (!own && !impl_.free_staging.empty()) {
                made = std::move(impl_.free_staging.back());
                impl_.free_staging.pop_back();
            } else {
                const Timed timed(impl_.core->live.make_ns);
                Result<std::unique_ptr<PoolBacking>> buffer = MakeBuffer(impl_.core, own ? size : kSize);
                if (!buffer) {
                    return std::unexpected(std::move(buffer).error());
                }
                made = *std::move(buffer);
            }
            PoolBacking* const buffer = made.get();
            buffer->reused = !own;
            pending_.staging.push_back(std::move(made));
            if (!own) {
                uploads_.staging = buffer;
                uploads_.used = size;
            }
            return Staged{.buffer = buffer->buffer, .bytes = std::span(buffer->mapped, size)};
        }
        uploads_.used = at + size;
        return Staged{
            .buffer = uploads_.staging->buffer, .offset = at, .bytes = std::span(uploads_.staging->mapped + at, size)};
    }
    // Copies a texture's texels from the staging buffer into it, decoded on the way if they are blocks
    // for the device to decode.
    void CopyUp(TextureBacking& image, const Uploads::Upload& upload) {
        EndRendering(Restart::kTransfer);
        Mark({.kind = Pass::Kind::kUpload});
        Transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if (upload.blocks.empty()) {
            vk_.vkCmdCopyBufferToImage(commands_, upload.staged.buffer, image.image,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       static_cast<std::uint32_t>(upload.regions.size()), upload.regions.data());
        } else {
            DecodeUp(image, upload);
        }
        ++impl_.stats.uploads;
        impl_.stats.upload_bytes += upload.staged.bytes.size();
        Remember(image);
        image.uploaded = upload.hash;
    }

    // Decodes blocks into the device's buffer for texels, and copies them from there into the texture:
    // so a texture is an image like any other, which shaders only sample. The textures of a
    // submission fill the buffer one after another; once it is full it is filled again from its start,
    // after the copies out of it, and so it is by the next submission. A level larger than what is left
    // of it goes in parts, some rows of blocks at a time.
    void DecodeUp(TextureBacking& image, const Uploads::Upload& upload) {
        constexpr std::uint64_t kSize = Device::Impl::kAstcTexelsSize;
        VkBuffer texels = impl_.astc_texels->buffer;
        impl_.astc->Bind(
            commands_,
            {.buffer = upload.staged.buffer, .offset = upload.staged.offset, .range = upload.staged.bytes.size()},
            {.buffer = texels, .range = kSize});
        std::vector<VkBufferImageCopy> decoded;
        const auto copy_out = [&] {
            if (decoded.empty()) {
                return;
            }
            MemoryBarrier({VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT},
                          {VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT});
            vk_.vkCmdCopyBufferToImage(commands_, texels, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       static_cast<std::uint32_t>(decoded.size()), decoded.data());
            decoded.clear();
        };
        for (const Uploads::Blocks& level : upload.blocks) {
            const std::uint32_t down = upload.block[1];
            const std::uint64_t row = level.width * kRgba8Bytes;
            for (std::uint32_t first = 0; first < level.rows;) {
                const std::uint64_t left = row * (level.height - (std::uint64_t{first} * down));
                if (astc_used_ + std::min(left, kSize) > kSize) {
                    copy_out();
                    MemoryBarrier({VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
                                   VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT},
                                  {VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT});
                    astc_used_ = 0;
                }
                const std::uint32_t taken =
                    left <= kSize ? level.rows - first : static_cast<std::uint32_t>(kSize / (row * down));
                const std::uint32_t height = std::min(taken * down, level.height - (first * down));
                impl_.astc->Decode(commands_, {.block = upload.block,
                                               .blocks = {level.columns, taken},
                                               .size = {level.width, height},
                                               .first_block = level.first + (first * level.columns),
                                               .first_texel = static_cast<std::uint32_t>(astc_used_ / kRgba8Bytes)});
                decoded.push_back({.bufferOffset = astc_used_,
                                   .imageSubresource = level.level,
                                   .imageOffset = {.y = static_cast<std::int32_t>(first * down)},
                                   .imageExtent = {level.width, height, 1}});
                astc_used_ += row * height;
                first += taken;
            }
        }
        copy_out();
    }

    // A linear texture (one level, one layer): its rows of blocks `pitch` bytes apart, copied as they
    // are, the copy reading rows of the pitch's texels.
    Status UploadLinear(const TextureStorage& storage, TextureBacking& image) {
        const BlockLinear& tiled = storage.layout;
        const std::uint32_t columns = (tiled.width + tiled.block - 1) / tiled.block;
        const std::uint32_t rows = (tiled.height + BlockDown(tiled) - 1) / BlockDown(tiled);
        if (tiled.levels != 1 || tiled.layers != 1 || tiled.depth != 1 || storage.pitch % tiled.bytes != 0 ||
            storage.pitch < std::uint64_t{columns} * tiled.bytes) {
            return Fail(
                Errc::kUnsupported,
                std::format("a linear texture of {} levels, {} layers and {} slices, {} x {} blocks of {} "
                            "bytes, {:#x} bytes from row to row",
                            tiled.levels, tiled.layers, tiled.depth, columns, rows, tiled.bytes, storage.pitch));
        }
        const std::uint64_t size = (std::uint64_t{storage.pitch} * (rows - 1)) + (std::uint64_t{columns} * tiled.bytes);
        const std::span<const std::byte> pool = storage.pool ? storage.pool->storage() : std::span<const std::byte>{};
        if (storage.offset > pool.size() || size > pool.size() - storage.offset) {
            return Fail(Errc::kInvalidArgument, std::format("a texture of {:#x} bytes at {:#x} of a pool of {:#x}",
                                                            size, storage.offset, pool.size()));
        }
        const std::span<const std::byte> bytes = pool.subspan(storage.offset, size);
        const std::optional<std::uint64_t> hash = Changed(bytes, image);
        if (!hash) {
            return {};
        }
        Result<Staged> staged = StagingFor(size);
        if (!staged) {
            return std::unexpected(std::move(staged).error());
        }
        std::ranges::copy(bytes, staged->bytes.begin());
        if (image.red_and_blue_swapped) {
            SwapRedAndBlue(staged->bytes);
        }
        const VkBufferImageCopy region{.bufferOffset = staged->offset,
                                       .bufferRowLength = storage.pitch / tiled.bytes * tiled.block,
                                       .bufferImageHeight = rows * BlockDown(tiled),
                                       .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
                                       .imageExtent = {tiled.width, tiled.height, 1}};
        CopyUp(image, uploads_.made[&image] = {
                          .staged = *staged, .regions = {region}, .block = {}, .blocks = {}, .hash = *hash});
        return {};
    }

    // The hash of a texture's storage (`bytes`), where it is not that of what was uploaded last.
    std::optional<std::uint64_t> Changed(std::span<const std::byte> bytes, TextureBacking& image) {
        const auto start = std::chrono::steady_clock::now();
        const std::uint64_t hash = XXH3_64bits(bytes.data(), bytes.size());
        impl_.stats.hash_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        impl_.stats.hashed_bytes += bytes.size();
        image.storage_size = bytes.size();
        if (image.uploaded == hash) {
            return std::nullopt;
        }
        impl_.stats.textures_changed += image.uploaded ? 1 : 0;
        return hash;
    }

    // What the submission writes to a pool, which reaches the game's memory once it is done.
    void WritesBack(WriteBack write) {
        write.pool->Written(write.offset, write.size);
        ForgetLocals({write.pool.get(), write.offset, write.size});
        pending_.write_backs.push_back(std::move(write));
    }

    // A 3D texture is seen only as 3D (no 2D_ARRAY_COMPATIBLE views of its slices yet), and only it.
    Result<VkImageView> ViewOf(const Texture& texture, TextureBacking& image, const ViewDesc& view) {
        if (const auto found = image.views.find(view); found != image.views.end()) {
            return found->second;
        }
        if ((view.type == ViewType::k3D) != (texture.desc().depth != 0)) {
            return Fail(Errc::kUnsupported, std::format("a texture of {} slices seen as type {}", texture.desc().depth,
                                                        static_cast<int>(view.type)));
        }
        const auto component = [](Swizzle swizzle) {
            switch (swizzle) {
                case Swizzle::kZero:
                    return VK_COMPONENT_SWIZZLE_ZERO;
                case Swizzle::kOne:
                    return VK_COMPONENT_SWIZZLE_ONE;
                case Swizzle::kR:
                    return VK_COMPONENT_SWIZZLE_R;
                case Swizzle::kG:
                    return VK_COMPONENT_SWIZZLE_G;
                case Swizzle::kB:
                    return VK_COMPONENT_SWIZZLE_B;
                case Swizzle::kA:
                    break;
            }
            return VK_COMPONENT_SWIZZLE_A;
        };
        const auto type = [&] {
            switch (view.type) {
                case ViewType::k2DArray:
                    return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                case ViewType::k3D:
                    return VK_IMAGE_VIEW_TYPE_3D;
                case ViewType::kCube:
                    return VK_IMAGE_VIEW_TYPE_CUBE;
                case ViewType::kCubeArray:
                    return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
                case ViewType::k2D:
                    break;
            }
            return VK_IMAGE_VIEW_TYPE_2D;
        }();
        // A depth-stencil texture's view sees one aspect, its depth or its stencil.
        const bool depth_stencil = (image.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
        const VkImageAspectFlags aspect = !depth_stencil ? VK_IMAGE_ASPECT_COLOR_BIT
                                          : view.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT
                                                         : VK_IMAGE_ASPECT_DEPTH_BIT;
        const VkImageViewCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = image.image,
            .viewType = type,
            .format = image.format,
            .components = {component(view.swizzle[0]), component(view.swizzle[1]), component(view.swizzle[2]),
                           component(view.swizzle[3])},
            .subresourceRange = {.aspectMask = aspect,
                                 .baseMipLevel = view.base_level,
                                 .levelCount = view.levels != 0 ? view.levels : VK_REMAINING_MIP_LEVELS,
                                 .baseArrayLayer = view.base_layer,
                                 .layerCount = view.layers}};
        VkImageView made = VK_NULL_HANDLE;
        if (const VkResult result = vk_.vkCreateImageView(impl_.core->device, &info, nullptr, &made);
            result != VK_SUCCESS) {
            return std::unexpected(VulkanError("vkCreateImageView", result));
        }
        image.views.emplace(view, made);
        ++impl_.core->live.views;
        return made;
    }

    Result<VkSampler> SamplerOf(const SamplerDesc& desc) {
        std::map<SamplerDesc, VkSampler>& samplers = impl_.core->samplers;
        if (const auto found = samplers.find(desc); found != samplers.end()) {
            return found->second;
        }
        const auto filter = [](Filter value) {
            return value == Filter::kNearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        };
        const auto wrap = [](Wrap value) {
            switch (value) {
                case Wrap::kMirroredRepeat:
                    return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
                case Wrap::kClampToEdge:
                    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                case Wrap::kClampToBorder:
                    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
                case Wrap::kMirrorClampToEdge:
                    return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
                case Wrap::kRepeat:
                    break;
            }
            return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        };
        if (!impl_.core->mirror_clamp && std::ranges::contains(desc.wrap, Wrap::kMirrorClampToEdge)) {
            return Fail(Errc::kUnsupported, "mirror-clamp-to-edge wrap, which the device does not sample with");
        }
        // The border colour matters only where a coordinate clamps to it; Vulkan's own three are
        // drawn so far.
        VkBorderColor border = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        if (std::ranges::contains(desc.wrap, Wrap::kClampToBorder)) {
            if (desc.border == std::array{0.0F, 0.0F, 0.0F, 1.0F}) {
                border = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
            } else if (desc.border == std::array{1.0F, 1.0F, 1.0F, 1.0F}) {
                border = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
            } else if (desc.border != std::array<float, 4>{}) {
                return Fail(Errc::kUnsupported, std::format("the border colour {}, {}, {}, {}", desc.border[0],
                                                            desc.border[1], desc.border[2], desc.border[3]));
            }
        }
        const float anisotropy = std::min(desc.anisotropy, impl_.core->max_anisotropy);
        const VkSamplerCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = filter(desc.mag),
            .minFilter = filter(desc.min),
            .mipmapMode = desc.mip == Filter::kLinear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = wrap(desc.wrap[0]),
            .addressModeV = wrap(desc.wrap[1]),
            .addressModeW = wrap(desc.wrap[2]),
            .mipLodBias = desc.lod_bias,
            .anisotropyEnable = anisotropy > 1.0F ? VK_TRUE : VK_FALSE,
            .maxAnisotropy = anisotropy,
            .compareEnable = desc.compare ? VK_TRUE : VK_FALSE,
            .compareOp = desc.compare ? static_cast<VkCompareOp>(*desc.compare) : VK_COMPARE_OP_NEVER,
            // Without a mip filter, only the base level: Vulkan's way is a LOD clamped to 0.25.
            .minLod = desc.mip ? desc.min_lod : 0.0F,
            .maxLod = desc.mip ? desc.max_lod : 0.25F,
            .borderColor = border};
        VkSampler made = VK_NULL_HANDLE;
        if (const VkResult result = vk_.vkCreateSampler(impl_.core->device, &info, nullptr, &made);
            result != VK_SUCCESS) {
            return std::unexpected(VulkanError("vkCreateSampler", result));
        }
        samplers.emplace(desc, made);
        return made;
    }

    static Status NoTargets() { return Fail(Errc::kInvalidArgument, "a clear or draw with no render targets"); }

    // Rendering to the targets, begun at the first clear or draw after they were set, and again where
    // one needs the depth target in another layout (DepthTargetLayout).
    Status BeginRendering(VkImageLayout depth_layout) {
        if (rendering_ && (!impl_.state.depth_target || depth_layout == depth_layout_)) {
            return {};
        }
        EndRendering(Restart::kDepthLayout);
        if (impl_.state.targets.empty() && !impl_.state.depth_target) {
            return NoTargets();
        }
        const TextureDesc& first =
            (impl_.state.targets.empty() ? impl_.state.depth_target : impl_.state.targets.front())->desc();
        const auto other = [&](const std::shared_ptr<Texture>& target) {
            return target && target->desc().samples != first.samples;
        };
        if (std::ranges::any_of(impl_.state.targets, other) || other(impl_.state.depth_target)) {
            return Fail(Errc::kUnsupported, "render targets of different samples a texel");
        }
        samples_ = first.samples;
        if (impl_.pass_ends != VK_NULL_HANDLE) {
            Pass::Key key{
                .kind = Pass::Kind::kRendering, .samples = first.samples, .depth = impl_.state.depth_target != nullptr};
            key.width = first.width;
            key.height = first.height;
            for (const std::shared_ptr<Texture>& target : impl_.state.targets) {
                key.colors.push_back(target->desc().format);
                key.stored = key.stored || target->desc().storage;
            }
            Mark(std::move(key));
        }
        Settle();
        std::vector<VkRenderingAttachmentInfo> attachments;
        extent_ = {std::numeric_limits<std::uint32_t>::max(), std::numeric_limits<std::uint32_t>::max()};
        for (const std::shared_ptr<Texture>& target : impl_.state.targets) {
            Result<TextureBacking*> image = ImageOf(impl_.core, *target);
            if (!image) {
                return std::unexpected(std::move(image).error());
            }
            if (target->desc().levels != 1 || target->desc().layers != 1 || target->desc().depth != 0) {
                return Fail(Errc::kUnsupported, "a render target of several levels, layers or slices");
            }
            if (!(*image)->color_target) {
                return Fail(Errc::kUnsupported,
                            std::format("a render target in format {}, which the device does not draw into",
                                        static_cast<int>(target->desc().format)));
            }
            Transition(**image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            Written(**image);
            attachments.push_back({.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                   .imageView = (*image)->view,
                                   .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                   .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                   .storeOp = VK_ATTACHMENT_STORE_OP_STORE});
            extent_.width = std::min(extent_.width, target->desc().width);
            extent_.height = std::min(extent_.height, target->desc().height);
        }
        VkRenderingAttachmentInfo depth_attachment{};
        VkRenderingAttachmentInfo stencil_attachment{};
        if (const std::shared_ptr<Texture>& target = impl_.state.depth_target; target) {
            Result<TextureBacking*> image = ImageOf(impl_.core, *target);
            if (!image) {
                return std::unexpected(std::move(image).error());
            }
            Transition(**image, depth_layout);
            depth_layout_ = depth_layout;
            Written(**image);
            // What is only read is not stored either: a store is a write.
            const DepthStencilUse writable = WritableIn(depth_layout).value_or(DepthStencilUse{});
            const auto store = [](bool on) { return on ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_NONE; };
            depth_attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                .imageView = (*image)->view,
                                .imageLayout = depth_layout,
                                .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                .storeOp = store(writable.depth)};
            stencil_attachment = depth_attachment;
            stencil_attachment.storeOp = store(writable.stencil);
            extent_.width = std::min(extent_.width, target->desc().width);
            extent_.height = std::min(extent_.height, target->desc().height);
        }
        const bool has_depth = depth_attachment.imageView != VK_NULL_HANDLE;
        const VkRenderingInfo info{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                                   .renderArea = {.offset = {0, 0}, .extent = extent_},
                                   .layerCount = 1,
                                   .colorAttachmentCount = static_cast<std::uint32_t>(attachments.size()),
                                   .pColorAttachments = attachments.data(),
                                   .pDepthAttachment = has_depth ? &depth_attachment : nullptr,
                                   .pStencilAttachment = has_depth ? &stencil_attachment : nullptr};
        vk_.vkCmdBeginRendering(commands_, &info);
        ++impl_.stats.renderings;
        rendering_ = true;
        if (impl_.state.targets == last_targets_ && impl_.state.depth_target == last_depth_target_) {
            ++impl_.stats.restarts.at(static_cast<std::size_t>(ended_by_));
        }
        last_targets_ = impl_.state.targets;
        last_depth_target_ = impl_.state.depth_target;
        return {};
    }

    // The passes (Device::TimePasses): one goes on until another kind of work begins, outside
    // rendering, and each rendering is one. It ends where all its commands are done, so the time a
    // barrier waits for the pass before is that one's.
    using Pass = Device::Pass;
    void Mark(Pass::Key key) {
        if (impl_.pass_ends == VK_NULL_HANDLE) {
            return;
        }
        std::vector<Pass>& passes = pending_.passes;
        if (!passes.empty() && ((key == passes.back().key && key.kind != Pass::Kind::kRendering) ||
                                passes.size() == Device::Impl::kMostPasses)) {
            return;
        }
        EndPass();
        passes.push_back({.key = std::move(key), .passes = 1});
        if (impl_.pass_statistics != VK_NULL_HANDLE) {
            vk_.vkCmdBeginQuery(commands_, impl_.pass_statistics, LastPass(), 0);
        }
    }
    [[nodiscard]] std::uint32_t LastPass() const {
        return pending_.first_pass + static_cast<std::uint32_t>(pending_.passes.size()) - 1;
    }
    void EndPass() {
        if (pending_.passes.empty()) {
            return;
        }
        if (impl_.pass_statistics != VK_NULL_HANDLE) {
            vk_.vkCmdEndQuery(commands_, impl_.pass_statistics, LastPass());
        }
        vk_.vkCmdWriteTimestamp2(commands_, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, impl_.pass_ends, LastPass());
    }
    // A program's name in Device::Pass: its hash's first bytes.
    static std::uint32_t NameOf(const ProgramBacking& program) {
        std::uint32_t name = 0;
        for (const std::byte byte : std::as_bytes(std::span(program.shape->hash)).first(sizeof name)) {
            name = (name << 8) | std::to_integer<std::uint32_t>(byte);
        }
        return name;
    }
    void Drawn(std::uint32_t program, std::uint64_t general = 0) {
        if (!pending_.passes.empty()) {
            Pass& pass = pending_.passes.back();
            if (pass.draws == 0) {
                pass.key.program = program;
            }
            ++pass.draws;
            ++pass.programs[program];
            pass.general += general;
        }
    }

    void EndRendering(Restart why) {
        if (rendering_) {
            vk_.vkCmdEndRendering(commands_);
            rendering_ = false;
            ended_by_ = why;
        }
        if (storage_written_) {
            StorageWritten();
        }
        for (const auto& [place, held] : held_) {
            Update(held.buffer, held.base + place.offset, held.data);
        }
        if (!held_.empty()) {  // the pools hold them now, and draws read them there
            held_.clear();
            std::erase_if(versions_, [](const auto& version) { return !std::get<0>(version.first)->update_only(); });
        }
        barrier_owed_ = barrier_owed_ || barrier_held_;
        barrier_held_ = false;
    }
    // What shaders wrote to storage buffers and images, made visible to every later read and write.
    void StorageWritten() {
        storage_written_ = false;
        barrier_owed_ = true;
    }
    // The barrier owed, recorded before the work that needs it: everything before is done, its writes
    // visible to everything after. Whatever asks for one (a game's barrier, a buffer's update or copy,
    // what shaders wrote) only owes it, outside rendering, so that several in a row make one.
    void Settle() {
        if (!barrier_owed_) {
            return;
        }
        barrier_owed_ = false;
        updated_.clear();
        MemoryBarrier(
            {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT},
            {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT});
    }

    void Remember(TextureBacking& image) {
        if (std::ranges::none_of(before_, [&](const Before& before) { return before.image == &image; })) {
            before_.push_back({.image = &image,
                               .layout = image.layout,
                               .gpu_written = image.gpu_written,
                               .uploaded = image.uploaded});
        }
    }
    // Its texels are the GPU's from here on.
    void Written(TextureBacking& image) {
        Remember(image);
        image.gpu_written = true;
    }

    // Puts the image in `layout` after its uses so far. An image already there that is written there
    // (transfers into it, rendering) gets the barrier all the same, so that writes are ordered after
    // the uses before them (a blit after a clear, rendering again into a target); stores in GENERAL
    // get theirs after the dispatch or the rendering (StorageWritten).
    void Transition(TextureBacking& image, VkImageLayout layout) {
        Settle();
        const std::optional<DepthStencilUse> writable = WritableIn(layout);
        const bool written = layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL ||
                             layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
                             (writable && (writable->depth || writable->stencil));
        if (image.layout == layout && !written) {
            return;
        }
        Remember(image);
        const Use before = UseOf(image.layout);
        const Use after = UseOf(layout);
        const VkImageMemoryBarrier2 barrier{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                            .srcStageMask = before.stage,
                                            .srcAccessMask = before.access,
                                            .dstStageMask = after.stage,
                                            .dstAccessMask = after.access,
                                            .oldLayout = image.layout,
                                            .newLayout = layout,
                                            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                            .image = image.image,
                                            .subresourceRange = {.aspectMask = image.aspects,
                                                                 .levelCount = VK_REMAINING_MIP_LEVELS,
                                                                 .layerCount = VK_REMAINING_ARRAY_LAYERS}};
        const VkDependencyInfo dependency{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier};
        vk_.vkCmdPipelineBarrier2(commands_, &dependency);
        ++impl_.stats.barriers;
        image.layout = layout;
    }

    void MemoryBarrier(Use before, Use after) {
        const VkMemoryBarrier2 barrier{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                       .srcStageMask = before.stage,
                                       .srcAccessMask = before.access,
                                       .dstStageMask = after.stage,
                                       .dstAccessMask = after.access};
        const VkDependencyInfo dependency{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
        vk_.vkCmdPipelineBarrier2(commands_, &dependency);
        ++impl_.stats.barriers;
    }

    Device::Impl& impl_;
    const VolkDeviceTable& vk_;
    VkCommandBuffer commands_;
    Pending& pending_;
    Uploads& uploads_;
    std::vector<PipelineStore::Future> missing_;
    std::uint64_t astc_used_ = Device::Impl::kAstcTexelsSize;  // of Impl::astc_texels, which others filled before
    bool rendering_ = false;
    // The last rendering: its targets, and what ended it.
    std::vector<std::shared_ptr<Texture>> last_targets_;
    std::shared_ptr<Texture> last_depth_target_;
    Restart ended_by_ = Restart::kTargets;
    bool storage_written_ = false;  // by draws in the rendering under way
    bool barrier_owed_ = false;     // before the next work (Settle)
    struct Updated {                // bytes of a buffer updated since the last barrier
        VkBuffer buffer = VK_NULL_HANDLE;
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
    };
    std::vector<Updated> updated_;
    HeldUpdates held_;           // of the rendering under way
    bool barrier_held_ = false;  // a barrier of the game's, for when it ends
    // Copies made for draws to read (ReadBuffer), by pool, offset and size, while they hold the
    // bytes there; and how much of the last of the submission's `versions` is taken.
    std::map<std::tuple<const Pool*, std::uint64_t, std::uint64_t>, VkDescriptorBufferInfo> versions_;
    std::uint64_t versions_used_ = 0;
    // The copies dispatches worked on (Localize), while they hold the bytes there; and how much of
    // the last of the submission's `locals` is taken.
    std::map<Range, VkDescriptorBufferInfo> locals_;
    std::uint64_t locals_used_ = 0;
    struct Overwritten {  // bytes of a pool of constants before this command buffer
        std::shared_ptr<Pool> pool;
        std::uint64_t offset = 0;
        std::vector<std::byte> before;
    };
    std::vector<Overwritten> overwritten_;
    VkExtent2D extent_{};
    std::uint32_t samples_ = 1;  // the targets', a texel, in the rendering under way
    // The depth target's layout in the rendering under way.
    VkImageLayout depth_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    struct Before {  // an image as it was before this command buffer
        TextureBacking* image = nullptr;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        bool gpu_written = false;
        std::optional<std::uint64_t> uploaded;
    };
    std::vector<Before> before_;
    std::vector<Piece> pieces_;  // not handed out yet
    std::uint64_t pieces_bytes_ = 0;
    std::set<const TextureBacking*> checked_;  // whose storage this submission has checked (Upload)
};

}  // namespace

TextureBacking::~TextureBacking() {
    if (memory_size != 0) {
        --core->live.textures;
        core->live.texture_bytes -= memory_size;
    }
    core->live.views -= views.size();
    for (const auto& [desc, shader_view] : views) {
        core->vk.vkDestroyImageView(core->device, shader_view, nullptr);
    }
    core->vk.vkDestroyImageView(core->device, view, nullptr);
    core->vk.vkDestroyImage(core->device, image, nullptr);
    core->Free(memory);
}

PoolBacking::~PoolBacking() {
    if (memory_size != 0) {
        --core->live.buffers;
        (imported ? core->live.imported_bytes : core->live.buffer_bytes) -= memory_size;
    }
    if (block == nullptr) {
        core->vk.vkDestroyBuffer(core->device, buffer, nullptr);
    }
    core->Free(memory);
    core->Free(host);
}

std::uint64_t Device::Impl::ToNanoseconds(std::uint64_t ticks) const {
    return static_cast<std::uint64_t>(static_cast<double>(ticks) * timestamp_period);
}

void Device::Impl::AddPasses(Pending& done, std::uint64_t start) {
    const auto count = static_cast<std::uint32_t>(done.passes.size());
    if (count == 0) {
        return;
    }
    std::vector<std::uint64_t> ends(count);
    // In the order of TimePasses' bits.
    struct Invocations {
        std::uint64_t vertices = 0;
        std::uint64_t fragments = 0;
        std::uint64_t compute = 0;
    };
    std::vector<Invocations> invocations(count);
    if (core->vk.vkGetQueryPoolResults(core->device, pass_ends, done.first_pass, count, count * sizeof(std::uint64_t),
                                       ends.data(), sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS ||
        (pass_statistics != VK_NULL_HANDLE &&
         core->vk.vkGetQueryPoolResults(core->device, pass_statistics, done.first_pass, count,
                                        count * sizeof(Invocations), invocations.data(), sizeof(Invocations),
                                        VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)) {
        return;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        Pass& pass = done.passes[i];
        if (pass.key.kind == Pass::Kind::kRendering && pass.draws > Pass::kFewDraws) {
            pass.key.program = 0;
        }
        const std::uint64_t end = std::max(ends[i], start);
        Pass& total = passes.try_emplace(pass.key, Pass{.key = pass.key}).first->second;
        total.ns += ToNanoseconds(end - start);
        start = end;
        total.passes += pass.passes;
        total.draws += pass.draws;
        total.general += pass.general;
        total.copied += pass.copied;
        total.workgroups += pass.workgroups;
        total.left += pass.left;
        total.left_bytes += pass.left_bytes;
        total.vertices += invocations[i].vertices;
        total.fragments += invocations[i].fragments;
        total.compute += invocations[i].compute;
        for (const auto& [program, draws] : pass.programs) {
            total.programs[program] += draws;
        }
    }
}

void Device::Impl::Retire(std::uint64_t completed) {
    const Timed timed(retire_ns);
    while (!pending.empty() && pending.front().number <= completed) {
        Pending& done = pending.front();
        for (const WriteBack& write : done.write_backs) {
            const auto& buffer = static_cast<const PoolBacking&>(*write.pool->backing);
            if (write.red_and_blue_swapped) {
                SwapRedAndBlue(std::span(buffer.mapped + write.offset, write.size));
            }
            // An imported pool's bytes are where the device wrote them.
            if (!buffer.imported) {
                std::memcpy(write.pool->storage().data() + write.offset, buffer.mapped + write.offset, write.size);
                stats.bytes_back += write.size;
            }
        }
        if (done.timestamps) {
            std::array<std::uint64_t, kTimestamps> ticks{};
            if (core->vk.vkGetQueryPoolResults(core->device, timestamps, *done.timestamps, done.presents ? 3 : 2,
                                               sizeof ticks, ticks.data(), sizeof(std::uint64_t),
                                               VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
                ticks[1] >= ticks[0]) {
                // One that begins while the one before still runs is counted from that one's end, and
                // one that presents from when it has the window's image, which it may wait for.
                const std::uint64_t start = std::min(std::max(ticks[0], last_tick), ticks[1]);
                const std::uint64_t ready = done.presents ? std::clamp(ticks[2], start, ticks[1]) : start;
                last_tick = ticks[1];
                stats.gpu_ns += ToNanoseconds(ticks[1] - ready);
                stats.image_wait_ns += ToNanoseconds(ready - start);
                AddPasses(done, ready);
            }
        }
        core->vk.vkFreeCommandBuffers(core->device, command_pool, 1, &done.commands);
        for (std::shared_ptr<Pool>& versions : done.versions) {
            if (versions->storage().size() == kVersionsSize) {
                free_versions.push_back(std::move(versions));
            }
        }
        std::ranges::move(done.locals, std::back_inserter(free_locals));
        for (std::unique_ptr<PoolBacking>& staging : done.staging) {
            if (staging->reused && free_staging.size() < kFreeStaging) {
                free_staging.push_back(std::move(staging));
            }
        }
        retired = done.number;
        pending.pop_front();
        const auto next = std::ranges::find_if(pending, &Pending::copies_back);
        first_to_copy = next == pending.end() ? kNoCopies : next->number;
    }
}

namespace {

// A presentation to the swapchain that a submission ends with: the texture blitted into an acquired
// image once the acquire is done (`acquired`), and `rendered` signalled for the presentation.
struct ToSwapchain {
    std::shared_ptr<Texture> texture;
    Rect shown;
    Device::Origin origin = Device::Origin::kUpperLeft;
    VkImage image = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkSemaphore rendered = VK_NULL_HANDLE;
};

// Device::Submit under the device's lock, ending with a presentation to the swapchain if any.
Result<std::uint64_t> SubmitLocked(Device::Impl& impl, std::span<const std::shared_ptr<const CommandList>> lists,
                                   const ToSwapchain* present) {
    const VolkDeviceTable& vk = impl.core->vk;
    VkDevice device = impl.core->device;

    // Submissions overlap: this one is recorded and submitted while those before run, up to
    // Device::Impl::kInFlight at once. What is done is retired first (its command buffer freed, its writes copied
    // back); then it waits only for the oldest beyond kInFlight and for the last that named a pool
    // copied into a buffer of the device's, whose bytes are about to be copied again.
    std::uint64_t completed = 0;
    if (const VkResult result = vk.vkGetSemaphoreCounterValue(device, impl.timeline, &completed);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkGetSemaphoreCounterValue", result));
    }
    impl.Retire(completed);
    std::set<const CommandList*> seen;
    std::set<Pool*> pools;
    CollectPools(impl.state, pools);
    for (const std::shared_ptr<const CommandList>& list : lists) {
        CollectPools(*list, seen, pools);
    }
    // A command naming no pool fails as it runs, and pools of constants have no buffers.
    std::erase_if(pools, [](const Pool* pool) { return pool == nullptr || pool->update_only(); });
    std::vector<PoolBacking*> buffers;
    buffers.reserve(pools.size());
    constexpr std::size_t kInFlight = Device::Impl::kInFlight;
    std::uint64_t wait_for =
        impl.pending.size() >= kInFlight ? impl.pending[impl.pending.size() - kInFlight].number : 0;
    for (Pool* const pool : pools) {
        Result<PoolBacking*> buffer = BufferOf(impl.core, *pool);
        if (!buffer) {
            return std::unexpected(std::move(buffer).error());
        }
        buffers.push_back(*buffer);
        if (!(*buffer)->imported) {
            wait_for = std::max(wait_for, (*buffer)->last_use);
        }
    }
    if (wait_for > impl.retired) {
        const VkSemaphoreWaitInfo wait{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                                       .semaphoreCount = 1,
                                       .pSemaphores = &impl.timeline,
                                       .pValues = &wait_for};
        const auto waiting = std::chrono::steady_clock::now();
        if (const VkResult result = vk.vkWaitSemaphores(device, &wait, std::numeric_limits<std::uint64_t>::max());
            result != VK_SUCCESS) {
            return std::unexpected(VulkanError("vkWaitSemaphores", result));
        }
        impl.stats.wait_ns += Nanoseconds(std::chrono::steady_clock::now() - waiting);
        impl.Retire(wait_for);
    }
    const auto copying = std::chrono::steady_clock::now();
    for (Pool* const pool : pools) {
        auto& buffer = static_cast<PoolBacking&>(*pool->backing);
        if (!buffer.imported) {
            std::memcpy(buffer.mapped, pool->storage().data(), pool->storage().size());
            impl.stats.pool_bytes_in += pool->storage().size();
        }
    }
    impl.stats.pool_copy_ns += Nanoseconds(std::chrono::steady_clock::now() - copying);

    Pending submission{
        .number = impl.submitted + 1, .presents = present != nullptr, .lists = {lists.begin(), lists.end()}};
    const Device::Impl::State before = impl.state;
    const Device::Stats counted = impl.stats;
    Uploads uploads;
    std::optional<Translator> translator;
    // Leaves things as they were before it was recorded, but for `uploads`.
    const auto undo = [&] {
        vk.vkFreeCommandBuffers(device, impl.command_pool, 1, &submission.commands);
        if (translator) {
            translator->Undo();
        }
        impl.state = before;
    };
    const auto drop = [&](Error error) -> Result<std::uint64_t> {
        impl.workers->Finish();  // they write to the submission's buffers
        undo();
        return std::unexpected(std::move(error));
    };
    // Copies of targets that are gone, or that no draw has sampled for a while, are let go.
    constexpr std::uint64_t kUnusedFor = 600;  // submissions: a game makes a few a frame
    std::erase_if(impl.target_copies, [&](const auto& entry) {
        return entry.second.of.expired() || entry.second.last_use + kUnusedFor < submission.number;
    });
    const auto recording = std::chrono::steady_clock::now();
    while (true) {
        const VkCommandBufferAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                   .commandPool = impl.command_pool,
                                                   .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                                   .commandBufferCount = 1};
        translator.reset();
        if (const VkResult result = vk.vkAllocateCommandBuffers(device, &allocate, &submission.commands);
            result != VK_SUCCESS) {
            return drop(VulkanError("vkAllocateCommandBuffers", result));
        }
        const VkCommandBufferBeginInfo begin{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                             .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        if (const VkResult result = vk.vkBeginCommandBuffer(submission.commands, &begin); result != VK_SUCCESS) {
            return drop(VulkanError("vkBeginCommandBuffer", result));
        }
        if (impl.timestamps != VK_NULL_HANDLE) {
            const auto slot = static_cast<std::uint32_t>(submission.number % Device::Impl::kTimestampSlots);
            submission.timestamps = slot * Device::Impl::kTimestamps;
            vk.vkCmdResetQueryPool(submission.commands, impl.timestamps, *submission.timestamps,
                                   Device::Impl::kTimestamps);
            vk.vkCmdWriteTimestamp2(submission.commands, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, impl.timestamps,
                                    *submission.timestamps);
            submission.first_pass = slot * Device::Impl::kMostPasses;
            for (VkQueryPool pool : {impl.pass_ends, impl.pass_statistics}) {
                if (pool != VK_NULL_HANDLE) {
                    vk.vkCmdResetQueryPool(submission.commands, pool, submission.first_pass, Device::Impl::kMostPasses);
                }
            }
        }
        translator.emplace(impl, submission.commands, submission, uploads);
        for (const std::shared_ptr<const CommandList>& list : lists) {
            if (Status done = translator->Run(*list, 0); !done) {
                return drop(std::move(done).error());
            }
        }
        if (present != nullptr) {
            if (Status blitted = translator->BlitToSwapchain(present->texture, present->shown, present->origin,
                                                             present->image, present->extent);
                !blitted) {
                return drop(std::move(blitted).error());
            }
            submission.textures.push_back(present->texture);
        }
        translator->Finish();
        if (translator->missing().empty()) {
            break;
        }
        // A scene a game has just loaded draws with tens of new pipelines, which the workers make
        // side by side.
        impl.core->pipelines->Await(translator->missing());
        undo();
        // Counted once, but the textures it looked at: what it uploads it does not look at again.
        const Device::Stats first = std::exchange(impl.stats, counted);
        impl.stats.hashed_bytes = first.hashed_bytes;
        impl.stats.hash_ns = first.hash_ns;
        impl.stats.textures_changed = first.textures_changed;
        impl.stats.device_decoded_bytes = first.device_decoded_bytes;
        impl.stats.decoded_bytes = first.decoded_bytes;
        impl.stats.kept_bytes = first.kept_bytes;
        submission.write_backs.clear();
        submission.textures.clear();
        submission.passes.clear();
    }
    if (submission.timestamps) {
        vk.vkCmdWriteTimestamp2(submission.commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, impl.timestamps,
                                *submission.timestamps + 1);
    }
    const auto recorded = std::chrono::steady_clock::now();
    impl.stats.record_ns += Nanoseconds(recorded - recording);
    impl.workers->Finish();
    impl.stats.upload_wait_ns += Nanoseconds(std::chrono::steady_clock::now() - recorded);
    if (impl.astc_texels != nullptr) {
        impl.decoded.Clear();  // the device decodes from now on, faster than they are worth their memory
    } else {
        for (auto& [key, texels] : uploads.decoded) {
            impl.decoded.Keep(key, std::move(texels));
        }
    }
    if (const VkResult result = vk.vkEndCommandBuffer(submission.commands); result != VK_SUCCESS) {
        return drop(VulkanError("vkEndCommandBuffer", result));
    }

    const VkCommandBufferSubmitInfo commands{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                             .commandBuffer = submission.commands};
    const std::array<VkSemaphoreSubmitInfo, 2> signal = {
        VkSemaphoreSubmitInfo{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                              .semaphore = impl.timeline,
                              .value = submission.number,
                              .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
        VkSemaphoreSubmitInfo{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                              .semaphore = present != nullptr ? present->rendered : VK_NULL_HANDLE,
                              .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    const VkSemaphoreSubmitInfo wait{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                     .semaphore = present != nullptr ? present->acquired : VK_NULL_HANDLE,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT};
    const VkSubmitInfo2 submit{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                               .waitSemaphoreInfoCount = present != nullptr ? 1U : 0U,
                               .pWaitSemaphoreInfos = &wait,
                               .commandBufferInfoCount = 1,
                               .pCommandBufferInfos = &commands,
                               .signalSemaphoreInfoCount = present != nullptr ? 2U : 1U,
                               .pSignalSemaphoreInfos = signal.data()};
    const auto submitting = std::chrono::steady_clock::now();
    if (const VkResult result = vk.vkQueueSubmit2(impl.core->queue, 1, &submit, VK_NULL_HANDLE); result != VK_SUCCESS) {
        return drop(VulkanError("vkQueueSubmit2", result));
    }
    impl.submit_ns += Nanoseconds(std::chrono::steady_clock::now() - submitting);
    submission.copies_back = std::ranges::any_of(submission.write_backs, [](const WriteBack& write) {
        return write.red_and_blue_swapped || !static_cast<const PoolBacking&>(*write.pool->backing).imported;
    });
    if (submission.copies_back && impl.first_to_copy == Device::Impl::kNoCopies) {
        impl.first_to_copy = submission.number;
    }
    impl.submitted = submission.number;
    for (PoolBacking* const buffer : buffers) {
        buffer->last_use = submission.number;
    }
    impl.pending.push_back(std::move(submission));
    return impl.submitted;
}

// Presents `texture` through the swapchain, under the device's lock: made again first where the
// window's size or the texture's encoding changed, or the surface said so; nothing while the
// window is minimized (the last submission's number then).
Result<std::uint64_t> PresentToSwapchain(Device::Impl& impl, const std::shared_ptr<Texture>& texture, const Rect& shown,
                                         Device::Origin origin) {
    if (!impl.swapchain) {
        return Fail(Errc::kInvalidArgument, "a presentation to a swapchain without a surface");
    }
    Device::Impl::Swapchain& chain = *impl.swapchain;
    const VolkDeviceTable& vk = impl.core->vk;
    const bool srgb = texture->desc().format == Format::kRgba8Srgb;
    const auto [width, height] = chain.size();
    for (int attempt = 0;; ++attempt) {
        if (chain.stale || chain.srgb != srgb || chain.made_for != std::pair{width, height}) {
            if (Status made = MakeSwapchain(impl, srgb); !made) {
                return std::unexpected(std::move(made).error());
            }
        }
        if (chain.handle == VK_NULL_HANDLE) {
            return impl.submitted;  // minimized
        }
        VkSemaphore acquired = chain.acquired[chain.next];
        std::uint32_t index = 0;
        const auto acquiring = std::chrono::steady_clock::now();
        const VkResult result =
            vk.vkAcquireNextImageKHR(impl.core->device, chain.handle, std::numeric_limits<std::uint64_t>::max(),
                                     acquired, VK_NULL_HANDLE, &index);
        impl.display_wait_ns += Nanoseconds(std::chrono::steady_clock::now() - acquiring);
        if (result == VK_ERROR_OUT_OF_DATE_KHR && attempt == 0) {
            chain.stale = true;
            continue;
        }
        if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
            return std::unexpected(VulkanError("vkAcquireNextImageKHR", result));
        }
        chain.next = (chain.next + 1) % chain.acquired.size();
        chain.stale = result == VK_SUBOPTIMAL_KHR;
        const ToSwapchain present{.texture = texture,
                                  .shown = shown,
                                  .origin = origin,
                                  .image = chain.images[index],
                                  .extent = chain.extent,
                                  .acquired = acquired,
                                  .rendered = chain.rendered[index]};
        Result<std::uint64_t> number = SubmitLocked(impl, {}, &present);
        if (!number) {
            return number;  // the acquire's semaphore stays signalled: the swapchain is made again
        }
        const VkPresentInfoKHR info{.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                                    .waitSemaphoreCount = 1,
                                    .pWaitSemaphores = &present.rendered,
                                    .swapchainCount = 1,
                                    .pSwapchains = &chain.handle,
                                    .pImageIndices = &index};
        const auto showing = std::chrono::steady_clock::now();
        const VkResult presented = vk.vkQueuePresentKHR(impl.core->queue, &info);
        impl.show_ns += Nanoseconds(std::chrono::steady_clock::now() - showing);
        if (presented == VK_ERROR_OUT_OF_DATE_KHR || presented == VK_SUBOPTIMAL_KHR) {
            chain.stale = true;
        } else if (presented != VK_SUCCESS) {
            return std::unexpected(VulkanError("vkQueuePresentKHR", presented));
        }
        return number;
    }
}

}  // namespace

void Device::ImportAhead(Pool& pool, std::span<std::byte> block) const {
    if (pool.backing || pool.update_only()) {
        return;
    }
    const std::span<std::byte> storage = pool.storage();
    const std::uint64_t base =
        std::bit_cast<std::uintptr_t>(storage.data()) - std::bit_cast<std::uintptr_t>(block.data());
    if (base > block.size() || storage.size() > block.size() - base) {
        return;
    }
    std::shared_ptr<const PoolBacking> imported;
    {
        const std::scoped_lock lock(impl_->blocks_mutex);
        const auto [at, made] = impl_->blocks.try_emplace(block.data());
        if (made) {
            at->second = Import(impl_->core, block);
        }
        imported = at->second;
    }
    if (imported == nullptr) {
        return;
    }
    auto backing = std::make_unique<PoolBacking>();
    backing->core = impl_->core;
    backing->buffer = imported->buffer;
    backing->mapped = storage.data();
    backing->imported = true;
    backing->base = base;
    backing->block = std::move(imported);
    pool.backing = std::move(backing);
}

Result<std::uint64_t> Device::Submit(std::span<const std::shared_ptr<const CommandList>> lists) {
    const std::scoped_lock lock(impl_->mutex);
    return SubmitLocked(*impl_, lists, nullptr);
}

Result<std::uint64_t> Device::Present(const std::shared_ptr<Texture>& texture, Origin origin,
                                      const std::optional<Rect>& crop) {
    const TextureDesc& desc = texture->desc();
    Rect shown{.width = desc.width, .height = desc.height};
    if (crop && crop->x < desc.width && crop->y < desc.height && crop->width != 0 && crop->height != 0) {
        shown = {.x = crop->x,
                 .y = crop->y,
                 .width = std::min(crop->width, desc.width - crop->x),
                 .height = std::min(crop->height, desc.height - crop->y)};
    }
    if (impl_->swapchain) {
        const std::scoped_lock lock(impl_->mutex);
        Result<std::uint64_t> number = PresentToSwapchain(*impl_, texture, shown, origin);
        if (number) {
            impl_->last_present = *number;
            ++impl_->presents;
        }
        return number;
    }
    const std::uint64_t size = std::uint64_t{shown.width} * shown.height * TexelBytes(desc.format);
    std::shared_ptr<Pool> frame;
    {
        const std::scoped_lock lock(impl_->mutex);
        frame =
            impl_->display && impl_->display->storage().size() == size ? impl_->display : std::make_shared<Pool>(size);
    }
    const std::array<std::shared_ptr<const CommandList>, 1> lists = {
        std::make_shared<const CommandList>(CommandList{.commands = {CopyTextureToBuffer{
                                                            .texture = texture,
                                                            .x = shown.x,
                                                            .y = shown.y,
                                                            .width = shown.width,
                                                            .height = shown.height,
                                                            .pool = frame,
                                                            .bottom_up = origin == Origin::kLowerLeft,
                                                        }}})};
    Result<std::uint64_t> number = Submit(lists);
    if (!number) {
        return number;
    }
    const std::scoped_lock lock(impl_->mutex);
    impl_->display = std::move(frame);
    impl_->display_width = shown.width;
    impl_->display_height = shown.height;
    impl_->last_present = *number;
    ++impl_->presents;
    return number;
}

Result<Device::Frame> Device::LastFrame() {
    std::shared_ptr<Pool> pool;
    Frame frame;
    std::uint64_t number = 0;
    {
        const std::scoped_lock lock(impl_->mutex);
        if (impl_->presents == 0) {
            return frame;
        }
        frame.presents = impl_->presents;
        if (impl_->swapchain) {
            return frame;  // shown, not kept
        }
        pool = impl_->display;
        frame.width = static_cast<std::uint32_t>(impl_->display_width);
        frame.height = static_cast<std::uint32_t>(impl_->display_height);
        frame.presents = impl_->presents;
        number = impl_->last_present;
    }
    if (Result<Wait> waited = WaitFor(number, std::numeric_limits<std::uint64_t>::max()); !waited) {
        return std::unexpected(std::move(waited).error());
    }
    frame.texels.assign(pool->storage().begin(), pool->storage().end());
    return frame;
}

Device::Stats Device::stats() const {
    const PipelineStore::Stats pipelines = impl_->core->pipelines->stats();
    const std::scoped_lock lock(impl_->mutex);
    Stats stats = impl_->stats;
    stats.submissions = impl_->submitted;
    stats.presents = impl_->presents;
    stats.pipelines_recorded = pipelines.recorded;
    stats.pipelines_ahead = pipelines.ahead;
    stats.pipelines_ahead_failed = pipelines.ahead_failed;
    stats.pipelines_at_draws = pipelines.at_draws;
    stats.pipelines_linked = pipelines.linked;
    stats.stages_ahead = pipelines.stages;
    stats.stages_ahead_ns = pipelines.stages_ns;
    stats.stages_left = pipelines.stages_left;
    stats.pipeline_compile_ns = pipelines.compile_ns;
    stats.pipeline_wait_ns = pipelines.wait_ns;
    const Core& core = *impl_->core;
    stats.textures = core.live.textures;
    stats.texture_bytes = core.live.texture_bytes;
    stats.texture_views = core.live.views;
    stats.buffers = core.live.buffers;
    stats.buffer_bytes = core.live.buffer_bytes;
    stats.imported_bytes = core.live.imported_bytes;
    stats.memory_allocations = core.live.allocations - core.live.frees;
    stats.most_memory_allocations = core.most_allocations;
    stats.held_target_copies = impl_->target_copies.size();
    for (const auto& [target, entry] : impl_->target_copies) {
        if (entry.copy && entry.copy->backing) {
            stats.held_target_copy_bytes += static_cast<const TextureBacking&>(*entry.copy->backing).memory_size;
        }
    }
    stats.decoded_held_bytes = impl_->decoded.bytes();
    if (core.memory_budget) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 properties{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,
                                                     .pNext = &budget};
        vkGetPhysicalDeviceMemoryProperties2(core.physical, &properties);
        for (std::uint32_t heap = 0; heap < properties.memoryProperties.memoryHeapCount; ++heap) {
            if ((properties.memoryProperties.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
                stats.device_memory_used += budget.heapUsage[heap];
                stats.device_memory_budget += budget.heapBudget[heap];
            }
        }
    }
    return stats;
}

Status Device::TimePasses() {
    const std::scoped_lock lock(impl_->mutex);
    if (impl_->timestamps == VK_NULL_HANDLE || impl_->pass_ends != VK_NULL_HANDLE) {
        return {};
    }
    const VkQueryPoolCreateInfo ends{.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                     .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                     .queryCount = Impl::kTimestampSlots * Impl::kMostPasses};
    if (const VkResult result =
            impl_->core->vk.vkCreateQueryPool(impl_->core->device, &ends, nullptr, &impl_->pass_ends);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateQueryPool", result));
    }
    if (!impl_->core->statistics) {
        return {};
    }
    const VkQueryPoolCreateInfo statistics{
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS,
        .queryCount = Impl::kTimestampSlots * Impl::kMostPasses,
        .pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
                              VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT |
                              VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT};
    if (const VkResult result =
            impl_->core->vk.vkCreateQueryPool(impl_->core->device, &statistics, nullptr, &impl_->pass_statistics);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateQueryPool", result));
    }
    return {};
}

std::vector<Device::Pass> Device::TakePasses() {
    std::map<Pass::Key, Pass> taken;
    {
        const std::scoped_lock lock(impl_->mutex);
        taken = std::exchange(impl_->passes, {});
    }
    std::vector<Pass> passes;
    passes.reserve(taken.size());
    for (auto& [key, pass] : taken) {
        passes.push_back(std::move(pass));
    }
    std::ranges::sort(passes, std::ranges::greater{}, &Pass::ns);
    return passes;
}

Device::HostTimes Device::host_times() const {
    const PipelineStore::Stats pipelines = impl_->core->pipelines->stats();
    const std::scoped_lock lock(impl_->mutex);
    return {.record_ns = impl_->stats.record_ns,
            .pipeline_wait_ns = pipelines.wait_ns,
            .make_ns = impl_->core->live.make_ns,
            .create_ns = impl_->core->live.create_ns,
            .bind_ns = impl_->core->live.bind_ns,
            .upload_wait_ns = impl_->stats.upload_wait_ns,
            .submit_ns = impl_->submit_ns,
            .retire_ns = impl_->retire_ns,
            .wait_ns = impl_->stats.wait_ns,
            .display_wait_ns = impl_->display_wait_ns,
            .show_ns = impl_->show_ns,
            .allocate_ns = impl_->core->live.allocate_ns,
            .allocations = impl_->core->live.allocations,
            .free_ns = impl_->core->live.free_ns,
            .frees = impl_->core->live.frees,
            .pipelines = pipelines.at_draws,
            .uploads = impl_->stats.uploads,
            .upload_bytes = impl_->stats.upload_bytes,
            .device_decoded_bytes = impl_->stats.device_decoded_bytes,
            .decoded_bytes = impl_->stats.decoded_bytes,
            .kept_bytes = impl_->stats.kept_bytes};
}

std::uint64_t Device::submitted() const { return impl_->submitted; }

Result<Device::Wait> Device::WaitFor(std::uint64_t number, std::uint64_t timeout_ns) {
    Impl& impl = *impl_;
    if (const std::uint64_t last = impl.submitted; number > last) {
        return Fail(Errc::kInvalidArgument, std::format("a wait for submission {}, past the last ({})", number, last));
    }
    if (number <= impl.retired) {
        return Wait::kAlreadyDone;
    }
    // Waiting without the lock: other threads submit and wait meanwhile.
    const VkSemaphoreWaitInfo wait{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                                   .semaphoreCount = 1,
                                   .pSemaphores = &impl.timeline,
                                   .pValues = &number};
    const VkResult result = impl.core->vk.vkWaitSemaphores(impl.core->device, &wait, timeout_ns);
    if (result == VK_TIMEOUT) {
        return Wait::kTimedOut;
    }
    if (result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkWaitSemaphores", result));
    }
    // Another submission may be recorded now, for milliseconds: it is waited for only if there is
    // something to copy back, and what is done is let go with the next.
    std::unique_lock lock(impl.mutex, std::defer_lock);
    if (impl.first_to_copy <= number) {
        lock.lock();
    } else if (!lock.try_lock()) {
        return Wait::kDone;
    }
    impl.Retire(number);
    return Wait::kDone;
}

}  // namespace biwa::gpu
