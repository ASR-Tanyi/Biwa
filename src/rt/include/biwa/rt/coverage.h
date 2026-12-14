// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <filesystem>
#include <ostream>
#include <span>
#include <vector>

#include "biwa/a64/lifted.h"
#include "biwa/core/error.h"

// Coverage (docs/design/04-cpu-recompiler.md, "Interpreter and coverage"): every address where the
// interpreter starts running code the function table has none for. Written to
// coverage/<module>.tsv as offsets from the module's base, which `biwa build` reads as entries, so
// the slow path shrinks with every run.

namespace biwa::rt {

// Called by dispatch when the interpreter starts at `address`. Thread-safe.
void RecordInterpreterStart(std::uint64_t address);

// The addresses recorded so far, by all threads, sorted, without repeats.
std::vector<std::uint64_t> InterpreterStarts();
void ClearInterpreterStarts();

// Adds the recorded addresses to <dir>/<module>.tsv for the module each lies in, keeping the
// offsets the file already has (sorted, without repeats); a module with none gets no file.
// Addresses in no module are left out.
Status WriteCoverage(const std::filesystem::path& dir, std::span<const BiwaModule> modules);

// From now on, an address recorded for the first time is added to <dir>/<module>.tsv at once
// (WriteCoverage), so a run that ends in any way (a stop, svcExitProcess, a kill) leaves what it
// found for the next `biwa build`, and `log` (if any) gets a line naming it. A write that fails is
// said once on `log`, and the run goes on. Until StopWritingCoverage.
void WriteCoverageAsFound(const std::filesystem::path& dir, std::span<const BiwaModule> modules, std::ostream* log);
void StopWritingCoverage();

// The offsets of a coverage file: one hex number ("0x1234") a line, trailing blanks and CRs aside;
// empty lines and lines starting with '#' are skipped. Anything else is Errc::kCorrupt naming the line.
Result<std::vector<std::uint64_t>> ReadCoverage(const std::filesystem::path& file);

}  // namespace biwa::rt
