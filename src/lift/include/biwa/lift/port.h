// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/core/json.h"
#include "biwa/lift/entries.h"
#include "biwa/lift/functions.h"
#include "biwa/lift/module.h"

namespace biwa::lift {

// A port's profile, port.json (docs/design/10-game-bring-up.md, "Profile"). Offsets count from a
// module's base, as the analysis's do.

using BuildId = std::array<std::uint8_t, 0x20>;

// A place in one of the ExeFS modules.
struct PortLocation {
    std::string module;  // one of ModuleNames()
    std::uint64_t offset = 0;

    bool operator==(const PortLocation&) const = default;
};

struct PortVersion {
    std::string version;                     // as people write it: "1.2.0"
    std::map<std::string, BuildId> modules;  // the modules it pins
};

struct PortRange {
    PortLocation at;
    std::uint64_t size = 0;
};

// A jump table the analysis misses, in the module of its BR (lift::JumpTable).
struct PortJumpTable {
    PortLocation branch;
    std::uint64_t table = 0;
    std::uint64_t base = 0;
    unsigned entry_size = 0;  // 1, 2 or 4 bytes
    bool is_signed = false;
    unsigned shift = 0;
    std::uint64_t count = 0;
};

// A guest function replaced by the hook function `with`: by dynamic symbol, or by its address.
struct PortTakeover {
    std::string symbol;  // empty when `at` names it
    std::optional<PortLocation> at;
    std::string with;
};

// A hook function called with the CPU state before the instruction at `at`.
struct PortHook {
    PortLocation at;
    std::string call;
};

// Instruction words written over the module's, before lifting and in guest memory at start.
struct PortPatch {
    PortLocation at;
    std::vector<std::uint32_t> words;
};

struct PortAccept {
    std::string service;
    std::uint32_t command = 0;
};

struct PortRuntime {
    bool core_model = false;
    bool safepoints = false;
    bool strict_fp = false;
    bool strict_state = false;  // lifted code keeps every register in the CPU state, flags always written
    std::string nvn_api = "from-sdk";
    std::string report_system_version = "from-cnmt";
    std::optional<std::string> shader_discovery;
};

struct Port {
    std::uint64_t title_id = 0;
    std::vector<PortVersion> versions;
    std::vector<PortLocation> entries;
    std::vector<PortRange> ignored;
    std::vector<PortJumpTable> jump_tables;
    std::vector<PortTakeover> takeovers;
    std::vector<PortHook> hooks;
    std::vector<PortPatch> patches;
    std::vector<std::string> nros;  // paths in the RomFS
    std::vector<PortAccept> accept;
    PortRuntime runtime;
};

// "rtld", "main", "subsdk0".."subsdk9", "sdk": the ExeFS modules in Horizon's load order.
const std::vector<std::string>& ModuleNames();

// The profile from its JSON, checked as far as it can be without the modules: every key known (a
// typo fails rather than being ignored); values of the right type; offsets and sizes hex strings
// ("0x1234") and multiples of 4; module names among ModuleNames(), and each module a place names
// pinned by every version, since an offset means nothing without its build; build IDs 64 hex
// digits, as `biwa info` prints them; hook and takeover functions C identifiers, no name both;
// a takeover by symbol or by address, not both, and at most one per symbol or address; at most one
// hook per address; patches that do not overlap. Errors are Errc::kInvalidArgument naming the
// place: "takeovers[1].with: ...".
Result<Port> ParsePort(const Json& json);

// ParsePort of a port.json file; the file's errors are ReadJson's.
Result<Port> ReadPort(const std::filesystem::path& path);

// The version the modules are (module name -> build ID): the first whose pinned modules all have
// their build IDs. Errc::kInvalidArgument when the title differs or no version matches, naming for
// each version the first module that differs or is missing.
Result<const PortVersion*> MatchVersion(const Port& port, std::uint64_t title_id,
                                        const std::map<std::string, BuildId>& build_ids);

// Checks the profile's places against the modules (a version MatchVersion chose): code addresses
// (entries, ignored ranges, jump tables' branches and bases, takeovers, hooks, patches) inside
// .text, jump tables inside the image. Errc::kInvalidArgument naming the field.
Status CheckPlaces(const Port& port, const std::map<std::string, const Module*>& modules);

// The profile's entries in `module`: `entries` (EntrySource::kProfile, `from` their index) and the
// takeovers by address (EntrySource::kTakeover, `from` their index), so a function replaced by
// address is a known function even when nothing else leads to it.
std::vector<Entry> ProfileEntries(const Port& port, std::string_view module);

// The profile's ignored ranges and jump tables in `module`, for Analyze.
AnalysisOptions ProfileAnalysisOptions(const Port& port, std::string_view module);

// Writes the profile's patches for `module` over its image, before the analysis. A patch outside
// the image is Errc::kInvalidArgument (CheckPlaces keeps them in .text).
Status ApplyPatches(const Port& port, std::string_view module, Module& target);

}  // namespace biwa::lift
