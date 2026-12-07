// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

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

struct StageCode {
    Stage stage = Stage::kVertex;
    std::span<const std::byte> bytes;
};

struct Translated {
    std::vector<std::uint32_t> spirv;
};

// Translates one stage to SPIR-V for Vulkan 1.3. Code the recompiler does not handle fails with
// Errc::kUnsupported, naming the stage, the instruction's offset, its word and its opcode:
// "fragment, at 0x88: 0x… (OPCODE): <the recompiler's message>".
Result<Translated> Translate(const StageCode& code);

}  // namespace biwa::shader
