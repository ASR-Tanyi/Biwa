// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

#include "biwa/lift/entries.h"
#include "biwa/lift/module.h"

namespace biwa::lift {

// How a basic block ends.
enum class BlockExit : std::uint8_t {
    kFallthrough,  // into the next block, which another branch also enters
    kBranch,       // B within the function: to `target`
    kConditional,  // B.cond, CBZ, CBNZ, TBZ, TBNZ: to `target` or the next block
    kTailCall,     // B to another function: `target`
    kReturn,       // RET
    kIndirect,     // BR that is neither of the next two: an indirect jump through dispatch
    kTrap,         // BRK, or a word that is not an instruction Biwa runs (raises an exception)
    kOutOfRange,   // falls off the end of its FDE or of .text (after a call that does not return)
    kJumpTable,    // BR through a jump table: `target` is the table (Function::jump_tables)
    kImport,       // a PLT stub's BR: a tail call to what the GOT slot at `target` holds
};

struct Block {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;  // one past the last instruction
    BlockExit exit = BlockExit::kFallthrough;
    std::uint64_t target = 0;  // for kBranch, kConditional, kTailCall, kJumpTable and kImport

    bool operator==(const Block&) const = default;
};

// A jump table found by slicing back from its BR: entry i (of `count`) is `entry_size` bytes at
// table + i * entry_size, sign- or zero-extended, and the target is base + (entry << shift).
struct JumpTable {
    std::uint64_t branch = 0;  // the BR
    std::uint64_t table = 0;
    std::uint64_t base = 0;
    unsigned entry_size = 0;
    bool is_signed = false;
    unsigned shift = 0;
    std::uint64_t count = 0;
    std::vector<std::uint64_t> targets;  // sorted, without repeats

    bool operator==(const JumpTable&) const = default;
};

struct Function {
    std::uint64_t entry = 0;
    std::vector<Block> blocks;           // by address; code shared with other functions is in each
    std::vector<std::uint64_t> calls;    // BL targets, sorted, without repeats
    std::vector<JumpTable> jump_tables;  // by branch address
    // Where code resumes other than by a return (docs/design/04-cpu-recompiler.md, "Leaving
    // functions other than by RET"): the landing pads of the function's FDE, and the instruction
    // after each BL to setjmp. Each starts a block; sorted.
    std::vector<std::uint64_t> resume_sites;
};

// Functions that return twice: a BL to one makes the next instruction a resume site.
inline constexpr std::array<std::string_view, 4> kReturnsTwice = {"setjmp", "_setjmp", "sigsetjmp", "__sigsetjmp"};

struct Analysis {
    std::vector<Entry> entries;       // the seeds and every entry the descent found, by address
    std::vector<Function> functions;  // one per entry, in the same order
    std::vector<Entry> rejected;      // entries whose first word is not an instruction
};

// What a port's profile adds to the analysis (docs/design/10-game-bring-up.md).
struct AnalysisOptions {
    std::vector<Range> ignored;          // data inside .text: never decoded, entered or run on into
    std::vector<JumpTable> jump_tables;  // tables the slice misses, by their BR; `targets` is not read
};

// Recursive descent from `seeds` (docs/design/04-cpu-recompiler.md, "Analysis: finding
// functions"). BL targets, the targets of B out of the branch's FDE, and ADR / ADRP + ADD
// constants in .text outside every FDE (or at an FDE's start) become entries too. A B out of its FDE, or to an entry
// that starts an FDE (or has none), is a tail call; conditional branches stay in the function. A block also ends where
// its FDE ends, so code after a call that does not return is not followed into the next function.
//
// Functions that return twice are the module's own (a defined symbol of one of kReturnsTwice's
// names) or imported through a PLT stub (whose GOT slot's JUMP_SLOT relocation names one).
//
// Ignored ranges are not code: an entry there is dropped, a branch there leaves the function, and
// a block that runs into one ends there. A BR with a table in `options` uses it before any other
// reading; of its targets, those in code become labels and the rest go through dispatch.
Analysis Analyze(const Module& module, const std::vector<Entry>& seeds, const AnalysisOptions& options = {});

}  // namespace biwa::lift
