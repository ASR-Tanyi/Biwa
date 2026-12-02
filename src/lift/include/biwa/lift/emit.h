// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <map>
#include <string>

#include "biwa/lift/functions.h"
#include "biwa/lift/module.h"

namespace biwa::lift {

// How a module's functions are written as C. Every address is the guest's: the module's base
// plus the analysis's offset.
struct EmitOptions {
    std::uint64_t base = 0;                          // where the module is in the guest's address space
    bool fast_fp = true;                             // the FP fast path (biwa/a64/a64_fast.h); false: strict_fp
    std::string prefix = "f_";                       // of a lifted function's name, before its address
    std::string table = "biwa_functions";            // the function table (and `<table>_count`)
    std::map<std::uint64_t, std::string> takeovers;  // a function replaced by a host one
    std::map<std::uint64_t, std::string> hooks;      // a host function called before an instruction
    std::map<std::uint64_t, std::uint64_t> imports;  // a GOT slot and the function its symbol resolves to
};

struct Emitted {
    std::string declarations;  // the prototypes of the lifted functions, takeovers and hooks
    std::string code;          // one C17 file: the declarations, the functions and their table
};

// "<prefix><address as 16 hex digits>".
std::string FunctionName(std::uint64_t address, const EmitOptions& options);

// The C of the analysed functions (docs/design/04-cpu-recompiler.md, "Generated C"): one function
// per entry, each block a label where something branches to it, each instruction lowered by
// a64::CallWriter. B, B.cond and the others go to a label or tail-call a function; BL calls one;
// BR is a switch over its jump table's targets, a tail call to an import, or dispatch; RET returns
// when its target is `ret` and goes through dispatch otherwise. Code that runs on past its block
// (after a call that does not return) goes through dispatch too, never into the next label.
Emitted Emit(const Module& module, const Analysis& analysis, const EmitOptions& options);

}  // namespace biwa::lift
