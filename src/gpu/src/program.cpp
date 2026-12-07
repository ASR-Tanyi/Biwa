// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Programs on the device: Biwa's own shaders as shader modules, a layout with push descriptors for
// the uniform buffers they read, and a graphics pipeline per set of colour target formats, with dynamic
// rendering and the viewport and scissor as dynamic state.

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "shaders.h"
#include "vulkan.h"

namespace biwa::gpu {
namespace {

#include "shaders.inc"

constexpr auto kShaders = std::to_array<BuiltinShader>({
    {.id = Shader::kCornerTriangle,
     .stage = Stage::kVertex,
     .source = kCornerTriangleSource,
     .sha256 = kCornerTriangleSha256,
     .spirv = kCornerTriangleSpirv},
    {.id = Shader::kUniformColor,
     .stage = Stage::kFragment,
     .source = kUniformColorSource,
     .sha256 = kUniformColorSha256,
     .spirv = kUniformColorSpirv,
     .reads_uniforms = true,
     .uniform_index = 0},
});

VkShaderStageFlags StageFlags(Stage stage) {
    return stage == Stage::kVertex ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
}

Result<VkShaderModule> MakeModule(const Core& core, const BuiltinShader& shader) {
    const VkShaderModuleCreateInfo info{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                        .codeSize = shader.spirv.size_bytes(),
                                        .pCode = shader.spirv.data()};
    VkShaderModule module = VK_NULL_HANDLE;
    if (const VkResult result = core.vk.vkCreateShaderModule(core.device, &info, nullptr, &module);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError(std::format("vkCreateShaderModule ({})", shader.source), result));
    }
    return module;
}

}  // namespace

std::span<const BuiltinShader> BuiltinShaders() { return kShaders; }

std::optional<Stage> StageOf(Shader shader) {
    const BuiltinShader* const found = FindShader(shader);
    return found != nullptr ? std::optional(found->stage) : std::nullopt;
}

const BuiltinShader* FindShader(Shader id) {
    const auto found = std::ranges::find(kShaders, id, &BuiltinShader::id);
    return found != kShaders.end() ? &*found : nullptr;
}

ProgramBacking::~ProgramBacking() {
    const VolkDeviceTable& vk = core->vk;
    for (const auto& [targets, pipeline] : pipelines) {
        vk.vkDestroyPipeline(core->device, pipeline, nullptr);
    }
    vk.vkDestroyPipelineLayout(core->device, layout, nullptr);
    vk.vkDestroyDescriptorSetLayout(core->device, set_layout, nullptr);
    vk.vkDestroyShaderModule(core->device, fragment, nullptr);
    vk.vkDestroyShaderModule(core->device, vertex, nullptr);
}

Result<ProgramBacking*> ProgramOf(const std::shared_ptr<Core>& core, Program& program) {
    if (program.backing) {
        auto* backing = dynamic_cast<ProgramBacking*>(program.backing.get());
        if (backing == nullptr || backing->core != core) {
            return Fail(Errc::kInternal, "a program with modules of another device");
        }
        return backing;
    }
    const BuiltinShader* const vertex = FindShader(program.vertex());
    const BuiltinShader* const fragment = FindShader(program.fragment());
    if (vertex == nullptr || vertex->stage != Stage::kVertex || fragment == nullptr ||
        fragment->stage != Stage::kFragment) {
        return Fail(Errc::kInvalidArgument,
                    std::format("a program of shaders {} and {}, not a vertex and a fragment one",
                                static_cast<int>(program.vertex()), static_cast<int>(program.fragment())));
    }
    auto backing = std::make_unique<ProgramBacking>();
    backing->core = core;
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (const BuiltinShader* shader : {vertex, fragment}) {
        if (!shader->reads_uniforms) {
            continue;
        }
        if (!backing->uniforms.empty()) {
            return Fail(Errc::kInvalidArgument, "a program whose two shaders read uniform buffers at one binding");
        }
        backing->uniforms.push_back({.stage = shader->stage, .index = shader->uniform_index, .binding = 0});
        bindings.push_back({.binding = 0,
                            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                            .descriptorCount = 1,
                            .stageFlags = StageFlags(shader->stage)});
    }

    const VolkDeviceTable& vk = core->vk;
    Result<VkShaderModule> vertex_module = MakeModule(*core, *vertex);
    if (!vertex_module) {
        return std::unexpected(std::move(vertex_module).error());
    }
    backing->vertex = *vertex_module;
    Result<VkShaderModule> fragment_module = MakeModule(*core, *fragment);
    if (!fragment_module) {
        return std::unexpected(std::move(fragment_module).error());
    }
    backing->fragment = *fragment_module;
    const VkDescriptorSetLayoutCreateInfo set_info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                   .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                                   .bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                   .pBindings = bindings.data()};
    if (const VkResult result = vk.vkCreateDescriptorSetLayout(core->device, &set_info, nullptr, &backing->set_layout);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateDescriptorSetLayout", result));
    }
    const VkPipelineLayoutCreateInfo layout_info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                 .setLayoutCount = 1,
                                                 .pSetLayouts = &backing->set_layout};
    if (const VkResult result = vk.vkCreatePipelineLayout(core->device, &layout_info, nullptr, &backing->layout);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreatePipelineLayout", result));
    }
    ProgramBacking* const made = backing.get();
    program.backing = std::move(backing);
    return made;
}

