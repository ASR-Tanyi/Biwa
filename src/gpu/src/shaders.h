// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <span>
#include <string_view>

#include "biwa/gpu/commands.h"

// Biwa's own shaders: SPIR-V compiled from src/gpu/shaders/ (shaders.inc), and what each reads.

namespace biwa::gpu {

struct BuiltinShader {
    Shader id;
    Stage stage;
    std::string_view source;  // its file in src/gpu/shaders/
    std::string_view sha256;  // of the source, with LF line ends, when it was compiled
    std::span<const std::uint32_t> spirv;
    // The uniform buffer it reads, if any: the game's index in the shader's stage, at binding 0.
    bool reads_uniforms = false;
    std::uint32_t uniform_index = 0;
};

std::span<const BuiltinShader> BuiltinShaders();
// The shader, or null for an ID that names none.
const BuiltinShader* FindShader(Shader id);

}  // namespace biwa::gpu
