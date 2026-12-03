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
constexpr std::uint64_t kFrameHeader = 0x1700;
constexpr std::uint64_t kFrames = 0x1800;
constexpr std::uint64_t kDynamic = 0x2000;
constexpr std::uint64_t kPlaces = 0x2100;
constexpr std::string_view kNames("\0main\0imported\0", 15);

// .eh_frame: a CIE for functions without exception tables ("zR"), one for those with them ("zPLR",
// the personality through a GOT slot), and an FDE of each kind; pointers are pc-relative 32-bit
// (0x1B). Entries are padded to four bytes.
struct Frames {
    std::vector<std::uint8_t> bytes;
    std::uint64_t plain_cie = 0;
    std::uint64_t lsda_cie = 0;
    std::uint64_t plain_fde = 0;
    std::uint64_t lsda_fde = 0;
};

// `target - base` as a 32-bit two's-complement value.
std::uint32_t Relative(std::uint64_t target, std::uint64_t base) { return static_cast<std::uint32_t>(target - base); }

void Append32(std::vector<std::uint8_t>& out, std::uint64_t value) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    }
}

// Appends an entry (length, then `body`, padded) and returns its offset in the image.
std::uint64_t Entry(Frames& frames, std::vector<std::uint8_t> body) {
    while ((body.size() + 4) % 4 != 0) {
        body.push_back(0);  // DW_CFA_nop
    }
    const std::uint64_t at = kFrames + frames.bytes.size();
    Append32(frames.bytes, body.size());
    frames.bytes.insert(frames.bytes.end(), body.begin(), body.end());
    return at;
}

// An FDE's body: CIE pointer, start and size; then the augmentation data (an LSDA pointer or none).
std::vector<std::uint8_t> FdeBody(std::uint64_t at, std::uint64_t cie, std::uint64_t begin, std::uint64_t size,
                                  std::uint64_t lsda) {
    std::vector<std::uint8_t> body;
    Append32(body, at + 4 - cie);
    Append32(body, begin - (at + 8));
    Append32(body, size);
    body.push_back(lsda != 0 ? 4 : 0);
    if (lsda != 0) {
        Append32(body, lsda - (at + 17));
    }
    return body;
}

Frames BuildFrames() {
    Frames frames;
    // id 0, version 1, "zR", code alignment 4, data alignment -8, return address x30, R = 0x1B
    frames.plain_cie = Entry(frames, {0, 0, 0, 0, 1, 'z', 'R', 0, 4, 0x78, 30, 1, 0x1B});
    // "zPLR": P = 0x9B (indirect, pc-relative) and a pointer, L = 0x1B, R = 0x1B
    frames.lsda_cie =
        Entry(frames, {0, 0, 0, 0, 1, 'z', 'P', 'L', 'R', 0, 4, 0x78, 30, 7, 0x9B, 0x10, 0, 0, 0, 0x1B, 0x1B});
    frames.plain_fde = kFrames + frames.bytes.size();
    Entry(frames, FdeBody(frames.plain_fde, frames.plain_cie, 0x100, 0x20, 0));
    frames.lsda_fde = kFrames + frames.bytes.size();
    Entry(frames, FdeBody(frames.lsda_fde, frames.lsda_cie, 0x200, 0x40, 0x1F00));
    Append32(frames.bytes, 0);  // the terminator
    return frames;
}

// A module with two symbols (main, defined, and imported), RELA, RELR and PLT relocations, two
// FDEs, and a dynamic section the tests edit before loading.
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
        const Frames frames = BuildFrames();
        std::memcpy(&nso_.image[kFrames], frames.bytes.data(), frames.bytes.size());
        // .eh_frame_hdr: version 1; .eh_frame pc-relative, the count as 4 bytes, the table
        // relative to the header, 32-bit.
        Put<std::uint32_t>(kFrameHeader, 0x3B031B01);
        Put(kFrameHeader + 4, Relative(kFrames, kFrameHeader + 4));
        Put<std::uint32_t>(kFrameHeader + 8, 2);
        Put(kFrameHeader + 12, Relative(0x100, kFrameHeader));
        Put(kFrameHeader + 16, Relative(frames.plain_fde, kFrameHeader));
        Put(kFrameHeader + 20, Relative(0x200, kFrameHeader));
        Put(kFrameHeader + 24, Relative(frames.lsda_fde, kFrameHeader));
        nso_.mod0->eh_frame_hdr_start = kFrameHeader;
        nso_.mod0->eh_frame_hdr_end = kFrameHeader + 28;
        plain_fde_ = frames.plain_fde;
        lsda_cie_ = frames.lsda_cie;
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
    [[nodiscard]] std::uint64_t plain_fde() const { return plain_fde_; }
    [[nodiscard]] std::uint64_t lsda_cie() const { return lsda_cie_; }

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
    std::uint64_t plain_fde_ = 0;
    std::uint64_t lsda_cie_ = 0;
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
    EXPECT_EQ(module->memory_size, 0x4000u);  // .data's end and the header's .bss, in pages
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

TEST(ModuleTest, ReadsTheFdesTheHeaderLists) {
    ModuleBuilder builder;
    const auto module = builder.Load();
    ASSERT_TRUE(module.has_value()) << module.error();
    const std::vector<biwa::lift::Fde> expected = {{0x100, 0x20, 0}, {0x200, 0x40, 0x1F00}};
    EXPECT_EQ(module->fdes, expected);
}