VkFormat VulkanFormat(Format format) {
    switch (format) {
        case Format::kRgba8Srgb:
            return VK_FORMAT_R8G8B8A8_SRGB;
        case Format::kR11G11B10Float:
            return VK_FORMAT_B10G11R11_UFLOAT_PACK32;  // Vulkan names the bits from the top
        case Format::kDepth24Stencil8:
            return VK_FORMAT_D24_UNORM_S8_UINT;
        case Format::kBc1RgbaSrgb:
            return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        case Format::kBc4Unorm:
            return VK_FORMAT_BC4_UNORM_BLOCK;
        case Format::kBc5Snorm:
            return VK_FORMAT_BC5_SNORM_BLOCK;
        case Format::kR8Unorm:
            return VK_FORMAT_R8_UNORM;
        case Format::kRgba8Unorm:
            break;
    }
    return VK_FORMAT_R8G8B8A8_UNORM;
}

Result<VkPipeline> PipelineFor(ProgramBacking& program, const std::vector<VkFormat>& formats) {
    if (const auto found = program.pipelines.find(formats); found != program.pipelines.end()) {
        return found->second;
    }
    const auto targets = static_cast<std::uint32_t>(formats.size());
    const std::array<VkPipelineShaderStageCreateInfo, 2> stages = {{
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = program.vertex,
         .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = program.fragment,
         .pName = "main"},
    }};
    const VkPipelineVertexInputStateCreateInfo vertex_input{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo assembly{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkPipelineViewportStateCreateInfo viewport{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    const VkPipelineRasterizationStateCreateInfo rasterization{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0F};
    const VkPipelineMultisampleStateCreateInfo multisample{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const std::vector<VkPipelineColorBlendAttachmentState> blend_attachments(
        targets, {.blendEnable = VK_FALSE,
                  .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                                    VK_COLOR_COMPONENT_A_BIT});
    const VkPipelineColorBlendStateCreateInfo blend{.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                    .attachmentCount = targets,
                                                    .pAttachments = blend_attachments.data()};
    constexpr std::array<VkDynamicState, 2> kDynamic = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                   .dynamicStateCount = static_cast<std::uint32_t>(kDynamic.size()),
                                                   .pDynamicStates = kDynamic.data()};
    const VkPipelineRenderingCreateInfo rendering{.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                                  .colorAttachmentCount = targets,
                                                  .pColorAttachmentFormats = formats.data()};
    const VkGraphicsPipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                            .pNext = &rendering,
                                            .stageCount = static_cast<std::uint32_t>(stages.size()),
                                            .pStages = stages.data(),
                                            .pVertexInputState = &vertex_input,
                                            .pInputAssemblyState = &assembly,
                                            .pViewportState = &viewport,
                                            .pRasterizationState = &rasterization,
                                            .pMultisampleState = &multisample,
                                            .pColorBlendState = &blend,
                                            .pDynamicState = &dynamic,
                                            .layout = program.layout};
    VkPipeline pipeline = VK_NULL_HANDLE;
    const Core& core = *program.core;
    if (const VkResult result =
            core.vk.vkCreateGraphicsPipelines(core.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateGraphicsPipelines", result));
    }
    program.pipelines.emplace(formats, pipeline);
    return pipeline;
}

}  // namespace biwa::gpu
