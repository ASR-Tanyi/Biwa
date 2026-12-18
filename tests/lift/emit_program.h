// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// A small module for the emitter's tests: functions that call, tail-call and return in every way
// the emitter writes (see emit_program.cpp), at a fixed guest address.

#pragma once

#include <cstdint>
#include <vector>

#include "biwa/lift/emit.h"
#include "biwa/lift/entries.h"
#include "biwa/lift/module.h"

namespace biwa::test {

inline constexpr std::uint64_t kProgramBase = 0x70000000;
inline constexpr std::uint64_t kProgramSize = 0x3000;

// The functions, from the base.
inline constexpr std::uint64_t kMain = 0x000;        // calls most of the others, then tail-calls kTail
inline constexpr std::uint64_t kSquare = 0x100;      // x0 *= x0
inline constexpr std::uint64_t kTable = 0x200;       // a jump table on w0 (0..3), 0 above
inline constexpr std::uint64_t kJumper = 0x300;      // RET X1 to a label that is no function: dispatch
inline constexpr std::uint64_t kTaken = 0x400;       // taken over by test_takeover (x0 += 7)
inline constexpr std::uint64_t kHooked = 0x500;      // test_hook (x0 *= 2) before its second instruction
inline constexpr std::uint64_t kFpcr = 0x600;        // x0 / 3.0 rounded upwards, as bits: MSR FPCR mid-block
inline constexpr std::uint64_t kTail = 0x700;        // x0 += 3
inline constexpr std::uint64_t kOutOfRange = 0x800;  // a BL at the end of its FDE, then on to kAfter
inline constexpr std::uint64_t kAfter = 0x808;
inline constexpr std::uint64_t kTailTaken = 0x900;      // a tail call to the takeover
inline constexpr std::uint64_t kCallsImports = 0xB00;   // through PLT stubs: resolved, not, and bound wrongly
inline constexpr std::uint64_t kCallsIndirect = 0xC00;  // BLR
inline constexpr std::uint64_t kBreaks = 0xD00;         // BRK #7
inline constexpr std::uint64_t kUndefined = 0xD40;      // a word that is no instruction
inline constexpr std::uint64_t kAddsThree = 0xE00;      // x0 += 1, x0 += 2
inline constexpr std::uint64_t kFromCoverage = 0xE0C;   // in kAddsThree's FDE: x0 += 10, then back to its x0 += 2
inline constexpr std::uint64_t kMaskedTable = 0xE20;    // w0 & 3 through kTableBytes: 1 + (w0 & 3), no CMP
inline constexpr std::uint64_t kSumOfSquares = 0xF00;   // 1 + 4 + ... + x0^2, x19 and x20 kept across BL square
inline constexpr std::uint64_t kFlagsAcrossBr = 0xF80;  // CMP x0, #5, then BR to code with no function: CSET EQ

inline constexpr std::uint64_t kHook = 0x504;
inline constexpr std::uint64_t kTableBytes = 0x1000;      // kTable's entries
inline constexpr std::uint64_t kResolvedSlot = 0x2018;    // the GOT slot of the resolved import: kSquare
inline constexpr std::uint64_t kUnresolvedSlot = 0x2020;  // of the unresolved one: kTail
inline constexpr std::uint64_t kMisboundSlot = 0x2028;    // kTail, though the build bound it to kSquare

lift::Module Program();
std::vector<lift::Entry> ProgramSeeds();
// Strict or fast, phase 2 (registers in locals) or phase 1 (strict_state), with names that tell them
// apart.
lift::EmitOptions ProgramOptions(bool fast, bool strict_state = true);

}  // namespace biwa::test
