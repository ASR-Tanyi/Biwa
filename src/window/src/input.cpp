// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include <SDL.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <utility>

#include "biwa/window/window.h"

namespace biwa::window {

namespace {

constexpr double kStickEdge = 0x7FFF;

// The keys and mouse buttons that are buttons of the pad.
constexpr std::array<std::pair<SDL_Scancode, std::uint64_t>, 14> kKeys = {{
    {SDL_SCANCODE_E, button::kA},
    {SDL_SCANCODE_LSHIFT, button::kB},
    {SDL_SCANCODE_RSHIFT, button::kB},
    {SDL_SCANCODE_SPACE, button::kX},
    {SDL_SCANCODE_F, button::kStickL},
    {SDL_SCANCODE_C, button::kStickR},
    {SDL_SCANCODE_Q, button::kL},
    {SDL_SCANCODE_R, button::kR},
    {SDL_SCANCODE_TAB, button::kPlus},
    {SDL_SCANCODE_T, button::kMinus},
    {SDL_SCANCODE_1, button::kLeft},
    {SDL_SCANCODE_2, button::kUp},
    {SDL_SCANCODE_3, button::kRight},
    {SDL_SCANCODE_X, button::kDown},
}};
constexpr std::array<std::pair<std::uint32_t, std::uint64_t>, 3> kMouseButtons = {{
    {SDL_BUTTON_LMASK, button::kY},
    {SDL_BUTTON_MMASK, button::kZL},
    {SDL_BUTTON_RMASK, button::kZR},
}};

std::int32_t Stick(double value) {
    return static_cast<std::int32_t>(std::lround(std::clamp(value, -1.0, 1.0) * kStickEdge));
}

}  // namespace

Pad MapInput(const HostInput& input) {
    const auto held = [&](SDL_Scancode key) {
        const auto index = static_cast<std::size_t>(key);
        return index < input.keys.size() && input.keys[index] != 0;
    };
    Pad pad;
    for (const auto& [key, bit] : kKeys) {
        if (held(key)) {
            pad.buttons |= bit;
        }
    }
    for (const auto& [mask, bit] : kMouseButtons) {
        if ((input.mouse_buttons & mask) != 0) {
            pad.buttons |= bit;
        }
    }
    // The left stick: to its edge (on the circle for diagonals), or a part of the way with Z held.
    double x = (held(SDL_SCANCODE_D) ? 1.0 : 0.0) - (held(SDL_SCANCODE_A) ? 1.0 : 0.0);
    double y = (held(SDL_SCANCODE_W) ? 1.0 : 0.0) - (held(SDL_SCANCODE_S) ? 1.0 : 0.0);
    if (x != 0.0 && y != 0.0) {
        x /= std::numbers::sqrt2;
        y /= std::numbers::sqrt2;
    }
    const double reach = held(SDL_SCANCODE_Z) ? kSlowWalk : 1.0;
    pad.stick_l_x = Stick(x * reach);
    pad.stick_l_y = Stick(y * reach);
    // The right stick: as far as the mouse's speed goes, up when it moves up.
    pad.stick_r_x = Stick(input.mouse_dx / kMouseFullSpeed);
    pad.stick_r_y = Stick(-input.mouse_dy / kMouseFullSpeed);
    return pad;
}

}  // namespace biwa::window
