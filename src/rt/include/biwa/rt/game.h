// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <ostream>
#include <span>
#include <string_view>

#include "biwa/a64/lifted.h"
#include "biwa/rt/dispatch.h"

// The game executable's start (docs/design/05-runtime-os.md, "Loader and boot").

namespace biwa::rt {

// What biwa build puts into the executable (biwa/a64/lifted.h, "The game executable's tables").
struct GameTables {
    std::span<const BiwaModule> modules;
    Code code;
    std::span<const BiwaPatch> patches;
    std::span<const BiwaSymbol> symbols;              // for reports
    std::span<const BiwaLiftedFunction> takeovers{};  // of code.functions; what runs under --interp
    std::string_view name{};                          // the game's, for its window
};

// Runs the game: `args` are the executable's arguments, `[--interp] <work>`. Reads the work
// folder's npdm.json and modules, maps the modules (LoadModules), installs NVN, registers the
// function table (with --interp only the takeovers: everything else runs on the interpreter),
// starts the main thread at rtld's entry and runs it until the game ends its process. Returns the
// exit code: 0 when the game called svcExitProcess, or when the main thread called svcExitThread
// and every other thread has ended; the low byte of w0 when the first module's entry returned
// (homebrew test programs do); 2 when the game could not start and 3 when it stopped, after
// printing why to `err`. Threads still running then end with the process (std::_Exit), as
// Horizon ends them.
int RunGame(const GameTables& tables, std::span<const std::string_view> args, std::ostream& err);

}  // namespace biwa::rt

// biwa_run_game (biwa/a64/lifted.h) is RunGame with a game executable's tables, name and arguments.
