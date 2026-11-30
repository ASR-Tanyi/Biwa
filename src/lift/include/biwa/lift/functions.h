// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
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
    kIndirect,     // BR: a jump table or an indirect tail call
    kTrap,         // BRK, or a word that is not an instruction Biwa runs (raises an exception)
    kOutOfRange,   // falls off the end of its FDE or of .text (after a call that does not return)
};

struct Block {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;  // one past the last instruction
    BlockExit exit = BlockExit::kFallthrough;
    std::uint64_t target = 0;  // for kBranch, kConditional and kTailCall

    bool operator==(const Block&) const = default;
};

struct Function {
    std::uint64_t entry = 0;
    std::vector<Block> blocks;         // by address; code shared with other functions is in each
    std::vector<std::uint64_t> calls;  // BL targets, sorted, without repeats
};

struct Analysis {
    std::vector<Entry> entries;       // the seeds and every entry the descent found, by address
    std::vector<Function> functions;  // one per entry, in the same order
    std::vector<Entry> rejected;      // entries whose first word is not an instruction
};

// Recursive descent from `seeds` (docs/design/04-cpu-recompiler.md, "Analysis: finding
// functions"). BL targets, the targets of B out of the branch's FDE, and ADR / ADRP + ADD
// constants in .text outside every FDE (or at an FDE's start) become entries too. A B out of its FDE, or to an entry
// that starts an FDE (or has none), is a tail call; conditional branches stay in the function. A block also ends where
// its FDE ends, so code after a call that does not return is not followed into the next function.
Analysis Analyze(const Module& module, const std::vector<Entry>& seeds);

}  // namespace biwa::lift
