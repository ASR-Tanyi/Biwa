// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "biwa/core/error.h"

namespace biwa::cli {

// A Windows resource file (.res, as a resource compiler writes it) whose one icon is the picture in
// `jpeg` (a game's icon) at the sizes Windows shows: linked into a program, the icon of its file
// and of its windows.
Result<std::vector<std::byte>> IconResource(std::span<const std::byte> jpeg);

}  // namespace biwa::cli
