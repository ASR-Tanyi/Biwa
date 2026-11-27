// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/nx/nso.h"

namespace biwa::lift {

// A half-open range of offsets from the module's base.
struct Range {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;

    [[nodiscard]] bool Contains(std::uint64_t offset) const { return offset >= begin && offset < end; }
    [[nodiscard]] std::uint64_t Size() const { return end - begin; }
};

// ELF symbol types and bindings the analysis looks at.
inline constexpr std::uint8_t kSymbolFunction = 2;  // STT_FUNC
inline constexpr std::uint8_t kBindingLocal = 0;    // STB_LOCAL

// A dynamic symbol (.dynsym).
struct Symbol {
    std::string name;
    std::uint64_t value = 0;  // offset from the module's base when defined
    std::uint64_t size = 0;
    std::uint8_t type = 0;     // STT_*
    std::uint8_t binding = 0;  // STB_*
    bool defined = false;      // false: imported from another module
};

// AArch64 relocation types.
inline constexpr std::uint32_t kRelocAbs64 = 257;      // R_AARCH64_ABS64
inline constexpr std::uint32_t kRelocGlobDat = 1025;   // R_AARCH64_GLOB_DAT
inline constexpr std::uint32_t kRelocJumpSlot = 1026;  // R_AARCH64_JUMP_SLOT
inline constexpr std::uint32_t kRelocRelative = 1027;  // R_AARCH64_RELATIVE

// A dynamic relocation. RELR entries become kRelocRelative with the addend read from the image.
struct Relocation {
    std::uint64_t offset = 0;  // the place, from the module's base
    std::uint32_t type = 0;
    std::uint32_t symbol = 0;  // index into Module::symbols; 0 for none
    std::int64_t addend = 0;

    bool operator==(const Relocation&) const = default;
};

// A module as the analysis sees it: the memory image of an NSO with its segments, dynamic symbols
// and relocations (docs/design/04-cpu-recompiler.md, "Analysis: finding functions"). Offsets
// count from the module's base; the image starts there.
struct Module {
    std::array<std::uint8_t, 0x20> build_id{};
    std::vector<std::byte> image;
    Range text;
    Range rodata;
    Range data;
    Range bss;
    std::uint64_t dynamic = 0;            // .dynamic
    std::vector<Symbol> symbols;          // .dynsym, the null symbol first
    std::vector<Relocation> relocations;  // DT_RELA, DT_RELR, then DT_JMPREL (the PLT's)
};

// Reads the module's layout, .dynamic, symbols and relocations. Errc::kCorrupt when MOD0, the
// dynamic section or a table it points to is missing, out of the image or malformed;
// Errc::kUnsupported for REL (not RELA) relocations.
Result<Module> LoadModule(nx::Nso nso);

}  // namespace biwa::lift
