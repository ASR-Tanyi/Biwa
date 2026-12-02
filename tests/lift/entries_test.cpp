// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/entries.h"

#include <gtest/gtest.h>

#include <vector>

namespace {

using biwa::lift::Entry;
using biwa::lift::EntrySource;
using biwa::lift::Module;

TEST(EntriesTest, SeedsFromTheModulesTablesMostTrustedFirst) {
    Module module;
    module.text = {0, 0x1000};
    module.rodata = {0x1000, 0x2000};
    module.symbols = {
        {},
        {.name = "f", .value = 0x100, .type = biwa::lift::kSymbolFunction, .binding = 1, .defined = true},
        {.name = "object", .value = 0x1800, .type = 1, .binding = 1, .defined = true},
        {.name = "imported", .type = biwa::lift::kSymbolFunction, .binding = 1},
        {.name = "g", .value = 0x300, .type = biwa::lift::kSymbolFunction, .binding = 1, .defined = true},
        {.name = "outside", .value = 0x1000, .type = biwa::lift::kSymbolFunction, .binding = 1, .defined = true},
        {.name = "memcpy", .value = 0x600, .type = biwa::lift::kSymbolNoType, .binding = 1, .defined = true},
        {.name = "$x", .value = 0x700, .type = biwa::lift::kSymbolNoType, .binding = 0, .defined = true},
    };
    module.fdes = {{0x100, 0x10, 0}, {0x200, 0x10, 0}, {0x400, 0x10, 0}};
    module.relocations = {
        {0x2000, biwa::lift::kRelocRelative, 0, 0x200},   // an FDE start already
        {0x2008, biwa::lift::kRelocRelative, 0, 0x500},   // new
        {0x2010, biwa::lift::kRelocRelative, 0, 0x1800},  // .rodata
        {0x2018, biwa::lift::kRelocRelative, 0, 0x502},   // not aligned
        {0x2020, biwa::lift::kRelocAbs64, 4, 8},          // g + 8
        {0x2028, biwa::lift::kRelocGlobDat, 3, 0},        // imported
        {0x2030, biwa::lift::kRelocJumpSlot, 1, 0},       // f, a symbol already
    };
    const std::vector<Entry> expected = {
        {0, EntrySource::kModuleEntry, 0},
        {0x100, EntrySource::kSymbol, 1},
        {0x200, EntrySource::kFde, 1},
        {0x300, EntrySource::kSymbol, 4},
        {0x308, EntrySource::kRelocation, 0x2020},
        {0x400, EntrySource::kFde, 2},
        {0x500, EntrySource::kRelocation, 0x2008},
        {0x600, EntrySource::kSymbol, 6},  // assembly: no type, exported
    };
    EXPECT_EQ(biwa::lift::SeedEntries(module), expected);
}

TEST(EntriesTest, NamesSources) {
    EXPECT_EQ(biwa::lift::EntrySourceName(EntrySource::kModuleEntry), "module entry");
    EXPECT_EQ(biwa::lift::EntrySourceName(EntrySource::kFde), "FDE");
    EXPECT_EQ(biwa::lift::EntrySourceName(EntrySource::kProfile), "profile");
    EXPECT_EQ(biwa::lift::EntrySourceName(EntrySource::kTakeover), "takeover");
}

}  // namespace
