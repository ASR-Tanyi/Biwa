// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <functional>

// What must be done before a game's process ends with std::_Exit, which runs no destructors: the
// GPU's caches written, say. Set while a game runs; every path that ends the process runs it first.

namespace biwa::rt {

void SetBeforeExit(std::function<void()> hook);
// Runs the hook (once, whichever thread gets here first; the others wait for it).
void BeforeExit();

}  // namespace biwa::rt
