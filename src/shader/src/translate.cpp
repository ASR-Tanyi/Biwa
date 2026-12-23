// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/shader/translate.h"

#include <array>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/opcodes.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/decode.h"
#include "shader_recompiler/frontend/maxwell/opcodes.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"
#include "shader_recompiler/shader_info.h"
#include "shader_recompiler/varying_state.h"

namespace biwa::shader {
namespace {

std::string_view StageName(Stage stage) {
    switch (stage) {
        case Stage::kFragment:
            return "fragment";
        case Stage::kCompute:
            return "compute";
        case Stage::kVertex:
            break;
    }
    return "vertex";
}

// The recompiler's view of one stage: its code, and (not yet) the state it reads. It remembers the
// last instruction it handed out, which is the one a failure is about.
// The compiler's constants' constant buffer (NVN's).
constexpr std::uint32_t kConstantsBuffer = 1;

class Environment final : public Shader::Environment {
   public:
    explicit Environment(const StageCode& code)
        : bytes_(code.bytes),
          constants_(code.constants),
          integer_textures_(code.integer_textures),
          workgroup_(code.workgroup) {
        if (code.stage == Stage::kCompute) {
            if (bytes_.size() < code.code_offset || code.code_offset % 32 != 0) {
                throw Shader::InvalidArgument("compute code at {:#x} of {} bytes", code.code_offset, bytes_.size());
            }
            stage = Shader::Stage::Compute;
            start_address = code.code_offset;
            return;
        }
        if (bytes_.size() < kCodeOffset) {
            throw Shader::InvalidArgument("{} bytes end before the code starts", bytes_.size());
        }
        std::memcpy(&sph, bytes_.data() + kProgramHeaderOffset, sizeof sph);
        static_assert(sizeof sph == kProgramHeaderSize);
        stage = code.stage == Stage::kVertex ? Shader::Stage::VertexB : Shader::Stage::Fragment;
        start_address = kProgramHeaderOffset;
    }

