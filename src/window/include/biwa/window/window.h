// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/window/editor.h"
#include "biwa/window/input.h"

// The game's window on the host (SDL 2): what the GPU presents to, and the keyboard, mouse and game
// controllers the runtime reads as the players' controllers (docs/design/08-audio-input-media.md).

namespace biwa::window {

// A connected game controller: SDL's name and GUID for it.
struct PadInfo {
    std::string name;
    std::string guid;
};

// How strongly a player's controller shakes: its motor of a low frequency and the one of a high, 0 to 1.
struct Rumble {
    float low = 0.0F;
    float high = 0.0F;
    friend bool operator==(const Rumble&, const Rumble&) = default;
};

class Window {
   public:
    struct Options {
        std::string title = "Biwa";
        std::uint32_t width = 1280;
        std::uint32_t height = 720;
        bool vulkan = true;  // presented to with Vulkan (not for the offscreen driver tests use)
        InputConfig input = DefaultInputConfig();
        InputFiles input_files{};  // where the key-map editor (F1) saves
    };
    // Opens the window, on a thread of its own that handles its events from then on: F11 or
    // Alt+Enter switches between a window and borderless full screen, a click in the window gives
    // it the mouse, and Escape (or leaving the window) gives the mouse back. Game controllers are
    // read as they are connected and disconnected. F1 opens the key-map editor beside it, or closes
    // it: what it changes applies at once. The keyboard is read only while the window has it, and no
    // controller while the editor waits for an input to bind.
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
    // Each player's controller now (MapInput), worked out 120 times a second; none for a player
    // who has nothing to read (neither the keyboard, the mouse nor a connected game controller).
    [[nodiscard]] std::array<std::optional<Pad>, kPlayerCount> pads() const;
    // The game controllers connected, in the order they were.
    [[nodiscard]] std::vector<PadInfo> connected_pads() const;
    // Which inputs work which controls, from now on.
    void SetInputConfig(const InputConfig& config);
    [[nodiscard]] InputConfig input_config() const;
    // Each player's game controller shakes so from now on, if it can and the player has it on.
    void SetRumble(const std::array<Rumble, kPlayerCount>& rumble);
    // Opens the key-map editor beside it as F1 does, saying `message`, or closes it; and whether it is
    // open (or about to be).
    void OpenEditor(std::string message);
    void CloseEditor();
    [[nodiscard]] bool editor_open() const;
    // Its title, from now on.
    void SetTitle(std::string title);
    // Whether the user closed it.
    [[nodiscard]] bool closed() const;

    struct Impl;

   private:
    explicit Window(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace biwa::window