// The LSDA's call-site table gives the landing pads, relative to the function (no base given) or
// to the base it names; a call site with none adds nothing.
TEST(ModuleTest, ReadsTheLandingPadsOfAnLsda) {
    ModuleBuilder builder;
    // No landing-pad base, no type table, call sites in ULEB128: (start, length, pad, action).
    const std::vector<std::uint8_t> lsda = {0xFF, 0xFF, 0x01, 16,   0x00, 0x08, 0x20, 0x00, 0x08, 0x04,
                                            0x00, 0x00, 0x10, 0x04, 0x30, 0x01, 0x14, 0x04, 0x20, 0x00};
    for (std::size_t i = 0; i < lsda.size(); ++i) {
        builder.Put<std::uint8_t>(0x1F00 + i, lsda[i]);
    }
    auto module = builder.Load();
    ASSERT_TRUE(module.has_value()) << module.error();
    EXPECT_EQ(module->fdes[1].landing_pads, (std::vector<std::uint64_t>{0x220, 0x230}));

    // A base given as an absolute 4-byte value, and a type table to skip.
    const std::vector<std::uint8_t> based = {0x03, 0x00, 0x02, 0x00, 0x00, 0x00, 0x05, 0x01, 4, 0x00, 0x04, 0x3C, 0x00};
    for (std::size_t i = 0; i < based.size(); ++i) {
        builder.Put<std::uint8_t>(0x1F00 + i, based[i]);
    }
    module = builder.Load();
    ASSERT_TRUE(module.has_value()) << module.error();
    EXPECT_EQ(module->fdes[1].landing_pads, (std::vector<std::uint64_t>{0x23C}));

    builder.Put<std::uint8_t>(0x1F00 + 11, 0x40);  // the landing pad past the function's end
    module = builder.Load();
    ASSERT_FALSE(module.has_value());
    EXPECT_EQ(module.error().code(), Errc::kCorrupt);
    builder.Put<std::uint8_t>(0x1F00 + 7, 0x13);  // call sites as pc-relative pointers
    EXPECT_EQ(builder.Load().error().code(), Errc::kUnsupported);
}

// An FDE for no code is left out.
TEST(ModuleTest, LeavesOutEmptyFdes) {
    ModuleBuilder builder;
    builder.Put<std::uint32_t>(builder.plain_fde() + 12, 0);
    const auto module = builder.Load();
    ASSERT_TRUE(module.has_value()) << module.error();
    EXPECT_EQ(module->fdes, (std::vector<biwa::lift::Fde>{{0x200, 0x40, 0x1F00}}));
}

TEST(ModuleTest, RejectsUnwindDataItCannotRead) {
    const auto load = [](auto edit) {
        ModuleBuilder builder;
        edit(builder);
        const auto module = builder.Load();
        return module ? std::optional<Errc>() : std::optional<Errc>(module.error().code());
    };
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint8_t>(kFrameHeader, 2); }), Errc::kCorrupt);  // version
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint8_t>(kFrameHeader + 3, 0xFF); }), Errc::kUnsupported);
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint8_t>(kFrameHeader + 3, 0x2B); }), Errc::kUnsupported);
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint32_t>(kFrameHeader + 8, 3); }), Errc::kCorrupt);  // count
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put(kFrameHeader + 12, Relative(0x104, kFrameHeader)); }),
              Errc::kCorrupt);  // the table and the FDE disagree
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put(kFrameHeader + 20, Relative(0x100, kFrameHeader)); }),
              Errc::kCorrupt);  // not sorted
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint32_t>(b.plain_fde() + 12, 0x1000); }),
              Errc::kCorrupt);  // past .text
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint32_t>(b.plain_fde(), 0xFFFFFFFF); }), Errc::kUnsupported);
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint8_t>(b.lsda_cie() + 23, 0x9B); }),
              Errc::kUnsupported);  // an indirect LSDA pointer
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint8_t>(b.lsda_cie() + 9, 'e'); }),
              Errc::kUnsupported);  // augmentation "ePLR"
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint8_t>(kFrames + 8, 2); }), Errc::kCorrupt);  // CIE version
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint32_t>(b.plain_fde() + 12, 0x101); }),
              Errc::kCorrupt);  // the first FDE runs into the second
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint8_t>(kFrames + 15, 0x7F); }),
              Errc::kCorrupt);  // the CIE's augmentation data runs past its end
    EXPECT_EQ(load([](ModuleBuilder& b) { b.nso().mod0->eh_frame_hdr_end = kFrameHeader; }), std::nullopt);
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
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Put<std::uint64_t>(kRelr, 0b1011); }),
              Errc::kCorrupt);  // RELR starting with a bitmap: no address to continue from
    EXPECT_EQ(load([](ModuleBuilder& b) {
                  b.nso().mod0->bss_start = 0x3800;
                  b.nso().mod0->bss_end = 0x3000;
              }),
              Errc::kCorrupt);
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Set(18, 16); }), Errc::kUnsupported);               // REL
    EXPECT_EQ(load([](ModuleBuilder& b) { b.Set(20, 17); }), Errc::kUnsupported);               // PLT as REL
    EXPECT_EQ(load([](ModuleBuilder& b) { b.nso().mod0->dynamic = 0x2FF8; }), Errc::kCorrupt);  // no DT_NULL
    EXPECT_EQ(load([](ModuleBuilder&) {}), std::nullopt);
}

}  // namespace
