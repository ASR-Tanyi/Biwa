// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "biwa/core/error.h"

namespace biwa::shader {

// A graphics stage. The vertex stage is the one that runs on its own (yuzu's "VertexB"); a game
// that pairs two vertex programs (a "VertexA") is not handled yet.
enum class Stage : std::uint8_t {
    kVertex,
    kFragment,
    kCompute,
};

// One stage's code as an NVN game gives it: 0x30 bytes Biwa does not read, the Maxwell shader
// program header (0x50 bytes), then the instructions from 0x80, in bundles of 32 bytes (a
// scheduling word and three instructions). Offsets are from the start of these bytes, where the
// bundles are aligned. The span may run past the code's end.
inline constexpr std::size_t kProgramHeaderOffset = 0x30;
inline constexpr std::size_t kProgramHeaderSize = 0x50;
inline constexpr std::size_t kCodeOffset = kProgramHeaderOffset + kProgramHeaderSize;

// How a vertex stage receives one generic attribute: as the draw's vertex attribute format
// gives it to the shader, or not at all.
enum class InputType : std::uint8_t {
    kNone,
    kFloat,  // float formats, and normalised integer ones
    kSignedInt,
    kUnsignedInt,
};
inline constexpr std::size_t kGenericAttributes = 32;

// The alpha test, which Vulkan does not have: the fragment stage discards a fragment whose first
// colour output's alpha does not compare so with the reference (as NVN's and OpenGL's functions do).
enum class AlphaFunction : std::uint8_t {
    kNever,
    kLess,
    kEqual,
    kLessOrEqual,
    kGreater,
    kNotEqual,
    kGreaterOrEqual,
    kAlways,
};
struct AlphaTest {
    AlphaFunction function = AlphaFunction::kAlways;
    float reference = 0.0F;
};

struct StageCode {
    Stage stage = Stage::kVertex;
    std::span<const std::byte> bytes;
    // The vertex stage's: the type of each generic attribute the draw feeds it. An attribute the
    // draw does not feed reads as zero. A fragment stage receives what the vertex stage writes.
    std::array<InputType, kGenericAttributes> inputs{};
    // The textures bound in an unsigned integer format (a depth-stencil texture's stencil), by their
    // handles' offsets (Texture::offset), ascending: the stage samples them as unsigned integers,
    // and gets their bits as the GPU's registers hold them. It samples every other one as floats.
    std::vector<std::uint32_t> integer_textures{};
    // The fragment stage's: the alpha test it ends with, if any.
    std::optional<AlphaTest> alpha_test{};
    // A compute stage's: it has no program header; its code starts at `code_offset` of its bytes,
    // and its workgroups are this many invocations each way.
    std::uint32_t code_offset = kCodeOffset;
    std::array<std::uint32_t, 3> workgroup{1, 1, 1};
    // The stage's compiler's constants, constant buffer 1, which the recompiler reads while
    // translating where the code needs them then (the jump tables of indirect branches).
    std::span<const std::byte> constants{};
    // How many of `bytes` are the stage's own (its code, then its constants), which a cache's key
    // covers (cache.h); 0: all of them.
    std::size_t extent = 0;
};

// A constant buffer a stage reads: the GPU's slot c[index], at this binding of descriptor set 0,
// and how many bytes from its start the stage reads.
struct ConstantBuffer {
    std::uint32_t index = 0;
    std::uint32_t binding = 0;
    std::uint32_t size = 0;

