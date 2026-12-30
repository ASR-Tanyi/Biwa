// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <span>
#include <string_view>

#include "biwa/gpu/commands.h"

// The shaders compiled into Biwa (shaders.inc): its own (src/gpu/shaders/), with what each reads, and
// yuzu's ASTC decoder.

namespace biwa::gpu {

struct CompiledShader {
    std::string_view source;  // its file in Biwa's sources
    std::string_view sha256;  // of the source, with LF line ends, when it was compiled
    std::span<const std::uint32_t> spirv;
};

struct BuiltinShader : CompiledShader {
    Shader id;
    Stage stage;
    // The uniform buffer it reads, if any: the game's index in the shader's stage, at binding 0.
    bool reads_uniforms = false;
    std::uint32_t uniform_index = 0;
};

std::span<const BuiltinShader> BuiltinShaders();
// The shader, or null for an ID that names none.
const BuiltinShader* FindShader(Shader id);
// Decodes ASTC (astc.h).
const CompiledShader& AstcDecoderShader();

}  // namespace biwa::gpu
