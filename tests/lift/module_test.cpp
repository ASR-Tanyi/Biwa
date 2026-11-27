// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/module.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using biwa::Errc;
using biwa::lift::Module;
using biwa::lift::Relocation;

// Where the hand-built module keeps things: .text at 0, .rodata at 0x1000 (the tables), .data
// at 0x2000 (.dynamic, then the places relocations patch), .bss after.
constexpr std::uint64_t kSymbols = 0x1000;
constexpr std::uint64_t kStrings = 0x1100;
constexpr std::uint64_t kHash = 0x1200;
constexpr std::uint64_t kGnuHash = 0x1300;
constexpr std::uint64_t kRela = 0x1400;
constexpr std::uint64_t kPlt = 0x1500;
constexpr std::uint64_t kRelr = 0x1600;
constexpr std::uint64_t kDynamic = 0x2000;
constexpr std::uint64_t kPlaces = 0x2100;
constexpr std::string_view kNames("\0main\0imported\0", 15);

// A module with two symbols (main, defined, and imported), RELA, RELR and PLT relocations, and a
// dynamic section the tests edit before loading.
class ModuleBuilder {
   public:
    ModuleBuilder() {
        nso_.image.resize(0x3000);
        nso_.segments[0] = {.memory_offset = 0, .size = 0x1000};
        nso_.segments[1] = {.memory_offset = 0x1000, .size = 0x1000};
        nso_.segments[2] = {.memory_offset = 0x2000, .size = 0x1000};
        nso_.bss_size = 0x800;
        nso_.mod0 = biwa::nx::Mod0{.offset = 8, .dynamic = kDynamic, .bss_start = 0x3000, .bss_end = 0x3800};
        nso_.build_id[0] = 0xAB;
        Symbol(1, 1, 0x12, 1, 0x100, 0x20);  // main: global function in .text
        Symbol(2, 6, 0x12, 0, 0, 0);         // imported: undefined
        std::memcpy(&nso_.image[kStrings], kNames.data(), kNames.size());
        Put<std::uint32_t>(kHash, 1);               // nbucket
        Put<std::uint32_t>(kHash + 4, 3);           // nchain: the symbol count
        Rela(kRela, kPlaces, 1027, 0, 0x40);        // RELATIVE
        Rela(kRela + 24, kPlaces + 8, 257, 1, 4);   // ABS64 main + 4
        Rela(kPlt, kPlaces + 0x10, 1026, 2, 0);     // JUMP_SLOT imported
        Put<std::uint64_t>(kRelr, kPlaces + 0x20);  // a place
        Put<std::uint64_t>(kRelr + 8, 0b1011);      // a bitmap: the next place and the one after it
        Put<std::uint64_t>(kPlaces + 0x20, 0x111);
        Put<std::uint64_t>(kPlaces + 0x28, 0x222);
        Put<std::uint64_t>(kPlaces + 0x38, 0x333);
        dynamic_ = {{5, kStrings}, {10, kNames.size()}, {6, kSymbols}, {11, 24}, {4, kHash},  {7, kRela}, {8, 48},
                    {9, 24},       {23, kPlt},          {2, 24},       {20, 7},  {36, kRelr}, {35, 16},   {37, 8}};
    }

    template <class T>
    void Put(std::uint64_t offset, T value) {
        std::memcpy(&nso_.image[offset], &value, sizeof(T));
    }

    // Sets a tag's value, adding the tag if it is not there yet; Remove drops it.
    void Set(std::uint64_t tag, std::uint64_t value) {
        for (auto& [t, v] : dynamic_) {
            if (t == tag) {
                v = value;
                return;
            }
        }
        dynamic_.emplace_back(tag, value);
    }
    void Remove(std::uint64_t tag) {
        std::erase_if(dynamic_, [&](const auto& entry) { return entry.first == tag; });
    }

    biwa::nx::Nso& nso() { return nso_; }

    biwa::Result<Module> Load() {
        std::uint64_t at = kDynamic;
        for (const auto& [tag, value] : dynamic_) {
            Put(at, tag);
            Put(at + 8, value);
            at += 16;
        }
        Put<std::uint64_t>(at, 0);  // DT_NULL
        return biwa::lift::LoadModule(nso_);
    }

   private:
    void Symbol(std::uint64_t index, std::uint32_t name, std::uint8_t info, std::uint16_t section, std::uint64_t value,
                std::uint64_t size) {
        const std::uint64_t at = kSymbols + index * 24;
        Put(at, name);
        Put(at + 4, info);
        Put(at + 6, section);
        Put(at + 8, value);
        Put(at + 16, size);
    }

    void Rela(std::uint64_t at, std::uint64_t place, std::uint32_t type, std::uint32_t symbol, std::int64_t addend) {
        Put(at, place);
        Put(at + 8, (std::uint64_t{symbol} << 32) | type);
        Put(at + 16, addend);
    }

    biwa::nx::Nso nso_;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> dynamic_;
};

