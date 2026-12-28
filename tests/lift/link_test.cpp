// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/link.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using biwa::lift::kBindingGlobal;
using biwa::lift::kBindingLocal;
using biwa::lift::kBindingWeak;
using biwa::lift::kCodeBase;
using biwa::lift::Module;
using biwa::lift::Port;
using biwa::lift::PortLocation;
using biwa::lift::PortTakeover;
using biwa::lift::Symbol;

Symbol Export(std::string name, std::uint64_t value, std::uint8_t binding) {
    return {.name = std::move(name),
            .value = value,
            .size = 4,
            .type = biwa::lift::kSymbolFunction,
            .binding = binding,
            .defined = true};
}

Symbol Import(std::string name) {
    return {.name = std::move(name),
            .value = 0,
            .size = 0,
            .type = biwa::lift::kSymbolFunction,
            .binding = kBindingGlobal,
            .defined = false};
}

// rtld, main (whose .bss reaches past 2 MiB) and sdk. main imports what sdk and itself export.
struct Modules {
    Module rtld;
    Module main;
    Module sdk;
    std::map<std::string, const Module*> map;

    Modules() {
        rtld.image.resize(0x100);
        main.image.resize(0x3000);
        main.bss = {0x3000, 0x200001};
        main.symbols = {{},
                        Export("both", 0x40, kBindingGlobal),
                        Export("weak_fn", 0x80, kBindingWeak),
                        Export("dup", 0x90, kBindingGlobal),
                        Import("memcpy"),
                        Import("local_fn"),
                        Import("missing")};
        main.relocations = {
            {.offset = 0x2000, .type = biwa::lift::kRelocJumpSlot, .symbol = 4, .addend = 0},  // memcpy
            {.offset = 0x2008, .type = biwa::lift::kRelocJumpSlot, .symbol = 2, .addend = 0},  // weak_fn
            {.offset = 0x2010, .type = biwa::lift::kRelocJumpSlot, .symbol = 1, .addend = 0},  // both
            {.offset = 0x2018, .type = biwa::lift::kRelocJumpSlot, .symbol = 5, .addend = 0},  // local_fn
            {.offset = 0x2020, .type = biwa::lift::kRelocJumpSlot, .symbol = 6, .addend = 0},  // missing
            {.offset = 0x2028, .type = biwa::lift::kRelocGlobDat, .symbol = 3, .addend = 8},   // dup + 8
            {.offset = 0x2030, .type = biwa::lift::kRelocAbs64, .symbol = 4, .addend = 0},     // not a slot
            {.offset = 0x2038, .type = biwa::lift::kRelocRelative, .symbol = 0, .addend = 0x40},
        };
        sdk.image.resize(0x1000);
        sdk.symbols = {{},
                       Export("memcpy", 0x100, kBindingGlobal),
                       Export("weak_fn", 0x200, kBindingWeak),
                       Export("both", 0x300, kBindingWeak),
                       Export("local_fn", 0x400, kBindingLocal),
                       Export("dup", 0x500, kBindingGlobal)};
        map = {{"sdk", &sdk}, {"main", &main}, {"rtld", &rtld}};
    }
};

constexpr std::uint64_t kMain = kCodeBase + 0x1000;  // after rtld's one page
constexpr std::uint64_t kSdk = kMain + 0x201000;     // main's .bss ends one byte into its last page

TEST(LinkTest, PlacesTheModulesInLoadOrder) {
    const Modules modules;
    const biwa::Result<biwa::lift::Linked> linked = biwa::lift::Link(modules.map, Port{});
    ASSERT_TRUE(linked) << linked.error();
    ASSERT_EQ(linked->modules.size(), 3U);
    EXPECT_EQ(linked->modules[0].name, "rtld");
    EXPECT_EQ(linked->modules[0].base, kCodeBase);
    EXPECT_EQ(linked->modules[0].size, 0x1000U);
    EXPECT_EQ(linked->modules[1].name, "main");
    EXPECT_EQ(linked->modules[1].module, &modules.main);
    EXPECT_EQ(linked->modules[1].base, kMain);
    EXPECT_EQ(linked->modules[1].size, 0x201000U);
    EXPECT_EQ(linked->modules[2].name, "sdk");
    EXPECT_EQ(linked->modules[2].base, kSdk);
}

// Strong before weak, then load order; locals are never exported; only JUMP_SLOT and GLOB_DAT.
TEST(LinkTest, BindsSlotsAsRtldDoes) {
    const Modules modules;
    const biwa::Result<biwa::lift::Linked> linked = biwa::lift::Link(modules.map, Port{});
    ASSERT_TRUE(linked) << linked.error();
    const std::map<std::uint64_t, std::uint64_t> slots = {
        {kMain + 0x2000, kSdk + 0x100},     // memcpy: sdk's
        {kMain + 0x2008, kMain + 0x80},     // weak_fn: weak in both, main's comes first
        {kMain + 0x2010, kMain + 0x40},     // both: main's global over sdk's weak
        {kMain + 0x2028, kMain + 0x90 + 8}  // dup: global in both, main's comes first
    };
    EXPECT_EQ(linked->slots, slots);
    EXPECT_TRUE(linked->takeovers.empty());
}