    std::uint64_t ReadInstruction(std::uint32_t address) override {
        if (address % sizeof(std::uint64_t) != 0 || address > bytes_.size() - sizeof(std::uint64_t)) {
            throw Shader::InvalidArgument("an instruction at {:#x}, past the code's {:#x} bytes", address,
                                          bytes_.size());
        }
        std::uint64_t word = 0;
        std::memcpy(&word, bytes_.data() + address, sizeof word);
        last_ = Read{.address = address, .word = word};
        return word;
    }
    // A bound texture's or image's handle stands for its offset: what is bound there is not known
    // until a draw.
    std::uint32_t ReadCbufValue(std::uint32_t index, std::uint32_t offset) override {
        if (index == kHandlesBuffer) {
            return offset;
        }
        if (index == kConstantsBuffer) {
            if (offset % sizeof(std::uint32_t) != 0 || offset > constants_.size() ||
                constants_.size() - offset < sizeof(std::uint32_t)) {
                throw Shader::InvalidArgument("the compiler's constants at {:#x}, past their {:#x} bytes", offset,
                                              constants_.size());
            }
            std::uint32_t value = 0;
            std::memcpy(&value, constants_.data() + offset, sizeof value);
            return value;
        }
        throw Shader::NotImplementedException("reading constant buffer {} at {:#x} while translating", index, offset);
    }
    Shader::TextureType ReadTextureType(std::uint32_t handle) override {
        assumed_2d.insert(handle);
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(std::uint32_t handle) override {
        throw Shader::NotImplementedException("the format of texture handle {:#x}", handle);
    }
    // A texture is, where the stage's code says so; an image never (Translated::images).
    bool IsTexturePixelFormatInteger(std::uint32_t handle) override {
        return std::ranges::binary_search(integer_textures_, handle);
    }
    // NVN draws with the viewport transform on.
    std::uint32_t ReadViewportTransformState() override { return 1; }
    [[nodiscard]] std::uint32_t TextureBoundBuffer() const override { return kHandlesBuffer; }
    // A compute stage's local and shared memory are not known yet (none of a retail game's use
    // them): a stage using either fails (RequireSupportedResources).
    [[nodiscard]] std::uint32_t LocalMemorySize() const override {
        return stage == Shader::Stage::Compute ? 0 : static_cast<std::uint32_t>(sph.LocalMemorySize());
    }
    [[nodiscard]] std::uint32_t SharedMemorySize() const override { return 0; }
    [[nodiscard]] std::array<std::uint32_t, 3> WorkgroupSize() const override { return workgroup_; }
    [[nodiscard]] bool HasHLEMacroState() const override { return false; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(std::uint32_t /*bank*/,
                                                                 std::uint32_t /*offset*/) override {
        return std::nullopt;
    }
    void Dump(std::uint64_t /*pipeline_hash*/, std::uint64_t /*shader_hash*/) override {}

    struct Read {
        std::uint32_t address = 0;
        std::uint64_t word = 0;
    };
    [[nodiscard]] const std::optional<Read>& last() const { return last_; }
    // The handles (offsets) whose texture type the recompiler asked for.
    std::set<std::uint32_t> assumed_2d;

   private:
    std::span<const std::byte> bytes_;
    std::span<const std::byte> constants_;
    std::span<const std::uint32_t> integer_textures_;
    std::array<std::uint32_t, 3> workgroup_;
    std::optional<Read> last_;
};

// What the recompiler may use from a Vulkan 1.3 device: fixed but for its float controls, which
// are the device's (docs/design/07-shaders.md).
Shader::Profile VulkanProfile(const FloatControls& floats) {
    return Shader::Profile{
        .supported_spirv = 0x0001'0300,
        .unified_descriptor_binding = true,
        .support_descriptor_aliasing = true,
        .support_int64 = true,  // as the translation keeps 64-bit integers (shaderInt64)
        .support_vertex_instance_id = false,
        .support_float_controls = floats.denorm_flush_32 || floats.denorm_preserve_32 || floats.signed_zero_inf_nan_32,
        .support_separate_denorm_behavior = floats.separate_denorms,
        .support_separate_rounding_mode = floats.separate_rounding,
        .support_fp32_denorm_preserve = floats.denorm_preserve_32,
        .support_fp32_denorm_flush = floats.denorm_flush_32,
        .support_fp32_signed_zero_nan_preserve = floats.signed_zero_inf_nan_32,
        .support_vote = true,  // the subgroup's basic, vote, ballot and shuffle operations
        .support_demote_to_helper_invocation = true,
        .support_derivative_control = true,
        .support_scaled_attributes = false,
        .support_multi_viewport = true,
        .warp_size_potentially_larger_than_guest = true,
        .lower_left_origin_mode = false,
        .need_declared_frag_colors = false,
        .min_ssbo_alignment = 16,
        .max_user_clip_distances = 8,
    };
}

// "fragment, at 0x88: 0x… (MOV32I)": the instruction a failure is about, if one was read.
std::string Where(Stage stage, const Environment& environment) {
    std::string text(StageName(stage));
    if (const auto& read = environment.last(); read) {
        std::string name;
        try {
            name = Shader::Maxwell::NameOf(Shader::Maxwell::Decode(read->word));
        } catch (const Shader::Exception&) {
            name = "not an instruction the recompiler knows";  // Decode throws for those
        }
        text += std::format(", at {:#x}: {:#018x} ({})", read->address, read->word, name);
    }
    return text;
}

// Whether constant buffer `index` at `offset` is a compute stage's uniform buffer's entry.
bool IsComputeUniformBuffer(std::uint32_t index, std::uint32_t offset) {
    return index == 0 && offset >= kComputeUniformBufferBase &&
           offset < kComputeUniformBufferBase + (kUniformBuffersPerStage * kStorageBufferStride) &&
           (offset - kComputeUniformBufferBase) % kStorageBufferStride == 0;
}

// The resources Biwa binds: constant buffers, NVN's storage buffers, bound textures (each one
// texture, sampled with its handle's own sampler, comparing depth or not) and bound images
// (stored to in their own format); no texture or image buffers yet.
void RequireSupportedResources(const Shader::Info& info, Stage stage) {
    for (const Shader::StorageBufferDescriptor& buffer : info.storage_buffers_descriptors) {
        if (stage == Stage::kCompute && IsComputeUniformBuffer(buffer.cbuf_index, buffer.cbuf_offset) &&
            buffer.count == 1) {
            if (buffer.is_written) {
                throw Shader::NotImplementedException(
                    "a store to uniform buffer {}",
                    (buffer.cbuf_offset - kComputeUniformBufferBase) / kStorageBufferStride);
            }
            continue;
        }
        const std::uint32_t base = StorageBufferBase(stage);
        if (buffer.cbuf_index != 0 || buffer.count != 1 || buffer.cbuf_offset < base ||
            buffer.cbuf_offset >= base + (kStorageBuffersPerStage * kStorageBufferStride) ||
            (buffer.cbuf_offset - base) % kStorageBufferStride != 0) {
            throw Shader::NotImplementedException(
                "global memory reached through constant buffer {} at {:#x} (x{}), not a storage buffer of NVN's",
                buffer.cbuf_index, buffer.cbuf_offset, buffer.count);
        }
    }
    if (!info.texture_buffer_descriptors.empty()) {
        throw Shader::NotImplementedException("texture buffers");
    }
    if (!info.image_buffer_descriptors.empty()) {
        throw Shader::NotImplementedException("image buffers");
    }
    for (const Shader::ImageDescriptor& image : info.image_descriptors) {
        if (image.cbuf_index != kHandlesBuffer) {
            throw Shader::NotImplementedException("an image whose handle is in constant buffer {} at {:#x}",
                                                  image.cbuf_index, image.cbuf_offset);
        }
        if (image.count != 1) {
            throw Shader::NotImplementedException("an array of {} images (at {:#x})", image.count, image.cbuf_offset);
        }
        if (image.format != Shader::ImageFormat::Typeless) {
            throw Shader::NotImplementedException("an image accessed in a format of the shader's own (at {:#x})",
                                                  image.cbuf_offset);
        }
        if (image.is_read) {  // without a format, which the device may not do (no shader seen does)
            throw Shader::NotImplementedException("reading an image (at {:#x})", image.cbuf_offset);
        }
    }
    for (const Shader::TextureDescriptor& texture : info.texture_descriptors) {
        if (texture.cbuf_index != kHandlesBuffer) {
            throw Shader::NotImplementedException("bindless textures (a handle in constant buffer {} at {:#x})",
                                                  texture.cbuf_index, texture.cbuf_offset);
        }
        if (texture.has_secondary) {
            throw Shader::NotImplementedException("a texture with a separate sampler (at {:#x})", texture.cbuf_offset);
        }
        if (texture.count != 1) {
            throw Shader::NotImplementedException("an array of {} textures (at {:#x})", texture.count,
                                                  texture.cbuf_offset);
        }
        if (texture.is_multisample) {
            throw Shader::NotImplementedException("a multisampled texture (at {:#x})", texture.cbuf_offset);
        }
    }
}

// What a program reads of memory besides its constant buffers, storage buffers and textures: no
// local or shared memory yet (a compute stage's sizes are not known), and of constant buffer 0, the
// driver's, only the stage's storage buffers' addresses and sizes, and a compute stage's uniform
// buffers' and its dispatch's workgroups' count (the rest is not filled in).
void RequireKnownMemory(const Shader::IR::Program& program, Stage stage) {
    using Shader::IR::Opcode;
    const std::uint32_t base = StorageBufferBase(stage);
    for (const Shader::IR::Block* block : program.blocks) {
        for (const Shader::IR::Inst& inst : block->Instructions()) {
            const Opcode opcode = inst.GetOpcode();
            switch (opcode) {
                case Opcode::LoadLocal:
                case Opcode::WriteLocal:
                    if (stage == Stage::kCompute) {
                        throw Shader::NotImplementedException("a compute stage's local memory");
                    }
                    break;
                case Opcode::GetCbufU8:
                case Opcode::GetCbufS8:
                case Opcode::GetCbufU16:
                case Opcode::GetCbufS16:
                case Opcode::GetCbufU32:
                case Opcode::GetCbufF32:
                case Opcode::GetCbufU32x2: {
                    if (!inst.Arg(0).IsImmediate()) {
                        throw Shader::NotImplementedException("a constant buffer chosen as the shader runs");
                    }
                    if (inst.Arg(0).U32() != 0) {
                        break;
                    }
                    const auto within = [&](std::uint32_t begin, std::uint32_t size) {
                        return inst.Arg(1).U32() >= begin && inst.Arg(1).U32() < begin + size;
                    };
                    if (!inst.Arg(1).IsImmediate() ||
                        !(within(base, kStorageBuffersPerStage * kStorageBufferStride) ||
                          (stage == Stage::kCompute &&
                           (within(kWorkgroupCountOffset, kWorkgroupCountSize) ||
                            within(kComputeUniformBufferBase, kUniformBuffersPerStage * kStorageBufferStride))))) {
                        throw Shader::NotImplementedException("the driver's constant buffer read {}",
                                                              inst.Arg(1).IsImmediate()
                                                                  ? std::format("at {:#x}", inst.Arg(1).U32())
                                                                  : std::string("at an offset computed"));
                    }
                    break;
                }
                default: {
                    const std::string_view name = Shader::IR::NameOf(opcode);
                    if (name.find("Shared") != std::string_view::npos) {
                        throw Shader::NotImplementedException("shared memory");
                    }
                    break;
                }
            }
        }
    }
}

TextureType TypeOf(Shader::TextureType type, std::uint32_t offset) {
    switch (type) {
        case Shader::TextureType::Color2D:
            return TextureType::k2D;
        case Shader::TextureType::ColorArray2D:
            return TextureType::k2DArray;
        case Shader::TextureType::Color3D:
            return TextureType::k3D;
        case Shader::TextureType::ColorCube:
            return TextureType::kCube;
        case Shader::TextureType::ColorArrayCube:
            return TextureType::kCubeArray;
        default:
            throw Shader::NotImplementedException("a texture or image of type {} (at {:#x})", static_cast<int>(type),
                                                  offset);
    }
}

// What the recompiler needs to know of the pipeline around a stage: which generic attributes reach
// it, and of what type. A vertex stage's come from the draw; a later stage's from the stage before
// (yuzu's pipeline caches do the same).
struct Previous {
    Shader::VaryingState stores;
    std::map<Shader::IR::Attribute, Shader::IR::Attribute> legacy;
};

Shader::RuntimeInfo RuntimeFor(const StageCode& code, const std::optional<Previous>& previous) {
    Shader::RuntimeInfo runtime{};
    if (previous) {
        runtime.previous_stage_stores = previous->stores;
        runtime.previous_stage_legacy_stores_mapping = previous->legacy;
        if (code.stage == Stage::kFragment && code.alpha_test) {
            // The recompiler's functions are in the same order.
            runtime.alpha_test_func = static_cast<Shader::CompareFunction>(code.alpha_test->function);
            runtime.alpha_test_reference = code.alpha_test->reference;
        }
        return runtime;
    }
    for (std::size_t i = 0; i < kGenericAttributes; ++i) {
        switch (code.inputs.at(i)) {
            case InputType::kNone:
                runtime.generic_input_types.at(i) = Shader::AttributeType::Disabled;
                continue;
            case InputType::kFloat:
                runtime.generic_input_types.at(i) = Shader::AttributeType::Float;
                break;
            case InputType::kSignedInt:
                runtime.generic_input_types.at(i) = Shader::AttributeType::SignedInt;
                break;
            case InputType::kUnsignedInt:
                runtime.generic_input_types.at(i) = Shader::AttributeType::UnsignedInt;
                break;
        }
        for (std::size_t component = 0; component < 4; ++component) {
            runtime.previous_stage_stores.Set(Shader::IR::Attribute::Generic0X + (i * 4) + component);
        }
    }
    return runtime;
}

}  // namespace

Result<std::vector<Translated>> TranslateProgram(std::span<const StageCode> stages, DepthMode depth,
                                                 const FloatControls& floats) {
    std::vector<Translated> translated;
    translated.reserve(stages.size());
    Shader::Backend::Bindings bindings;
    std::optional<Previous> previous;
    for (const StageCode& code : stages) {
        std::optional<Environment> environment;
        try {
            environment.emplace(code);
            Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_blocks;
            Shader::ObjectPool<Shader::IR::Inst> instructions;
            Shader::ObjectPool<Shader::IR::Block> blocks;
            Shader::Maxwell::Flow::CFG flow(
                *environment, flow_blocks,
                code.stage == Stage::kCompute ? code.code_offset : static_cast<std::uint32_t>(kCodeOffset));
            const Shader::HostTranslateInfo host{.support_float64 = false,
                                                 .support_float16 = false,
                                                 .support_int64 = true,
                                                 .min_ssbo_alignment = 16,
                                                 .support_conditional_barrier = true};
            Shader::IR::Program program =
                Shader::Maxwell::TranslateProgram(instructions, blocks, *environment, flow, host);
            Shader::RuntimeInfo runtime = RuntimeFor(code, previous);
            // The vertex stage is the last before rasterization: it places the depth.
            runtime.convert_depth_mode = code.stage == Stage::kVertex && depth == DepthMode::kNearIsMinusW;
            Shader::Maxwell::ConvertLegacyToGeneric(program, runtime);
            RequireSupportedResources(program.info, code.stage);
            RequireKnownMemory(program, code.stage);
            // The constant buffers take the bindings from here on, in index order (as the
            // recompiler's SPIR-V back end gives them out).
            std::uint32_t binding = bindings.unified;
            std::vector<ConstantBuffer> constant_buffers;
            for (const Shader::ConstantBufferDescriptor& buffer : program.info.constant_buffer_descriptors) {
                for (std::uint32_t i = 0; i < buffer.count; ++i) {
                    constant_buffers.push_back({.index = buffer.index + i,
                                                .binding = binding++,
                                                .size = program.info.constant_buffer_used_sizes[buffer.index + i]});
                }
            }
            // Then the storage buffers, then the textures, one binding each (no texture or image
            // buffers come between).
            std::vector<StorageBuffer> storage_buffers;
            for (const Shader::StorageBufferDescriptor& buffer : program.info.storage_buffers_descriptors) {
                storage_buffers.push_back({.offset = buffer.cbuf_offset,
                                           .binding = binding++,
                                           .written = buffer.is_written,
                                           .uniform = code.stage == Stage::kCompute &&
                                                      IsComputeUniformBuffer(buffer.cbuf_index, buffer.cbuf_offset)});
            }
            std::vector<Texture> textures;
            for (const Shader::TextureDescriptor& texture : program.info.texture_descriptors) {
                textures.push_back({.offset = texture.cbuf_offset,
                                    .binding = binding++,
                                    .type = TypeOf(texture.type, texture.cbuf_offset),
                                    .assumed_2d = environment->assumed_2d.contains(texture.cbuf_offset),
                                    .depth = texture.is_depth,
                                    .integer = texture.is_integer});
            }
            // Then the images (no image buffers come between).
            std::vector<Image> images;
            for (const Shader::ImageDescriptor& image : program.info.image_descriptors) {
                images.push_back({.offset = image.cbuf_offset,
                                  .binding = binding++,
                                  .type = TypeOf(image.type, image.cbuf_offset),
                                  .written = image.is_written,
                                  .read = image.is_read});
            }
            std::vector<std::uint32_t> inputs;
            for (std::uint32_t i = 0; i < kGenericAttributes; ++i) {
                if (program.info.loads.Generic(i) && runtime.previous_stage_stores.Generic(i) &&
                    runtime.generic_input_types.at(i) != Shader::AttributeType::Disabled) {
                    inputs.push_back(i);
                }
            }
            translated.push_back(
                {.stage = code.stage,
                 .spirv = Shader::Backend::SPIRV::EmitSPIRV(VulkanProfile(floats), runtime, program, bindings),
                 .constant_buffers = std::move(constant_buffers),
                 .storage_buffers = std::move(storage_buffers),
                 .textures = std::move(textures),
                 .images = std::move(images),
                 .inputs = std::move(inputs)});
            previous = Previous{.stores = program.info.stores, .legacy = program.info.legacy_stores_mapping};
        } catch (const Shader::Exception& error) {
            const std::string where =
                environment ? Where(code.stage, *environment) : std::string(StageName(code.stage));
            return Fail(Errc::kUnsupported, std::format("{}: {}", where, error.what()));
        }
    }
    return translated;
}

Result<Translated> Translate(const StageCode& code, const FloatControls& floats) {
    Result<std::vector<Translated>> translated = TranslateProgram(std::span(&code, 1), DepthMode::kNearIsZero, floats);
    if (!translated) {
        return std::unexpected(std::move(translated).error());
    }
    return std::move(translated->front());
}

}  // namespace biwa::shader
