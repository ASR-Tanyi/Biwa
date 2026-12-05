// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/lift/module.h"
#include "biwa/lift/port.h"

namespace biwa::lift {

// What the build knows across modules before it emits any: where each module lies, what rtld will
// bind each GOT slot to, and which guest functions a port replaces (docs/design/04-cpu-recompiler.md,
// "Calls between modules").

// The code region: the start of the guest window, where the modules lie in load order, one after
// another on page boundaries, as Horizon's loader places them (docs/design/05-runtime-os.md,
// "Guest address space").
inline constexpr std::uint64_t kCodeBase = 0x10'0000'0000;
inline constexpr std::uint64_t kModuleAlignment = 0x1000;

struct PlacedModule {
    std::string name;
    const Module* module = nullptr;
    std::uint64_t base = 0;
    std::uint64_t size = 0;  // whole pages: Module::memory_size (or the image and .bss, if more)
};

struct Linked {
    std::vector<PlacedModule> modules;  // in load order
    // GOT slot -> the guest address rtld will write there, for JUMP_SLOT and GLOB_DAT relocations
    // of symbols some module exports.
    std::map<std::uint64_t, std::uint64_t> slots;
    // Guest address -> the host function that takes it over: the port's takeovers by address, every
    // module's export of a symbol the port takes over, and every export of a symbol the runtime
    // takes over in every port (nvnBootstrapLoader) unless the port takes it over itself.
    std::map<std::uint64_t, std::string> takeovers;
};

// Places the modules (name -> module; names from ModuleNames()) and resolves their imports as
// rtld does: a symbol binds to the first module in load order that exports it with STB_GLOBAL,
// else to the first that exports it with STB_WEAK; STB_LOCAL symbols are never exported. The
// guard lifted code puts around these bindings (dispatch through the slot when it holds anything
// else) keeps a wrong guess correct, only slower. A takeover's symbol that no module exports, or
// a takeover in a module that is absent, is Errc::kInvalidArgument.
Result<Linked> Link(const std::map<std::string, const Module*>& modules, const Port& port);

}  // namespace biwa::lift
