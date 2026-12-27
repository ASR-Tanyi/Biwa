// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/rt/system.h"

namespace biwa::rt::services {

// The controller applet (nn::hid::ShowControllerSupport): the console's screen on which the players
// choose their controllers, opened by a game that needs more than are connected, or from its menus.

// What the game asks of it.
struct ControllerRequest {
    std::uint32_t least = 0;  // players with a controller
    std::uint32_t most = 1;
    bool single = false;  // one player, with any one of the controllers

    // Of the storages pushed: how the screen is opened (ControllerSupportArgPrivate) and what for
    // (ControllerSupportArg, of whose versions the first fields are the same). Errc::kUnsupported for the
    // applet's other screens (the strap's guide, firmware updates, key remapping).
    static Result<ControllerRequest> Read(std::span<const std::byte> opened, std::span<const std::byte> asked);
    // Whether the npads connected are enough to go on.
    [[nodiscard]] bool Enough(std::span<const std::uint32_t> connected) const;
    // What it tells the game (ControllerSupportResultInfo, then how it ended): the players, `most` at
    // most, and the first one's npad ID; that it was cancelled if they are not enough.
    [[nodiscard]] std::array<std::uint32_t, 3> Answer(std::span<const std::uint32_t> connected) const;
    // What it asks the players for, in a line.
    [[nodiscard]] std::string Text() const;
};

// Runs the applet: opens the host's screen (none without a window) and gives its answer. Opened where
// too few controllers are connected, the screen closes by itself once there are enough; opened by a
// game for its players to change theirs, it stays until they close it. `stop` ends it early.
std::array<std::uint32_t, 3> RunControllerApplet(const ControllerRequest& request,
                                                 const std::function<std::vector<std::uint32_t>()>& connected,
                                                 ControllerScreen* screen, const std::atomic<bool>& stop);

}  // namespace biwa::rt::services
