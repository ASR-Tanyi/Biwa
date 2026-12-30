// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Programs on the device: their shaders (Biwa's own, or translated) as a shape the pipeline store
// keeps (pipelines.h): shader modules and a layout with push descriptors for what they read, and a
// graphics pipeline per set of colour target formats, vertex input and the rest of a PipelineKey,
// with dynamic rendering and the viewport, scissor, depth and stencil state as dynamic state.

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "pipelines.h"
#include "shaders.h"
#include "vulkan.h"

namespace biwa::gpu {
namespace {

#include "shaders.inc"

constexpr auto kShaders = std::to_array<BuiltinShader>({
    {{.source = kCornerTriangleSource, .sha256 = kCornerTriangleSha256, .spirv = kCornerTriangleSpirv},
     Shader::kCornerTriangle,
     Stage::kVertex},
    {{.source = kUniformColorSource, .sha256 = kUniformColorSha256, .spirv = kUniformColorSpirv},
     Shader::kUniformColor,
     Stage::kFragment,
     true,
     0},
});
constexpr CompiledShader kAstcDecoder{
    .source = kAstcDecoderSource, .sha256 = kAstcDecoderSha256, .spirv = kAstcDecoderSpirv};

VkShaderStageFlags StageFlags(Stage stage) {
    switch (stage) {
        case Stage::kFragment:
            return VK_SHADER_STAGE_FRAGMENT_BIT;
        case Stage::kCompute:
            return VK_SHADER_STAGE_COMPUTE_BIT;
        case Stage::kVertex:
            break;
    }
    return VK_SHADER_STAGE_VERTEX_BIT;
}

// One stage of a program, Biwa's own or translated, as the device makes it.
struct StageSource {
    Stage stage = Stage::kVertex;
    std::span<const std::uint32_t> spirv;
    std::string_view name;
    std::vector<ProgramBacking::Uniform> uniforms;
    std::vector<StageConstants> constants;
    std::vector<StageStorage> storage;
    std::vector<StageTexture> textures;
    std::vector<StageImage> images;
    std::span<const std::uint32_t> inputs;
};

// A translated stage, checked.
Result<StageSource> SourceOf(const TranslatedStage& stage, Stage which) {
    StageSource source;
    source.stage = which;
    source.spirv = stage.spirv;
    source.name = which == Stage::kVertex     ? "translated vertex shader"
                  : which == Stage::kFragment ? "translated fragment shader"
                                              : "translated compute shader";
    for (const StageUniform& uniform : stage.uniforms) {
        if (uniform.index >= kUniformBuffersPerStage) {
            return Fail(Errc::kInvalidArgument, std::format("a {} reading uniform buffer {} of {}", source.name,
                                                            uniform.index, kUniformBuffersPerStage));
        }
        source.uniforms.push_back({.stage = which, .index = uniform.index, .binding = uniform.binding});
    }
    for (const StageConstants& constants : stage.constants) {
        const std::uint64_t pool_size = constants.pool ? constants.pool->storage().size() : 0;
        if (constants.offset > pool_size || constants.size > pool_size - constants.offset) {
            return Fail(Errc::kInvalidArgument, std::format("a {}'s constants: {:#x} bytes at {:#x} of a pool of {:#x}",
                                                            source.name, constants.size, constants.offset, pool_size));
        }
    }
    source.constants = stage.constants;
    for (const StageStorage& storage : stage.storage) {
        if (storage.uniform && storage.written) {
            return Fail(Errc::kInvalidArgument,
                        std::format("a {} writing uniform buffer {}", source.name, storage.index));
        }
        if (storage.index >= (storage.uniform ? kUniformBuffersPerStage : kStorageBuffersPerStage)) {
            return Fail(Errc::kInvalidArgument, std::format("a {} reading storage buffer {} of {}", source.name,
                                                            storage.index, kStorageBuffersPerStage));
        }
    }
    source.storage = stage.storage;
    for (const StageTexture& texture : stage.textures) {
        if (texture.index >= (texture.image ? kImagesPerStage : kTexturesPerStage)) {
            return Fail(Errc::kInvalidArgument,
                        std::format("a {} sampling texture {} of {}", source.name, texture.index, kTexturesPerStage));
        }
    }
    source.textures = stage.textures;
    for (const StageImage& image : stage.images) {
        if (image.index >= kImagesPerStage) {
            return Fail(Errc::kInvalidArgument,
                        std::format("a {} storing to image {} of {}", source.name, image.index, kImagesPerStage));
        }
    }
    source.images = stage.images;
    source.inputs = stage.inputs;
    return source;
}

Result<std::vector<StageSource>> SourcesOf(const Program& program) {
    std::vector<StageSource> sources;
    if (const auto& compute = program.compute(); compute) {
        Result<StageSource> source = SourceOf(*compute, Stage::kCompute);
        if (!source) {
            return std::unexpected(std::move(source).error());
        }
        sources.push_back(std::move(*source));
        return sources;
    }
    if (const auto& translated = program.translated(); translated) {
        for (std::uint32_t i = 0; i < kGraphicsStages; ++i) {
            Result<StageSource> source = SourceOf(translated->at(i), static_cast<Stage>(i));
            if (!source) {
                return std::unexpected(std::move(source).error());
            }
            sources.push_back(std::move(*source));
        }
        return sources;
    }
    const BuiltinShader* const vertex = program.vertex() ? FindShader(*program.vertex()) : nullptr;
    const BuiltinShader* const fragment = program.fragment() ? FindShader(*program.fragment()) : nullptr;
    if (vertex == nullptr || vertex->stage != Stage::kVertex || fragment == nullptr ||
        fragment->stage != Stage::kFragment) {
        const auto number = [](std::optional<Shader> shader) { return shader ? static_cast<int>(*shader) : 0; };
        return Fail(Errc::kInvalidArgument,
                    std::format("a program of shaders {} and {}, not a vertex and a fragment one",
                                number(program.vertex()), number(program.fragment())));
    }
    sources.resize(kGraphicsStages);
    bool reading = false;
    for (const BuiltinShader* shader : {vertex, fragment}) {
        StageSource& source = sources.at(static_cast<std::uint32_t>(shader->stage));
        source.stage = shader->stage;
        source.spirv = shader->spirv;
        source.name = shader->source;
        if (shader->reads_uniforms) {
            if (reading) {
                return Fail(Errc::kInvalidArgument, "a program whose two shaders read uniform buffers at one binding");
            }
            reading = true;
            source.uniforms.push_back({.stage = shader->stage, .index = shader->uniform_index, .binding = 0});
        }
    }
    return sources;
}

}  // namespace

std::span<const BuiltinShader> BuiltinShaders() { return kShaders; }
const CompiledShader& AstcDecoderShader() { return kAstcDecoder; }

std::optional<Stage> StageOf(Shader shader) {
    const BuiltinShader* const found = FindShader(shader);
    return found != nullptr ? std::optional(found->stage) : std::nullopt;
}

const BuiltinShader* FindShader(Shader id) {
    const auto found = std::ranges::find(kShaders, id, &BuiltinShader::id);
    return found != kShaders.end() ? &*found : nullptr;
}

namespace {

// What a program's pipelines are made from, and what its descriptors are bound from (into `backing`).
Result<Shape> ShapeOf(const Core& core, const Program& program, ProgramBacking& backing) {
    Result<std::vector<StageSource>> sources = SourcesOf(program);
    if (!sources) {
        return std::unexpected(std::move(sources).error());
    }
    Shape shape;
    const auto take = [&](std::uint32_t binding, Stage stage,
                          VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) -> Status {
        if (std::ranges::any_of(shape.bindings, [&](const auto& taken) { return taken.binding == binding; })) {
            return Fail(Errc::kInvalidArgument, std::format("a program reading two resources at binding {}", binding));
        }
        shape.bindings.push_back({.binding = binding, .type = type, .stages = StageFlags(stage)});
        return {};
    };
    for (const StageSource& source : *sources) {
        shape.stages.push_back({.stage = source.stage, .spirv = {source.spirv.begin(), source.spirv.end()}});
        for (const ProgramBacking::Uniform& uniform : source.uniforms) {
            if (Status taken = take(uniform.binding, source.stage); !taken) {
                return std::unexpected(std::move(taken).error());
            }
            backing.uniforms.push_back(uniform);
        }
        for (const StageConstants& constants : source.constants) {
            if (Status taken = take(constants.binding, source.stage); !taken) {
                return std::unexpected(std::move(taken).error());
            }
            backing.constants.push_back(constants);
        }
        for (const StageStorage& storage : source.storage) {
            if (Status taken = take(storage.binding, source.stage, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER); !taken) {
                return std::unexpected(std::move(taken).error());
            }
            backing.storage.push_back({.stage = source.stage, .storage = storage});
        }
        for (const StageTexture& texture : source.textures) {
            if (Status taken = take(texture.binding, source.stage, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER); !taken) {
                return std::unexpected(std::move(taken).error());
            }
            backing.textures.push_back({.stage = source.stage, .texture = texture});
        }
        if (!source.images.empty() && !core.storage_images) {
            return Fail(
                Errc::kUnsupported,
                std::format("a {} storing to images, which the device does not do without a format", source.name));
        }
        for (const StageImage& image : source.images) {
            if (Status taken = take(image.binding, source.stage, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE); !taken) {
                return std::unexpected(std::move(taken).error());
            }
            backing.images.push_back({.stage = source.stage, .image = image});
        }
    }
    backing.inputs.assign(sources->front().inputs.begin(), sources->front().inputs.end());
    return shape;
}

}  // namespace

void MakeAhead(const Core& core, const Program& program) {
    ProgramBacking unused;
    if (Result<Shape> shape = ShapeOf(core, program, unused); shape) {  // a draw says what is wrong with it
        core.pipelines->MakeAhead(*std::move(shape));
    }
}

Result<ProgramBacking*> ProgramOf(const std::shared_ptr<Core>& core, Program& program) {
    if (program.backing) {
        auto* backing = dynamic_cast<ProgramBacking*>(program.backing.get());
        if (backing == nullptr || backing->core != core) {
            return Fail(Errc::kInternal, "a program with modules of another device");
        }
        return backing;
    }
    auto backing = std::make_unique<ProgramBacking>();
    backing->core = core;
    const Result<Shape> shape = ShapeOf(*core, program, *backing);
    if (!shape) {
        return std::unexpected(shape.error());
    }
    Result<std::shared_ptr<ShapeBacking>> made = core->pipelines->ShapeFor(*shape);
    if (!made) {
        return std::unexpected(std::move(made).error());
    }
    backing->shape = *std::move(made);
    backing->layout = backing->shape->layout;
    if (backing->shape->compute != VK_NULL_HANDLE) {
        Result<VkPipeline> pipeline = core->pipelines->ComputePipeline(backing->shape);
        if (!pipeline) {
            return std::unexpected(std::move(pipeline).error());
        }
        backing->compute_pipeline = *pipeline;
    }
    ProgramBacking* const result = backing.get();
    program.backing = std::move(backing);
    return result;
}

Result<VkPipeline> MakeComputePipeline(const Core& core, const ShapeBacking& shape) {
    const VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                           .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                     .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                     .module = shape.compute,
                                                     .pName = "main"},
                                           .layout = shape.layout};
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (const VkResult result =
            core.vk.vkCreateComputePipelines(core.device, core.pipeline_cache, 1, &info, nullptr, &pipeline);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateComputePipelines", result));
    }
    return pipeline;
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
        case Format::kBc7Unorm:
            return VK_FORMAT_BC7_UNORM_BLOCK;
        case Format::kBc7Srgb:
            return VK_FORMAT_BC7_SRGB_BLOCK;
        case Format::kBc1RgbUnorm:
            return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
        case Format::kBc1RgbaUnorm:
            return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case Format::kBc2Unorm:
            return VK_FORMAT_BC2_UNORM_BLOCK;
        case Format::kBc3Unorm:
            return VK_FORMAT_BC3_UNORM_BLOCK;
        case Format::kBc1RgbSrgb:
            return VK_FORMAT_BC1_RGB_SRGB_BLOCK;
        case Format::kBc2Srgb:
            return VK_FORMAT_BC2_SRGB_BLOCK;
        case Format::kBc3Srgb:
            return VK_FORMAT_BC3_SRGB_BLOCK;
        case Format::kBc4Snorm:
            return VK_FORMAT_BC4_SNORM_BLOCK;
        case Format::kBc5Unorm:
            return VK_FORMAT_BC5_UNORM_BLOCK;
        case Format::kBc6hSfloat:
            return VK_FORMAT_BC6H_SFLOAT_BLOCK;
        case Format::kBc6hUfloat:
            return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        case Format::kR8Unorm:
            return VK_FORMAT_R8_UNORM;
        case Format::kRg8Unorm:
            return VK_FORMAT_R8G8_UNORM;
        case Format::kB5G6R5Unorm:
            return VK_FORMAT_R5G6B5_UNORM_PACK16;  // R and B swapped in and out (submit.cpp)
        case Format::kAstcUnorm:
        case Format::kAstcSrgb:
            return VK_FORMAT_UNDEFINED;  // of no one block size: an image of its texels decoded (submit.cpp)
        case Format::kR32Float:
            return VK_FORMAT_R32_SFLOAT;
        case Format::kRgba32Float:
            return VK_FORMAT_R32G32B32A32_SFLOAT;
        case Format::kR8Snorm:
            return VK_FORMAT_R8_SNORM;
        case Format::kRg8Snorm:
            return VK_FORMAT_R8G8_SNORM;
        case Format::kRgba8Snorm:
            return VK_FORMAT_R8G8B8A8_SNORM;
        case Format::kR16Unorm:
            return VK_FORMAT_R16_UNORM;
        case Format::kRg16Unorm:
            return VK_FORMAT_R16G16_UNORM;
        case Format::kRgba16Unorm:
            return VK_FORMAT_R16G16B16A16_UNORM;
        case Format::kR16Float:
            return VK_FORMAT_R16_SFLOAT;
        case Format::kRg16Float:
            return VK_FORMAT_R16G16_SFLOAT;
        case Format::kRgba16Float:
            return VK_FORMAT_R16G16B16A16_SFLOAT;
        case Format::kRg32Float:
            return VK_FORMAT_R32G32_SFLOAT;
        case Format::kRgb10A2Unorm:
            return VK_FORMAT_A2B10G10R10_UNORM_PACK32;  // Vulkan names the bits from the top
        case Format::kRgba8Unorm:
            break;
    }
    return VK_FORMAT_R8G8B8A8_UNORM;
}

