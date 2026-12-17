// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <filesystem>
#include <optional>

#include "biwa/core/error.h"

// The key-map editor: a window with a picture of a controller, where each of the console's controls
// is clicked to bind a new input to it, change one or remove one, for each of eight players, and the
// key map saved for every game or for one, or to and from any file
// (docs/design/08-audio-input-media.md, "Input").

namespace biwa::window {

// The key map's files: the global one (GlobalInputConfigPath) and the game's (<work>/input.json),
// either of which may be missing.
struct InputFiles {
    std::optional<std::filesystem::path> global;
    std::optional<std::filesystem::path> game;
};

// Runs the editor in a window of its own until it is closed, on the calling thread, which must be
// the process's main thread on hosts that want it (`biwa input`). Errc::kUnsupported when the host
// has no display.
Status RunInputEditor(const InputFiles& files);

}  // namespace biwa::window