    bool operator==(const ConstantBuffer&) const = default;
};

// The constant buffer NVN's driver keeps a stage's bound handles in: textures' from 0x20, 8 bytes
// apart, images' from 0x120 (docs/notes/nvn-abi.md). Shaders name a bound texture or image by its
// handle's offset there, and read none of it as data.
inline constexpr std::uint32_t kHandlesBuffer = 2;

// Bound textures: the shader names each by its handle's offset in the handles' constant buffer,
// and samples it with the sampler of that handle.
enum class TextureType : std::uint8_t {
    k2D,
    k2DArray,
    k3D,
    kCube,
    kCubeArray,
};
struct Texture {
    std::uint32_t offset = 0;   // of its handle, in the handles' constant buffer
    std::uint32_t binding = 0;  // a combined image sampler's
    TextureType type = TextureType::k2D;
    // The recompiler asked for the bound texture's type, and was told 2D (not a rectangle, nor
    // a buffer): a draw must bind a 2D texture there.
    bool assumed_2d = false;
    // It compares a reference with the texture's depth (a shadow sample): a draw must bind a depth
    // texture there, with a sampler that compares.
    bool depth = false;
    // Sampled as unsigned integers (StageCode::integer_textures).
    bool integer = false;
    bool operator==(const Texture&) const = default;
};

// Bound images, which the shader loads from and stores to (each a single level of a texture):
// named by its handle's offset in the handles' constant buffer. The shader gives no format: it
// reads and writes each texel's four components as floats, in the bound image's own format (not
// an integer one).
struct Image {
    std::uint32_t offset = 0;   // of its handle, in the handles' constant buffer
    std::uint32_t binding = 0;  // a storage image's
    TextureType type = TextureType::k2D;
    bool written = false;
    bool read = false;
    bool operator==(const Image&) const = default;
};

// Storage buffers: global memory the shader reaches through an address and size the driver keeps
// in its constant buffer, 0 (on NVN, each stage's storage buffers, 16 bytes apart from a base of the
// stage's; docs/notes/nvn-abi.md). The shader reads that constant buffer for them too.
struct StorageBuffer {
    std::uint32_t offset = 0;  // of its address and size, in constant buffer 0
    std::uint32_t binding = 0;
    bool written = false;
    // A compute stage's uniform buffer, reached as global memory (kComputeUniformBufferBase); never
    // written.
    bool uniform = false;
    bool operator==(const StorageBuffer&) const = default;
};
// Where NVN's driver keeps a stage's storage buffers in constant buffer 0, as yuzu's recompiler
// reads them: 16 of them, 16 bytes each (the address, the size, 4 bytes unused).
inline constexpr std::uint32_t kStorageBuffersPerStage = 16;
inline constexpr std::uint32_t kStorageBufferStride = 0x10;
constexpr std::uint32_t StorageBufferBase(Stage stage) {
    switch (stage) {
        case Stage::kFragment:
            return 0x510;
        case Stage::kCompute:
            return 0x310;
        case Stage::kVertex:
            break;
    }
    return 0x110;
}

// Where NVN's driver keeps a compute stage's uniform buffers' addresses and sizes in constant buffer
// 0, as for storage buffers: 16 bytes each for the 14 a stage binds. A compute stage has fewer
// constant buffers than uniform buffers, and its shaders reach those past them (from 5) as global
// memory through these, which the recompiler reports as storage buffers (StorageBuffer::uniform).
inline constexpr std::uint32_t kComputeUniformBufferBase = 0x210;
inline constexpr std::uint32_t kUniformBuffersPerStage = 14;

// Where NVN's driver keeps a compute dispatch's workgroups' count in constant buffer 0: x, y and z,
// a word each (the shaders seen read x and y, scaling them by the workgroup's size).
inline constexpr std::uint32_t kWorkgroupCountOffset = 0x200;
inline constexpr std::uint32_t kWorkgroupCountSize = 12;

struct Translated {
    Stage stage = Stage::kVertex;
    std::vector<std::uint32_t> spirv;
    std::vector<ConstantBuffer> constant_buffers;  // by index
    std::vector<StorageBuffer> storage_buffers;
    std::vector<Texture> textures;
    std::vector<Image> images;
    std::vector<std::uint32_t> inputs;  // the generic attributes it reads, as locations
};

// The clip-space depth range the game's device uses (NVNdepthMode): Vulkan's, near at 0, or
// OpenGL's, near at -w, which the vertex stage converts to Vulkan's as it writes the position.
enum class DepthMode : std::uint8_t {
    kNearIsZero,
    kNearIsMinusW,
};

// What the device's shaders may ask of float arithmetic (Vulkan's float controls): translated
// stages ask for no more. None by default: they then leave denormals, signed zeros, infinities and
// NaNs to the device.
struct FloatControls {
    bool denorm_flush_32 = false;
    bool denorm_preserve_32 = false;
    bool signed_zero_inf_nan_32 = false;
    bool separate_denorms = false;  // fp16's apart from fp32's
    bool separate_rounding = false;
};

// Translates the stages of one program, in pipeline order, to SPIR-V for Vulkan 1.3. Their
// descriptor bindings follow on from stage to stage, so no two stages share one, and each stage
// after the first receives what the one before it writes. Code the recompiler does not handle fails
// with Errc::kUnsupported, naming the stage, the instruction's offset, its word and its opcode:
// "fragment, at 0x88: 0x… (OPCODE): <the recompiler's message>".
Result<std::vector<Translated>> TranslateProgram(std::span<const StageCode> stages,
                                                 DepthMode depth = DepthMode::kNearIsZero,
                                                 const FloatControls& floats = {});
// One stage on its own: its bindings start at 0.
Result<Translated> Translate(const StageCode& code, const FloatControls& floats = {});

}  // namespace biwa::shader
