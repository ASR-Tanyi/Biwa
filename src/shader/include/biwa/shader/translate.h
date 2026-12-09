// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "biwa/core/error.h"

namespace biwa::shader {

// A graphics stage. The vertex stage is the one that runs on its own (yuzu's "VertexB"); a game
// that pairs two vertex programs (a "VertexA") is not handled yet.
enum class Stage : std::uint8_t {
    kVertex,
    kFragment,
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

struct StageCode {
    Stage stage = Stage::kVertex;
    std::span<const std::byte> bytes;
    // The vertex stage's: the type of each generic attribute the draw feeds it. An attribute the
    // draw does not feed reads as zero. A fragment stage receives what the vertex stage writes.
    std::array<InputType, kGenericAttributes> inputs{};
};

// A constant buffer a stage reads: the GPU's slot c[index], at this binding of descriptor set 0,
// and how many bytes from its start the stage reads.
struct ConstantBuffer {
    std::uint32_t index = 0;
    std::uint32_t binding = 0;
    std::uint32_t size = 0;

    bool operator==(const ConstantBuffer&) const = default;
};

// Bound textures: the shader names each by its handle's offset in the constant buffer the driver
// keeps bound textures in (on NVN, the texture bound at a stage's index; docs/notes/nvn-abi.md),
// and samples it with the sampler of that handle.
enum class TextureType : std::uint8_t {
    k2D,
    k2DArray,
    k3D,
    kCube,
    kCubeArray,
};
struct Texture {
    std::uint32_t offset = 0;   // of its handle, in the bound textures' constant buffer
    std::uint32_t binding = 0;  // a combined image sampler's
    TextureType type = TextureType::k2D;
    // The recompiler asked for the bound texture's type, and was told 2D (not a rectangle, nor
    // a buffer): a draw must bind a 2D texture there.
    bool assumed_2d = false;
    bool operator==(const Texture&) const = default;
};

struct Translated {
    Stage stage = Stage::kVertex;
    std::vector<std::uint32_t> spirv;
    std::vector<ConstantBuffer> constant_buffers;  // by index
    std::vector<Texture> textures;
    std::vector<std::uint32_t> inputs;  // the generic attributes it reads, as locations
};

// The clip-space depth range the game's device uses (NVNdepthMode): Vulkan's, near at 0, or
// OpenGL's, near at -w, which the vertex stage converts to Vulkan's as it writes the position.
enum class DepthMode : std::uint8_t {
    kNearIsZero,
    kNearIsMinusW,
};

// Translates the stages of one program, in pipeline order, to SPIR-V for Vulkan 1.3. Their
// descriptor bindings follow on from stage to stage, so no two stages share one, and each stage
// after the first receives what the one before it writes. Code the recompiler does not handle fails
// with Errc::kUnsupported, naming the stage, the instruction's offset, its word and its opcode:
// "fragment, at 0x88: 0x… (OPCODE): <the recompiler's message>".
Result<std::vector<Translated>> TranslateProgram(std::span<const StageCode> stages,
                                                 DepthMode depth = DepthMode::kNearIsZero);
// One stage on its own: its bindings start at 0.
Result<Translated> Translate(const StageCode& code);

}  // namespace biwa::shader
