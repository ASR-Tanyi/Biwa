// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Biwa's stand-in for yuzu's common/settings.h: only the values the shader recompiler reads, at
// what yuzu has by default (no resolution scaling, no debug output, loop safety checks on).
#pragma once

#include "common/common_types.h"

namespace Settings {

struct ResolutionScalingInfo {
    u32 up_scale{1};
    u32 down_shift{0};
    f32 up_factor{1.0f};
    f32 down_factor{1.0f};
    bool active{};
};

struct Values {
    ResolutionScalingInfo resolution_info{};
    bool renderer_debug{};
    bool disable_shader_loop_safety_checks{};
};

inline Values values{};

}  // namespace Settings