TEST(LinkTest, PlacesTakeovers) {
    const Modules modules;
    Port port;
    port.takeovers = {
        PortTakeover{.symbol = "weak_fn", .at = std::nullopt, .with = "port_weak"},
        PortTakeover{.symbol = "", .at = PortLocation{"sdk", 0x200}, .with = "port_at"},
        PortTakeover{.symbol = "", .at = PortLocation{"main", 0x1000}, .with = "port_main"},
    };
    const biwa::Result<biwa::lift::Linked> linked = biwa::lift::Link(modules.map, port);
    ASSERT_TRUE(linked) << linked.error();
    // Every export of the symbol; a takeover by address comes first, wherever it is listed.
    const std::map<std::uint64_t, std::string> takeovers = {
        {kMain + 0x80, "port_weak"}, {kMain + 0x1000, "port_main"}, {kSdk + 0x200, "port_at"}};
    EXPECT_EQ(linked->takeovers, takeovers);

    port.takeovers = {PortTakeover{.symbol = "missing", .at = std::nullopt, .with = "f"}};
    const biwa::Result<biwa::lift::Linked> missing = biwa::lift::Link(modules.map, port);
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().message(), "takeovers[0]: no module exports 'missing'");
    port.takeovers = {PortTakeover{.symbol = "local_fn", .at = std::nullopt, .with = "f"}};
    EXPECT_FALSE(biwa::lift::Link(modules.map, port));
    port.takeovers = {PortTakeover{.symbol = "", .at = PortLocation{"subsdk0", 0}, .with = "f"}};
    const biwa::Result<biwa::lift::Linked> absent = biwa::lift::Link(modules.map, port);
    ASSERT_FALSE(absent);
    EXPECT_EQ(absent.error().message(), "takeovers[0]: there is no module subsdk0");
}

// The runtime takes nvnBootstrapLoader (and the rest of its own) over in every port, but where the
// port takes it over itself.
TEST(LinkTest, PlacesTheRuntimesTakeovers) {
    Modules modules;
    modules.sdk.symbols.push_back(Export("nvnBootstrapLoader", 0x600, kBindingGlobal));
    modules.sdk.symbols.push_back(Export("_ZN2nv18InitializeGraphicsEPvm", 0x700, kBindingGlobal));
    modules.sdk.symbols.push_back(Export("_ZN2nv16FinalizeGraphicsEv", 0x710, kBindingGlobal));
    modules.sdk.symbols.push_back(
        Export("_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", 0x720, kBindingGlobal));
    modules.sdk.symbols.push_back(
        Export("_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", 0x730, kBindingGlobal));
    modules.sdk.symbols.push_back(Export("_ZN2nn2vi12SetLayerCropEPNS0_5LayerEiiii", 0x740, kBindingGlobal));
    const biwa::Result<biwa::lift::Linked> linked = biwa::lift::Link(modules.map, Port{});
    ASSERT_TRUE(linked) << linked.error();
    EXPECT_EQ(linked->takeovers, (std::map<std::uint64_t, std::string>{
                                     {kSdk + 0x600, "biwa_nvn_bootstrap_loader"},
                                     {kSdk + 0x700, "biwa_nv_initialize_graphics"},
                                     {kSdk + 0x710, "biwa_nv_finalize_graphics"},
                                     {kSdk + 0x720, "biwa_nv_set_graphics_allocator"},
                                     {kSdk + 0x730, "biwa_nv_set_graphics_devtools_allocator"},
                                     {kSdk + 0x740, "biwa_vi_set_layer_crop"},
                                 }));
    Port port;
    port.takeovers = {PortTakeover{.symbol = "nvnBootstrapLoader", .at = std::nullopt, .with = "port_nvn"}};
    const biwa::Result<biwa::lift::Linked> own = biwa::lift::Link(modules.map, port);
    ASSERT_TRUE(own) << own.error();
    EXPECT_EQ(own->takeovers.at(kSdk + 0x600), "port_nvn");
    EXPECT_EQ(own->takeovers.at(kSdk + 0x700), "biwa_nv_initialize_graphics");

    // The SDK's movie decoder, from the module that has it; its two constructors are one function.
    modules.sdk.symbols.push_back(
        Export("_ZN5movie11DecoderImplC1ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeEi", 0x800,
               kBindingGlobal));
    modules.sdk.symbols.push_back(
        Export("_ZN5movie11DecoderImplC2ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeEi", 0x800,
               kBindingGlobal));
    modules.sdk.symbols.push_back(Export("_ZN5movie11DecoderImpl5StartEv", 0x840, kBindingGlobal));
    const biwa::Result<biwa::lift::Linked> movie = biwa::lift::Link(modules.map, Port{});
    ASSERT_TRUE(movie) << movie.error();
    EXPECT_EQ(movie->takeovers.at(kSdk + 0x800), "biwa_movie_decoder_create");
    EXPECT_EQ(movie->takeovers.at(kSdk + 0x840), "biwa_movie_decoder_start");
    EXPECT_EQ(movie->takeovers.size(), 8U);
}

}  // namespace