VkFormat VulkanFormat(VertexFormat format) {
    switch (format) {
        case VertexFormat::kFloat1:
            return VK_FORMAT_R32_SFLOAT;
        case VertexFormat::kFloat2:
            return VK_FORMAT_R32G32_SFLOAT;
        case VertexFormat::kFloat3:
            return VK_FORMAT_R32G32B32_SFLOAT;
        case VertexFormat::kRgba8Unorm:
            return VK_FORMAT_R8G8B8A8_UNORM;
        case VertexFormat::kRg8Unorm:
            return VK_FORMAT_R8G8_UNORM;
        case VertexFormat::kRg16Float:
            return VK_FORMAT_R16G16_SFLOAT;
        case VertexFormat::kRg16Unorm:
            return VK_FORMAT_R16G16_UNORM;
        case VertexFormat::kRg16Snorm:
            return VK_FORMAT_R16G16_SNORM;
        case VertexFormat::kRgba8Snorm:
            return VK_FORMAT_R8G8B8A8_SNORM;
        case VertexFormat::kRgba16Float:
            return VK_FORMAT_R16G16B16A16_SFLOAT;
        case VertexFormat::kRgba16Unorm:
            return VK_FORMAT_R16G16B16A16_UNORM;
        case VertexFormat::kRgb10A2Snorm:
            return VK_FORMAT_A2B10G10R10_SNORM_PACK32;  // R in the low bits, as NVN packs it
        case VertexFormat::kR8Uint:
            return VK_FORMAT_R8_UINT;
        case VertexFormat::kRg8Snorm:
            return VK_FORMAT_R8G8_SNORM;
        case VertexFormat::kR32Uint:
            return VK_FORMAT_R32_UINT;
        case VertexFormat::kRg32Uint:
            return VK_FORMAT_R32G32_UINT;
        case VertexFormat::kRgb32Uint:
            return VK_FORMAT_R32G32B32_UINT;
        case VertexFormat::kRgba32Uint:
            return VK_FORMAT_R32G32B32A32_UINT;
        case VertexFormat::kRg8Uint:
            return VK_FORMAT_R8G8_UINT;
        case VertexFormat::kRgba8Uint:
            return VK_FORMAT_R8G8B8A8_UINT;
        case VertexFormat::kFloat4:
            break;
    }
    return VK_FORMAT_R32G32B32A32_SFLOAT;
}

