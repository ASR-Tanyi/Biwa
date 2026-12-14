// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "biwa/core/error.h"

// The game's window on the host (SDL 2): what the GPU presents to, and the keyboard and mouse the
// runtime reads as player 1's controller (docs/design/05-runtime-os.md, "Window and input").

namespace biwa::window {

// A controller's state as the console's hid has it: HidNpadButton bits and the sticks' positions
// (-0x7FFF to 0x7FFF, up and right positive).
struct Pad {
    std::uint64_t buttons = 0;
    std::int32_t stick_l_x = 0;
    std::int32_t stick_l_y = 0;
    std::int32_t stick_r_x = 0;
    std::int32_t stick_r_y = 0;
    friend bool operator==(const Pad&, const Pad&) = default;
};

// HidNpadButton's bits.
namespace button {
inline constexpr std::uint64_t kA = 1U << 0;
inline constexpr std::uint64_t kB = 1U << 1;
inline constexpr std::uint64_t kX = 1U << 2;
inline constexpr std::uint64_t kY = 1U << 3;
inline constexpr std::uint64_t kStickL = 1U << 4;
inline constexpr std::uint64_t kStickR = 1U << 5;
inline constexpr std::uint64_t kL = 1U << 6;
inline constexpr std::uint64_t kR = 1U << 7;
inline constexpr std::uint64_t kZL = 1U << 8;
inline constexpr std::uint64_t kZR = 1U << 9;
inline constexpr std::uint64_t kPlus = 1U << 10;
inline constexpr std::uint64_t kMinus = 1U << 11;
inline constexpr std::uint64_t kLeft = 1U << 12;
inline constexpr std::uint64_t kUp = 1U << 13;
inline constexpr std::uint64_t kRight = 1U << 14;
inline constexpr std::uint64_t kDown = 1U << 15;
}  // namespace button

// The host's input that makes a pad: the keys held (SDL's keyboard state, indexed by scancode), the
// mouse buttons held (SDL's button mask) and the mouse's speed in pixels a second (right and down
// positive), while the window has the mouse.
struct HostInput {
    std::span<const std::uint8_t> keys{};
    std::uint32_t mouse_buttons = 0;
    double mouse_dx = 0.0;
    double mouse_dy = 0.0;
};

// The default map, by key position (scancodes): WASD the left stick (with Z held, a slow walk),
// the mouse the right stick, E A, Shift B, Space X, left click Y, F and C the sticks' clicks, Q L,
// R R, middle click ZL, right click ZR, Tab +, T -, and 1, 2, 3, X the D-pad's left, up, right and
// down.
Pad MapInput(const HostInput& input);

// How fast the mouse must move for the right stick to reach its edge, in pixels a second.
inline constexpr double kMouseFullSpeed = 800.0;
// How far the left stick goes with Z held (a slow walk), of its range.
inline constexpr double kSlowWalk = 0.4;

class Window {
   public:
    struct Options {
        std::string title = "Biwa";
        std::uint32_t width = 1280;
        std::uint32_t height = 720;
        bool vulkan = true;  // presented to with Vulkan (not for the offscreen driver tests use)
    };
    // Opens the window, on a thread of its own that handles its events from then on: F11 or
    // Alt+Enter switches between a window and borderless full screen, a click in the window gives
    // it the mouse, and Escape (or leaving the window) gives the mouse back.
    // Errc::kUnsupported when the host has no display (or SDL no Vulkan for it).
    static Result<std::unique_ptr<Window>> Open(Options options);
    ~Window();
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;
    Window(Window&&) = delete;
    Window& operator=(Window&&) = delete;

    // What a Vulkan instance needs to present to the window (VK_KHR_surface and the system's).
    [[nodiscard]] std::vector<std::string> vulkan_instance_extensions() const;
    // The window's Vulkan surface for `instance` (a VkInstance): the VkSurfaceKHR, as a number.
    Result<std::uint64_t> CreateSurface(void* instance) const;
    // Its size in pixels now (0 x 0 while minimized).
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> size() const;
    // Player 1's controller now, from the keyboard and mouse (MapInput), updated 120 times a second.
    [[nodiscard]] Pad pad() const;
    // Whether the user closed it.
    [[nodiscard]] bool closed() const;

    struct Impl;

   private:
    explicit Window(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace biwa::window
