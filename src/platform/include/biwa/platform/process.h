// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <filesystem>
#include <span>
#include <string>

#include "biwa/core/error.h"

// Starting other programs (the build's Ninja), without a shell in between: each argument reaches
// the program as it is, spaces and quotes included.

namespace biwa::platform {

// Runs `args[0]` with `args` (UTF-8; a program name without a directory is looked up on PATH) and
// waits for it: its exit code, or 128 + the signal that ended it. It writes to the caller's
// standard output and error. Errc::kIo when it cannot be started, Errc::kInvalidArgument for no
// arguments.
Result<int> RunProgram(std::span<const std::string> args);

// The running program's file.
Result<std::filesystem::path> ExecutablePath();

// The Windows command line whose arguments, split as the C runtime and CommandLineToArgvW split
// them, are `args`.
std::string WindowsCommandLine(std::span<const std::string> args);

}  // namespace biwa::platform
