// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <SDL.h>

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

#include "biwa/window/input.h"
#include "biwa/window/window.h"

namespace biwa::window {

// Starts SDL's game controller subsystem on the calling thread (the one that handles the events),
// with the face buttons named by position on every controller and controllers read while another
// application has the focus. False when it cannot.
bool StartGamepads();
void StopGamepads();

// The game controllers connected, in the order they were, opened as they come and closed as they
// go. The thread that started the subsystem's.
class Gamepads {
   public:
    Gamepads() = default;
    ~Gamepads();
    Gamepads(const Gamepads&) = delete;
    Gamepads& operator=(const Gamepads&) = delete;
    Gamepads(Gamepads&&) = delete;
    Gamepads& operator=(Gamepads&&) = delete;

    // Takes a controller's arrival or departure; false for any other event.
    bool Handle(const SDL_Event& event);
    [[nodiscard]] std::size_t size() const { return pads_.size(); }
    [[nodiscard]] std::vector<std::string> guids() const;
    [[nodiscard]] std::vector<PadInfo> info() const;
    [[nodiscard]] PadState state(std::size_t index) const;
    // Has a controller shake so (as strongly as this from 0 to 1) until told otherwise.
    void Shake(std::size_t index, const Rumble& rumble);
    // The index of the controller with SDL's instance ID `id`, or size() for none.
    [[nodiscard]] std::size_t IndexOf(SDL_JoystickID id) const;

   private:
    struct Open {
        SDL_GameController* controller = nullptr;
        SDL_JoystickID id = -1;
        PadInfo info;
        Rumble rumble{};  // as told last, and when
        std::chrono::steady_clock::time_point told{};
    };
    std::vector<Open> pads_;
};

}  // namespace biwa::window
