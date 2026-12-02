// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/lift/functions.h"
#include "biwa/lift/module.h"

namespace biwa::lift {

// How a module's functions are written as C. Every address is the guest's: the module's base
// plus the analysis's offset.
struct EmitOptions {
    std::uint64_t base = 0;                          // where the module is in the guest's address space
    bool fast_fp = true;                             // the FP fast path (biwa/a64/a64_fast.h); false: strict_fp
    std::string prefix = "f_";                       // of a lifted function's name, before its address
    std::string table = "biwa_functions";            // the function table (and `<table>_count`), for Emit
    std::map<std::uint64_t, std::string> takeovers;  // a function replaced by a host one
    std::map<std::uint64_t, std::string> hooks;      // a host function called before an instruction
    std::map<std::uint64_t, std::uint64_t> imports;  // a GOT slot and what rtld binds it to (Link)
    std::set<std::uint64_t> functions;               // lifted functions of other modules, to call directly
};

// One function's C, and the host functions it names.
struct EmittedFunction {
    std::uint64_t address = 0;
    std::string code;
    std::set<std::string> calls;  // lifted functions and takeovers, itself included: void f(BiwaCpu*, uint64_t)
    std::set<std::string> hooks;  // void f(BiwaCpu*)
};

// "<prefix><address as 16 hex digits>".
std::string FunctionName(std::uint64_t address, const EmitOptions& options);

// The C of the analysed functions but those taken over, in address order (docs/design/04-cpu-recompiler.md,
// "Generated C"): one function per entry, each block a label where something branches to it, each
// instruction lowered by a64::CallWriter. B, B.cond and the others go to a label or tail-call a
// function; BL calls one; BR is a switch over its jump table's targets, a tail call to an import
// guarded by the slot's value (dispatch through the slot when rtld bound it otherwise), or
// dispatch; RET returns when its target is `ret` and goes through dispatch otherwise. Code that
// runs on past its block (after a call that does not return) goes through dispatch too, never
// into the next label.
std::vector<EmittedFunction> EmitFunctions(const Module& module, const Analysis& analysis, const EmitOptions& options);

// A C file of `functions`: the headers and macros lowered code needs (for options.fast_fp), the
// prototypes of only what they name, and the functions. So a change elsewhere changes the file
// only when it changes what these functions call.
std::string EmitFile(const std::vector<const EmittedFunction*>& functions, const EmitOptions& options);

// The function table (guest address -> host function) as a C file of its own: the prototypes and
// `const BiwaLiftedFunction <table>[]`, sorted, with `<table>_count`.
std::string EmitTable(const std::map<std::uint64_t, std::string>& functions, std::string_view table);

// This module's entries of the function table: its lifted functions, and the takeovers.
std::map<std::uint64_t, std::string> TableEntries(const Analysis& analysis, const EmitOptions& options);

// One file of everything: EmitFile of every function, the takeovers' prototypes and the table.
std::string Emit(const Module& module, const Analysis& analysis, const EmitOptions& options);

}  // namespace biwa::lift