VkPrimitiveTopology Topology(Primitive primitive) {
    switch (primitive) {
        case Primitive::kTriangleStrip:
            return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        case Primitive::kTriangleFan:
            return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
        case Primitive::kLines:
            return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case Primitive::kLineStrip:
            return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case Primitive::kTriangles:
            break;
    }
    return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

Result<VkPipeline> MakeGraphicsPipeline(const Core& core, const ShapeBacking* program, const PipelineKey& key,
                                        VkGraphicsPipelineLibraryFlagsEXT parts) {
    const auto has = [&](VkGraphicsPipelineLibraryFlagBitsEXT part) { return parts == 0 || (parts & part) != 0; };
    const bool reads_vertices = has(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
    const bool runs_vertices = has(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
    const bool runs_fragments = has(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
    const bool writes_targets = has(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);
    const std::vector<VkFormat>& formats = key.formats;
    const auto targets = static_cast<std::uint32_t>(formats.size());
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    if (runs_vertices) {
        stages.push_back({.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                          .stage = VK_SHADER_STAGE_VERTEX_BIT,
                          .module = program->vertex,
                          .pName = "main"});
    }
    if (runs_fragments) {
        stages.push_back({.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                          .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                          .module = program->fragment,
                          .pName = "main"});
    }
    std::vector<VkVertexInputBindingDescription> vertex_bindings;
    vertex_bindings.reserve(key.vertex.streams.size());
    for (const auto& [binding, stream] : key.vertex.streams) {
        vertex_bindings.push_back(
            {.binding = binding,
             .stride = stream.stride,
             .inputRate = stream.divisor == 0 ? VK_VERTEX_INPUT_RATE_VERTEX : VK_VERTEX_INPUT_RATE_INSTANCE});
    }
    std::vector<VkVertexInputAttributeDescription> vertex_attributes;
    vertex_attributes.reserve(key.vertex.attributes.size());
    for (const VertexAttribute& attribute : key.vertex.attributes) {
        // Not every device reads every format from vertex buffers (A2B10G10R10 SNORM is optional).
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(core.physical, VulkanFormat(attribute.format), &properties);
        if ((properties.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) == 0) {
            return Fail(Errc::kUnsupported,
                        std::format("a vertex attribute in format {}, which the device does not read",
                                    static_cast<int>(attribute.format)));
        }
        vertex_attributes.push_back({.location = attribute.location,
                                     .binding = attribute.stream,
                                     .format = VulkanFormat(attribute.format),
                                     .offset = attribute.offset});
    }
    const VkPipelineVertexInputStateCreateInfo vertex_input{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = static_cast<std::uint32_t>(vertex_bindings.size()),
        .pVertexBindingDescriptions = vertex_bindings.data(),
        .vertexAttributeDescriptionCount = static_cast<std::uint32_t>(vertex_attributes.size()),
        .pVertexAttributeDescriptions = vertex_attributes.data()};
    const VkPipelineInputAssemblyStateCreateInfo assembly{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = Topology(key.primitive)};
    const VkPipelineViewportStateCreateInfo viewport{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    const VkPipelineRasterizationStateCreateInfo rasterization{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .depthClampEnable = key.depth_clamp ? VK_TRUE : VK_FALSE,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0F};
    const VkSampleMask sample_mask = key.sample_mask;
    const VkPipelineMultisampleStateCreateInfo multisample{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = static_cast<VkSampleCountFlagBits>(key.samples),
        .pSampleMask = &sample_mask,
        .alphaToCoverageEnable = key.alpha_to_coverage ? VK_TRUE : VK_FALSE};
    // BlendFactor and BlendOp are Vulkan's, in its order.
    static_assert(static_cast<VkBlendFactor>(BlendFactor::kSrcAlphaSaturate) == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE &&
                  static_cast<VkBlendFactor>(BlendFactor::kDstColor) == VK_BLEND_FACTOR_DST_COLOR &&
                  static_cast<VkBlendFactor>(BlendFactor::kConstantColor) == VK_BLEND_FACTOR_CONSTANT_COLOR &&
                  static_cast<VkBlendOp>(BlendOp::kMax) == VK_BLEND_OP_MAX);
    std::vector<VkPipelineColorBlendAttachmentState> blend_attachments;
    blend_attachments.reserve(targets);
    for (std::uint32_t i = 0; i < targets; ++i) {
        const std::optional<BlendFunction>& blend = key.blends.at(i);
        const BlendFunction function = blend.value_or(BlendFunction{});
        blend_attachments.push_back({.blendEnable = blend ? VK_TRUE : VK_FALSE,
                                     .srcColorBlendFactor = static_cast<VkBlendFactor>(function.src_color),
                                     .dstColorBlendFactor = static_cast<VkBlendFactor>(function.dst_color),
                                     .colorBlendOp = static_cast<VkBlendOp>(function.color),
                                     .srcAlphaBlendFactor = static_cast<VkBlendFactor>(function.src_alpha),
                                     .dstAlphaBlendFactor = static_cast<VkBlendFactor>(function.dst_alpha),
                                     .alphaBlendOp = static_cast<VkBlendOp>(function.alpha),
                                     .colorWriteMask = key.masks.at(i)});
    }
    // SetChannelMasks' bits and LogicOp are Vulkan's.
    static_assert(VK_COLOR_COMPONENT_R_BIT == 1 && VK_COLOR_COMPONENT_G_BIT == 2 && VK_COLOR_COMPONENT_B_BIT == 4 &&
                  VK_COLOR_COMPONENT_A_BIT == 8);
    static_assert(static_cast<VkLogicOp>(LogicOp::kCopy) == VK_LOGIC_OP_COPY &&
                  static_cast<VkLogicOp>(LogicOp::kEquivalent) == VK_LOGIC_OP_EQUIVALENT &&
                  static_cast<VkLogicOp>(LogicOp::kSet) == VK_LOGIC_OP_SET);
    const auto differs = [&](std::size_t i) {
        return key.blends[i] != key.blends.front() || key.masks[i] != key.masks.front();
    };
    if (!core.independent_blend && std::ranges::any_of(std::views::iota(std::size_t{0}, formats.size()), differs)) {
        return Fail(Errc::kUnsupported,
                    "colour targets blended or masked each its own way, which the device does not do");
    }
    if (key.logic_op && !core.logic_ops) {
        return Fail(Errc::kUnsupported,
                    std::format("the logic op {}, which the device does not do", static_cast<int>(*key.logic_op)));
    }
    const VkPipelineColorBlendStateCreateInfo blend{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .logicOpEnable = key.logic_op ? VK_TRUE : VK_FALSE,
        .logicOp = static_cast<VkLogicOp>(key.logic_op.value_or(LogicOp::kCopy)),
        .attachmentCount = targets,
        .pAttachments = blend_attachments.data()};
    // The depth and stencil state, culling and the front face are dynamic (Vulkan 1.3's core extended dynamic
    // state): set at each draw.
    const VkPipelineDepthStencilStateCreateInfo depth_stencil{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    static_assert(static_cast<VkStencilOp>(StencilOp::kDecrementAndWrap) == VK_STENCIL_OP_DECREMENT_AND_WRAP);
    constexpr std::array<VkDynamicState, 15> kDynamic = {VK_DYNAMIC_STATE_VIEWPORT,
                                                         VK_DYNAMIC_STATE_SCISSOR,
                                                         VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
                                                         VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                                         VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
                                                         VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
                                                         VK_DYNAMIC_STATE_CULL_MODE,
                                                         VK_DYNAMIC_STATE_FRONT_FACE,
                                                         VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                                         VK_DYNAMIC_STATE_STENCIL_OP,
                                                         VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                                                         VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                                                         VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                                         VK_DYNAMIC_STATE_DEPTH_BIAS,
                                                         VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE};
    const VkPipelineDynamicStateCreateInfo dynamic{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                   .dynamicStateCount = static_cast<std::uint32_t>(kDynamic.size()),
                                                   .pDynamicStates = kDynamic.data()};
    const VkPipelineRenderingCreateInfo rendering{.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                                  .colorAttachmentCount = targets,
                                                  .pColorAttachmentFormats = formats.data(),
                                                  .depthAttachmentFormat = key.depth_stencil,
                                                  .stencilAttachmentFormat = key.depth_stencil};
    const VkGraphicsPipelineLibraryCreateInfoEXT library{
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, .pNext = &rendering, .flags = parts};
    const VkGraphicsPipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                            .pNext = parts != 0 ? static_cast<const void*>(&library) : &rendering,
                                            .flags = parts != 0 ? VK_PIPELINE_CREATE_LIBRARY_BIT_KHR : 0U,
                                            .stageCount = static_cast<std::uint32_t>(stages.size()),
                                            .pStages = stages.data(),
                                            .pVertexInputState = reads_vertices ? &vertex_input : nullptr,
                                            .pInputAssemblyState = reads_vertices ? &assembly : nullptr,
                                            .pViewportState = runs_vertices ? &viewport : nullptr,
                                            .pRasterizationState = runs_vertices ? &rasterization : nullptr,
                                            .pMultisampleState = writes_targets ? &multisample : nullptr,
                                            .pDepthStencilState = runs_fragments ? &depth_stencil : nullptr,
                                            .pColorBlendState = writes_targets ? &blend : nullptr,
                                            .pDynamicState = &dynamic,
                                            .layout = program != nullptr ? program->layout : VK_NULL_HANDLE};
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (const VkResult result =
            core.vk.vkCreateGraphicsPipelines(core.device, core.pipeline_cache, 1, &info, nullptr, &pipeline);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateGraphicsPipelines", result));
    }
    return pipeline;
}

Result<VkPipeline> LinkGraphicsPipeline(const Core& core, const ShapeBacking& program,
                                        std::span<const VkPipeline> libraries) {
    const VkPipelineLibraryCreateInfoKHR linked{.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
                                                .libraryCount = static_cast<std::uint32_t>(libraries.size()),
                                                .pLibraries = libraries.data()};
    const VkGraphicsPipelineCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &linked, .layout = program.layout};
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (const VkResult result =
            core.vk.vkCreateGraphicsPipelines(core.device, core.pipeline_cache, 1, &info, nullptr, &pipeline);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateGraphicsPipelines, linking", result));
    }
    return pipeline;
}

}  // namespace biwa::gpu
