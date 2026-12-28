// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/link.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <optional>
#include <string_view>
#include <utility>

namespace biwa::lift {
namespace {

// The runtime's own takeovers (docs/design/06-gpu-nvn-vulkan.md): symbol, then the runtime's C
// function that takes it over. After NVN's loader, the SDK's graphics memory for NVIDIA's driver
// (nv::InitializeGraphics and its kin, docs/notes/nvn-abi.md), which Biwa's NVN does not need:
// taken over, no nvdrv session is ever opened. Then nn::vi::SetLayerCrop, whose rectangle NVIDIA's
// driver would find in the SDK's window. Then the SDK's movie decoder (movie::DecoderImpl,
// docs/notes/sdk-movie.md), which would decode through it: each decoder ends at once.
constexpr std::array<std::pair<std::string_view, std::string_view>, 28> kCoreTakeovers = {{
    {"nvnBootstrapLoader", "biwa_nvn_bootstrap_loader"},
    {"_ZN2nv18InitializeGraphicsEPvm", "biwa_nv_initialize_graphics"},
    {"_ZN2nv16FinalizeGraphicsEv", "biwa_nv_finalize_graphics"},
    {"_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", "biwa_nv_set_graphics_allocator"},
    {"_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_",
     "biwa_nv_set_graphics_devtools_allocator"},
    {"_ZN2nn2vi12SetLayerCropEPNS0_5LayerEiiii", "biwa_vi_set_layer_crop"},
    {"_ZN5movie11DecoderImplC1ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeEi",
     "biwa_movie_decoder_create"},
    {"_ZN5movie11DecoderImplC2ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeEi",
     "biwa_movie_decoder_create"},
    {"_ZN5movie11DecoderImplD1Ev", "biwa_movie_decoder_destroy"},
    {"_ZN5movie11DecoderImplD2Ev", "biwa_movie_decoder_destroy"},
    {"_ZN5movie11DecoderImpl9ConfigureEPNS_9MediaDataE", "biwa_movie_decoder_ok"},
    {"_ZN5movie11DecoderImpl20RegisterClientEventsEPNS_13DecoderEventsE", "biwa_movie_decoder_register_client_events"},
    {"_ZN5movie11DecoderImpl15GetOutputFormatEPNS_9MediaDataE", "biwa_movie_decoder_get_output_format"},
    {"_ZN5movie11DecoderImpl5StartEv", "biwa_movie_decoder_start"},
    {"_ZN5movie11DecoderImpl4StopEv", "biwa_movie_decoder_stop"},
    {"_ZN5movie11DecoderImpl5ResetEv", "biwa_movie_decoder_stop"},
    {"_ZN5movie11DecoderImpl5FlushEv", "biwa_movie_decoder_flush"},
    {"_ZN5movie11DecoderImpl23AcquireInputBufferIndexEPiS1_", "biwa_movie_decoder_acquire_input"},
    {"_ZN5movie11DecoderImpl14GetInputBufferEiPNS_6BufferE", "biwa_movie_decoder_get_input_buffer"},
    {"_ZN5movie11DecoderImpl24SendInputBufferForDecodeEiiilj", "biwa_movie_decoder_send_input"},
    {"_ZN5movie11DecoderImpl24AcquireOutputBufferIndexEPiPlPjS1_", "biwa_movie_decoder_acquire_output"},
    {"_ZN5movie11DecoderImpl15GetOutputBufferEiPNS_6BufferE", "biwa_movie_decoder_get_output_buffer"},
    {"_ZN5movie11DecoderImpl19GetOutputBufferSizeEPiS1_", "biwa_movie_decoder_output_buffer_size"},
    {"_ZN5movie11DecoderImpl24ReleaseOutputBufferIndexEi", "biwa_movie_decoder_release_output"},
    {"_ZN5movie11DecoderImpl12GetLastErrorEv", "biwa_movie_decoder_ok"},
    {"_ZN5movie11DecoderImpl15GetOutputBufferEiPNS_6BufferEPNS_9MediaDataE",
     "biwa_movie_decoder_get_output_buffer_and_format"},
    {"_ZN5movie11DecoderImpl21GetOutputBufferFormatEiPNS_9MediaDataE", "biwa_movie_decoder_get_output_buffer_format"},
}};

std::uint64_t AlignUp(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

bool Exported(const Symbol& symbol) {
    return symbol.defined && !symbol.name.empty() &&
           (symbol.binding == kBindingGlobal || symbol.binding == kBindingWeak);
}

}  // namespace

Result<Linked> Link(const std::map<std::string, const Module*>& modules, const Port& port) {
    Linked linked;
    std::uint64_t next = kCodeBase;
    for (const std::string& name : ModuleNames()) {
        const auto found = modules.find(name);
        if (found == modules.end()) {
            continue;
        }
        const Module& module = *found->second;
        const std::uint64_t size = AlignUp(
            std::max<std::uint64_t>({module.memory_size, module.image.size(), module.bss.end}), kModuleAlignment);
        linked.modules.push_back({.name = name, .module = &module, .base = next, .size = size});
        next += size;
    }

    // name -> its binding: the first STB_GLOBAL export in load order, else the first STB_WEAK one
    std::map<std::string, std::uint64_t> strong;
    std::map<std::string, std::uint64_t> weak;
    // name -> every export of it, for takeovers by symbol
    std::map<std::string, std::vector<std::uint64_t>> exports;
    for (const PlacedModule& placed : linked.modules) {
        for (const Symbol& symbol : placed.module->symbols) {
            if (Exported(symbol)) {
                const std::uint64_t address = placed.base + symbol.value;
                (symbol.binding == kBindingGlobal ? strong : weak).try_emplace(symbol.name, address);
                exports[symbol.name].push_back(address);
            }
        }
    }
    const auto bind = [&](const std::string& name) -> std::optional<std::uint64_t> {
        if (const auto found = strong.find(name); found != strong.end()) {
            return found->second;
        }
        if (const auto found = weak.find(name); found != weak.end()) {
            return found->second;
        }
        return std::nullopt;
    };
    for (const PlacedModule& placed : linked.modules) {
        for (const Relocation& relocation : placed.module->relocations) {
            if ((relocation.type != kRelocJumpSlot && relocation.type != kRelocGlobDat) || relocation.symbol == 0 ||
                relocation.symbol >= placed.module->symbols.size()) {
                continue;
            }
            const Symbol& symbol = placed.module->symbols[relocation.symbol];
            if (symbol.binding == kBindingLocal) {
                continue;  // bound within its module, if at all
            }
            if (const std::optional<std::uint64_t> address = bind(symbol.name)) {
                linked.slots.emplace(placed.base + relocation.offset,
                                     *address + static_cast<std::uint64_t>(relocation.addend));
            }
        }
    }

    for (std::size_t i = 0; i < port.takeovers.size(); ++i) {
        const PortTakeover& takeover = port.takeovers[i];
        if (const std::optional<PortLocation>& at = takeover.at) {
            const auto placed = std::ranges::find(linked.modules, at->module, &PlacedModule::name);
            if (placed == linked.modules.end()) {
                return Failf(Errc::kInvalidArgument, "takeovers[{}]: there is no module {}", i, at->module);
            }
            linked.takeovers[placed->base + at->offset] = takeover.with;
            continue;
        }
        const auto found = exports.find(takeover.symbol);
        if (found == exports.end()) {
            return Failf(Errc::kInvalidArgument, "takeovers[{}]: no module exports '{}'", i, takeover.symbol);
        }
        for (const std::uint64_t address : found->second) {
            linked.takeovers.try_emplace(address, takeover.with);  // a takeover by address comes first
        }
    }
    // The runtime's own takeovers, in every port: every export of their symbols, but where the port
    // takes the symbol over itself.
    for (const auto& [symbol, with] : kCoreTakeovers) {
        const auto found = exports.find(std::string(symbol));
        if (found == exports.end() || std::ranges::contains(port.takeovers, symbol, &PortTakeover::symbol)) {
            continue;
        }
        for (const std::uint64_t address : found->second) {
            linked.takeovers.try_emplace(address, with);
        }
    }
    return linked;
}

}  // namespace biwa::lift
