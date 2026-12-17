// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "gamepads.h"

#include <SDL.h>

#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace biwa::window {

bool StartGamepads() {
    // SDL names a Nintendo controller's face buttons by their labels unless told not to: by
    // position, the bottom one is SDL's A on every controller.
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    return SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) == 0;
}

void StopGamepads() { SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER); }

Gamepads::~Gamepads() {
    for (const Open& pad : pads_) {
        SDL_GameControllerClose(pad.controller);
    }
}

bool Gamepads::Handle(const SDL_Event& event) {
    if (event.type == SDL_CONTROLLERDEVICEADDED) {
        SDL_GameController* const controller = SDL_GameControllerOpen(event.cdevice.which);
        if (controller == nullptr) {
            return true;
        }
        const SDL_JoystickID id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller));
        if (IndexOf(id) != pads_.size()) {  // SDL tells of a controller more than once at the start
            SDL_GameControllerClose(controller);
            return true;
        }
        std::array<char, 33> guid{};
        SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(SDL_GameControllerGetJoystick(controller)), guid.data(),
                                  static_cast<int>(guid.size()));
        const char* const name = SDL_GameControllerName(controller);
        pads_.push_back({.controller = controller,
                         .id = id,
                         .info = {.name = name != nullptr ? name : "Game controller", .guid = guid.data()}});
        return true;
    }
    if (event.type == SDL_CONTROLLERDEVICEREMOVED) {
        if (const std::size_t index = IndexOf(event.cdevice.which); index != pads_.size()) {
            SDL_GameControllerClose(pads_[index].controller);
            pads_.erase(pads_.begin() + static_cast<std::ptrdiff_t>(index));
        }
        return true;
    }
    return false;
}

std::vector<std::string> Gamepads::guids() const {
    std::vector<std::string> all;
    all.reserve(pads_.size());
    for (const Open& pad : pads_) {
        all.push_back(pad.info.guid);
    }
    return all;
}

std::vector<PadInfo> Gamepads::info() const {
    std::vector<PadInfo> all;
    all.reserve(pads_.size());
    for (const Open& pad : pads_) {
        all.push_back(pad.info);
    }
    return all;
}

PadState Gamepads::state(std::size_t index) const {
    PadState state;
    SDL_GameController* const controller = pads_.at(index).controller;
    for (std::size_t i = 0; i < kPadButtonCount; ++i) {
        state.buttons.at(i) = SDL_GameControllerGetButton(controller, static_cast<SDL_GameControllerButton>(i)) != 0;
    }
    for (std::size_t i = 0; i < kPadAxisCount; ++i) {
        state.axes.at(i) = SDL_GameControllerGetAxis(controller, static_cast<SDL_GameControllerAxis>(i));
    }
    return state;
}

std::size_t Gamepads::IndexOf(SDL_JoystickID id) const {
    std::size_t index = 0;
    while (index < pads_.size() && pads_[index].id != id) {
        ++index;
    }
    return index;
}

}  // namespace biwa::window