TEST(ModuleTest, ReadsTheLayoutSymbolsAndRelocations) {
    ModuleBuilder builder;
    const auto module = builder.Load();
    ASSERT_TRUE(module.has_value()) << module.error();
    EXPECT_EQ(module->build_id[0], 0xAB);
    EXPECT_EQ(module->text.end, 0x1000u);
    EXPECT_EQ(module->rodata.begin, 0x1000u);
    EXPECT_EQ(module->data.end, 0x3000u);
    EXPECT_EQ(module->bss.begin, 0x3000u);
    EXPECT_EQ(module->bss.end, 0x3800u);
    EXPECT_EQ(module->dynamic, kDynamic);
    EXPECT_EQ(module->image.size(), 0x3000u);
    ASSERT_EQ(module->symbols.size(), 3u);
    EXPECT_EQ(module->symbols[0].name, "");
    EXPECT_FALSE(module->symbols[0].defined);
    EXPECT_EQ(module->symbols[1].name, "main");
    EXPECT_TRUE(module->symbols[1].defined);
    EXPECT_EQ(module->symbols[1].type, biwa::lift::kSymbolFunction);
    EXPECT_EQ(module->symbols[1].binding, 1);
    EXPECT_EQ(module->symbols[1].value, 0x100u);
    EXPECT_EQ(module->symbols[1].size, 0x20u);
    EXPECT_EQ(module->symbols[2].name, "imported");
    EXPECT_FALSE(module->symbols[2].defined);
    const std::vector<Relocation> expected = {
        {kPlaces, biwa::lift::kRelocRelative, 0, 0x40},         {kPlaces + 8, biwa::lift::kRelocAbs64, 1, 4},
        {kPlaces + 0x20, biwa::lift::kRelocRelative, 0, 0x111},  // RELR, addends from the image
        {kPlaces + 0x28, biwa::lift::kRelocRelative, 0, 0x222}, {kPlaces + 0x38, biwa::lift::kRelocRelative, 0, 0x333},
        {kPlaces + 0x10, biwa::lift::kRelocJumpSlot, 2, 0},
    };
    EXPECT_EQ(module->relocations, expected);
}

TEST(ModuleTest, CountsSymbolsWithGnuHash) {
    // One bucket starting at symbol 1; the chain ends at symbol 2 (its low bit set).
    ModuleBuilder builder;
    builder.Remove(4);
    builder.Set(0x6FFFFEF5, kGnuHash);
    builder.Put<std::uint32_t>(kGnuHash, 1);       // buckets
    builder.Put<std::uint32_t>(kGnuHash + 4, 1);   // first hashed symbol
    builder.Put<std::uint32_t>(kGnuHash + 8, 1);   // bloom words
    builder.Put<std::uint32_t>(kGnuHash + 24, 1);  // bucket 0
    builder.Put<std::uint32_t>(kGnuHash + 28, 0x1234);
    builder.Put<std::uint32_t>(kGnuHash + 32, 0x5679);
    const auto module = builder.Load();
    ASSERT_TRUE(module.has_value()) << module.error();
    EXPECT_EQ(module->symbols.size(), 3u);
}

TEST(ModuleTest, CountsSymbolsUpToTheStringsWithoutAHashTable) {
    ModuleBuilder builder;
    builder.Remove(4);
    constexpr std::uint64_t kStringsAfterSymbols = kSymbols + 0x48;  // three symbols
    builder.Set(5, kStringsAfterSymbols);
    std::memcpy(&builder.nso().image[kStringsAfterSymbols], kNames.data(), kNames.size());
    const auto module = builder.Load();
    ASSERT_TRUE(module.has_value()) << module.error();
    EXPECT_EQ(module->symbols.size(), 3u);
}

TEST(ModuleTest, RejectsWhatItCannotRead) {
    const auto load = [](auto edit) {
        ModuleBuilder builder;
        edit(builder);
        const auto module = builder.Load();
        return module ? std::optional<Errc>() : std::optional<Errc>(module.error().code());
    };
    EXPECT_EQ(load([](ModuleBuilder& b) { b.nso().mod0.reset(); }), Errc::kCorrupt);
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Set(9, 16); }), Errc::kCorrupt);       // RELA entry size
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Set(8, 0x10000); }), Errc::kCorrupt);  // RELA size
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint32_t>(kHash + 4, 1000); }), Errc::kCorrupt);
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint32_t>(kSymbols + 24, 99); }), Errc::kCorrupt);  // name
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint32_t>(kRela + 12, 3); }), Errc::kCorrupt);      // symbol
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint64_t>(kRela, 0x3800); }), Errc::kCorrupt);      // place
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint64_t>(kRelr, 0x2FFC); }), Errc::kCorrupt);
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Set(18, 16); }), Errc::kUnsupported);               // REL
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Set(20, 17); }), Errc::kUnsupported);               // PLT as REL
    EXPECT_EQ(load([](ModuleBuilder& b) { b.nso().mod0->dynamic = 0x2FF8; }), Errc::kCorrupt);  // no DT_NULL
    EXPECT_EQ(load([](ModuleBuilder&) {}), std::nullopt);
}

}  // namespace
