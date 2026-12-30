// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "astc.h"

#include <chrono>

#include "shaders.h"

namespace biwa::gpu {
namespace {

constexpr std::uint32_t kGroup = 8;  // the shader's workgroups: 8 x 8 blocks

}  // namespace

AstcDecoder::AstcDecoder(const Core& core)
    : core_(core), pipeline_(std::async(std::launch::async, [this] { return Make(); })) {}

AstcDecoder::~AstcDecoder() {
    core_.vk.vkDestroyPipeline(core_.device, pipeline_.get(), nullptr);
    core_.vk.vkDestroyPipelineLayout(core_.device, layout_, nullptr);
    core_.vk.vkDestroyDescriptorSetLayout(core_.device, set_layout_, nullptr);
}

VkPipeline AstcDecoder::Make() {
    const VolkDeviceTable& vk = core_.vk;
    std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
    for (std::uint32_t i = 0; i < bindings.size(); ++i) {
        bindings.at(i) = {.binding = i,
                          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                          .descriptorCount = 1,
                          .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    }
    const VkDescriptorSetLayoutCreateInfo set_info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                   .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                                   .bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                   .pBindings = bindings.data()};
    if (vk.vkCreateDescriptorSetLayout(core_.device, &set_info, nullptr, &set_layout_) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    const VkPushConstantRange constants{.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .size = sizeof(Rows)};
    const VkPipelineLayoutCreateInfo layout_info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                 .setLayoutCount = 1,
                                                 .pSetLayouts = &set_layout_,
                                                 .pushConstantRangeCount = 1,
                                                 .pPushConstantRanges = &constants};
    if (vk.vkCreatePipelineLayout(core_.device, &layout_info, nullptr, &layout_) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    const CompiledShader& shader = AstcDecoderShader();
    const VkShaderModuleCreateInfo module_info{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                               .codeSize = shader.spirv.size_bytes(),
                                               .pCode = shader.spirv.data()};
    VkShaderModule module = VK_NULL_HANDLE;
    if (vk.vkCreateShaderModule(core_.device, &module_info, nullptr, &module) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    const VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                           .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                     .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                     .module = module,
                                                     .pName = "main"},
                                           .layout = layout_};
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (vk.vkCreateComputePipelines(core_.device, core_.pipeline_cache, 1, &info, nullptr, &pipeline) != VK_SUCCESS) {
        pipeline = VK_NULL_HANDLE;
    }
    vk.vkDestroyShaderModule(core_.device, module, nullptr);
    return pipeline;
}

bool AstcDecoder::Ready() const {
    return pipeline_.wait_for(std::chrono::seconds(0)) == std::future_status::ready &&
           pipeline_.get() != VK_NULL_HANDLE;
}

void AstcDecoder::Bind(VkCommandBuffer commands, const VkDescriptorBufferInfo& blocks,
                       const VkDescriptorBufferInfo& texels) const {
    core_.vk.vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_.get());
    const auto write = [](std::uint32_t binding, const VkDescriptorBufferInfo& buffer) {
        return VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                    .dstBinding = binding,
                                    .descriptorCount = 1,
                                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                    .pBufferInfo = &buffer};
    };
    const std::array<VkWriteDescriptorSet, 2> writes = {write(0, blocks), write(1, texels)};
    core_.vk.vkCmdPushDescriptorSetKHR(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0,
                                       static_cast<std::uint32_t>(writes.size()), writes.data());
}

void AstcDecoder::Decode(VkCommandBuffer commands, const Rows& rows) const {
    core_.vk.vkCmdPushConstants(commands, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof rows, &rows);
    core_.vk.vkCmdDispatch(commands, (rows.blocks[0] + kGroup - 1) / kGroup, (rows.blocks[1] + kGroup - 1) / kGroup, 1);
}

}  // namespace biwa::gpu
