// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/port.h"

#include <gtest/gtest.h>

#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "support/temp_dir.h"

namespace {

using biwa::Errc;
using biwa::Json;
using biwa::lift::BuildId;
using biwa::lift::EntrySource;
using biwa::lift::Module;
using biwa::lift::ParsePort;
using biwa::lift::Port;
using biwa::lift::PortLocation;

constexpr std::string_view kMain = "0123456789abcdef0123456789abcdef01234567000000000000000000000000";
constexpr std::string_view kSdk = "fedcba9876543210fedcba9876543210fedcba98000000000000000000000000";

BuildId Id(std::string_view hex) {
    BuildId id{};
    for (std::size_t i = 0; i < id.size(); ++i) {
        id[i] = static_cast<std::uint8_t>(std::stoul(std::string(hex.substr(2 * i, 2)), nullptr, 16));
    }
    return id;
}

// The smallest profile: a title and one version pinning main and sdk.
Json Minimal() {
    return Json::parse(std::string(R"({"title_id": "0100000000010000", "versions": [{"version": "1.0.0", "modules":
        {"main": ")") + std::string(kMain) +
                       R"(", "sdk": ")" + std::string(kSdk) + R"("}}]})");
}

// Minimal() with `key` set to `value` (JSON text).
Json With(std::string_view key, std::string_view value) {
    Json json = Minimal();
    json[std::string(key)] = Json::parse(value);
    return json;
}

// The error ParsePort gives, which must be one.
std::string Error(const Json& json) {
    const biwa::Result<Port> port = ParsePort(json);
    if (port) {
        ADD_FAILURE() << "parsed: " << json.dump();
        return "";
    }
    EXPECT_EQ(port.error().code(), Errc::kInvalidArgument);
    return port.error().message();
}

TEST(PortTest, ReadsEveryField) {
    Json json = Minimal();
    json.update(Json::parse(R"({
        "entries": [{"module": "main", "offset": "0x123450"}],
        "ignored": [{"module": "main", "offset": "0x200000", "size": "0x40"}],
        "jump_tables": [{"module": "main", "branch": "0x12f000", "table": "0x1a0000", "entry_size": 2,
                         "signed": true, "base": "0x12f010", "shift": 2, "count": 17}],
        "takeovers": [{"symbol": "memcpy", "with": "port_memcpy"},
                      {"module": "main", "offset": "0x456780", "with": "port_decode_frame"}],
        "hooks": [{"module": "main", "offset": "0x789ab0", "call": "port_frame_pacing"}],
        "patches": [{"module": "sdk", "offset": "0x234560", "words": ["0x52800020", "0xD65F03C0"]}],
        "nros": [{"path": "/module/plugin.nro"}],
        "accept": [{"service": "prepo:u", "command": 10101}],
        "runtime": {"core_model": true, "safepoints": false, "strict_fp": true, "strict_state": true, "nvn_api": "from-sdk",
                    "report_system_version": "16.0.0", "shader_discovery": "plugin"}
    })"));
    const biwa::Result<Port> port = ParsePort(json);
    ASSERT_TRUE(port) << port.error();
    EXPECT_EQ(port->title_id, 0x0100000000010000U);
    ASSERT_EQ(port->versions.size(), 1U);
    EXPECT_EQ(port->versions[0].version, "1.0.0");
    EXPECT_EQ(port->versions[0].modules.at("main"), Id(kMain));
    EXPECT_EQ(port->versions[0].modules.at("sdk"), Id(kSdk));
    EXPECT_EQ(port->entries, (std::vector<PortLocation>{{"main", 0x123450}}));
    ASSERT_EQ(port->ignored.size(), 1U);
    EXPECT_EQ(port->ignored[0].at, (PortLocation{"main", 0x200000}));
    EXPECT_EQ(port->ignored[0].size, 0x40U);
    ASSERT_EQ(port->jump_tables.size(), 1U);
    const biwa::lift::PortJumpTable& table = port->jump_tables[0];
    EXPECT_EQ(table.branch, (PortLocation{"main", 0x12f000}));
    EXPECT_EQ(table.table, 0x1a0000U);
    EXPECT_EQ(table.base, 0x12f010U);
    EXPECT_EQ(table.entry_size, 2U);
    EXPECT_TRUE(table.is_signed);
    EXPECT_EQ(table.shift, 2U);
    EXPECT_EQ(table.count, 17U);
    ASSERT_EQ(port->takeovers.size(), 2U);
    EXPECT_EQ(port->takeovers[0].symbol, "memcpy");
    EXPECT_FALSE(port->takeovers[0].at);
    EXPECT_EQ(port->takeovers[0].with, "port_memcpy");
    EXPECT_EQ(port->takeovers[1].symbol, "");
    EXPECT_EQ(port->takeovers[1].at, (PortLocation{"main", 0x456780}));
    ASSERT_EQ(port->hooks.size(), 1U);
    EXPECT_EQ(port->hooks[0].at, (PortLocation{"main", 0x789ab0}));
    EXPECT_EQ(port->hooks[0].call, "port_frame_pacing");
    ASSERT_EQ(port->patches.size(), 1U);
    EXPECT_EQ(port->patches[0].at, (PortLocation{"sdk", 0x234560}));
    EXPECT_EQ(port->patches[0].words, (std::vector<std::uint32_t>{0x52800020, 0xD65F03C0}));
    EXPECT_EQ(port->nros, (std::vector<std::string>{"/module/plugin.nro"}));
    ASSERT_EQ(port->accept.size(), 1U);
    EXPECT_EQ(port->accept[0].service, "prepo:u");
    EXPECT_EQ(port->accept[0].command, 10101U);
    EXPECT_TRUE(port->runtime.core_model);
    EXPECT_FALSE(port->runtime.safepoints);
    EXPECT_TRUE(port->runtime.strict_fp);
    EXPECT_TRUE(port->runtime.strict_state);
    EXPECT_EQ(port->runtime.report_system_version, "16.0.0");
    EXPECT_EQ(port->runtime.shader_discovery, "plugin");
}

TEST(PortTest, LeavesOutOptionalFields) {
    const biwa::Result<Port> port = ParsePort(Minimal());
    ASSERT_TRUE(port) << port.error();
    EXPECT_TRUE(port->entries.empty());
    EXPECT_TRUE(port->takeovers.empty());
    EXPECT_TRUE(port->patches.empty());
    EXPECT_FALSE(port->runtime.core_model);
    EXPECT_FALSE(port->runtime.strict_fp);
    EXPECT_FALSE(port->runtime.strict_state);
    EXPECT_EQ(port->runtime.nvn_api, "from-sdk");
    EXPECT_EQ(port->runtime.report_system_version, "from-cnmt");
    EXPECT_FALSE(port->runtime.shader_discovery);

    // Optional jump table fields
    const biwa::Result<Port> table = ParsePort(With(
        "jump_tables",
        R"([{"module": "main", "branch": "0x100", "table": "0x2000", "base": "0x104", "entry_size": 1, "count": 3}])"));
    ASSERT_TRUE(table) << table.error();
    EXPECT_FALSE(table->jump_tables[0].is_signed);
    EXPECT_EQ(table->jump_tables[0].shift, 0U);
}

TEST(PortTest, RejectsUnknownKeysWherever) {
    EXPECT_EQ(Error(With("entires", "[]")), "unknown key 'entires'");
    EXPECT_EQ(Error(With("runtime", R"({"strictfp": true})")), "runtime: unknown key 'strictfp'");
    EXPECT_EQ(Error(With("hooks", R"([{"module": "main", "offset": "0x10", "call": "f", "cal": "g"}])")),
              "hooks[0]: unknown key 'cal'");
    Json version = Minimal();
    version["versions"][0]["build"] = "x";
    EXPECT_EQ(Error(version), "versions[0]: unknown key 'build'");
}

TEST(PortTest, RejectsBadValues) {
    EXPECT_EQ(Error(Json::parse("[]")), "not an object");
    Json title = Minimal();
    title["title_id"] = "01000000000100";
    EXPECT_EQ(Error(title), "title_id: '01000000000100' is not 16 hex digits");
    EXPECT_EQ(Error(With("entries", R"([{"module": "main", "offset": 4096}])")), "entries[0].offset: not a string");
    EXPECT_EQ(Error(With("entries", R"([{"module": "main", "offset": "4096"}])")),
              R"(entries[0].offset: '4096' is not a hex number like "0x1234")");
    EXPECT_EQ(Error(With("entries", R"([{"module": "main", "offset": "0x12g"}])")),
              R"(entries[0].offset: '0x12g' is not a hex number like "0x1234")");
    EXPECT_EQ(Error(With("entries", R"([{"module": "main", "offset": "0x10000000000000000"}])")),
              R"(entries[0].offset: '0x10000000000000000' is not a hex number like "0x1234")");
    EXPECT_EQ(Error(With("entries", R"([{"module": "main", "offset": "0x102"}])")),
              "entries[0].offset: 0x102 is not a multiple of 4");
    EXPECT_EQ(Error(With("entries", R"([{"module": "mian", "offset": "0x100"}])")),
              "entries[0].module: 'mian' is no ExeFS module (rtld, main, subsdk0-9, sdk)");
    EXPECT_EQ(Error(With("entries", R"([{"offset": "0x100"}])")), "entries[0].module: missing");
    EXPECT_EQ(Error(With("entries", R"({"module": "main"})")), "entries: not an array");
    EXPECT_EQ(Error(With("ignored", R"([{"module": "main", "offset": "0x100", "size": "0x0"}])")),
              "ignored[0].size: 0 bytes");
    EXPECT_EQ(Error(With("hooks", R"([{"module": "main", "offset": "0x100", "call": "2fast"}])")),
              "hooks[0].call: '2fast' is not a C identifier");
    EXPECT_EQ(Error(With("patches", R"([{"module": "main", "offset": "0x100", "words": []}])")),
              "patches[0].words: not an array of at least one word");
    EXPECT_EQ(Error(With("patches", R"([{"module": "main", "offset": "0x100", "words": ["0x100000000"]}])")),
              "patches[0].words[0]: 0x100000000 is wider than 32 bits");
    EXPECT_EQ(Error(With("nros", R"([{"path": "module/plugin.nro"}])")),
              "nros[0].path: 'module/plugin.nro' is not a RomFS path starting with /");
    EXPECT_EQ(Error(With("accept", R"([{"service": "prepo:u", "command": -1}])")),
              "accept[0].command: not a non-negative integer");
    EXPECT_EQ(Error(With("accept", R"([{"service": "prepo:u", "command": 4294967296}])")),
              "accept[0].command: 4294967296 is more than 4294967295");
    EXPECT_EQ(Error(With("runtime", R"({"strict_fp": 1})")), "runtime.strict_fp: not true or false");
    const std::string table = R"([{"module": "main", "branch": "0x100", "table": "0x2002", "base": "0x104",
                                   "entry_size": ENTRY, "count": COUNT}])";
    const auto jump_table = [&](std::string_view entry, std::string_view count) {
        std::string text = table;
        text.replace(text.find("ENTRY"), 5, entry);
        text.replace(text.find("COUNT"), 5, count);
        return With("jump_tables", text);
    };
    EXPECT_EQ(Error(jump_table("3", "1")), "jump_tables[0].entry_size: 3 is not 1, 2 or 4");
    EXPECT_EQ(Error(jump_table("4", "1")), "jump_tables[0].table: 0x2002 is not a multiple of 4");
    EXPECT_EQ(Error(jump_table("2", "0")), "jump_tables[0].count: 0 entries");
    EXPECT_TRUE(ParsePort(jump_table("2", "1")));
}

TEST(PortTest, ChecksVersions) {
    EXPECT_EQ(Error(With("versions", "[]")), "versions: missing or empty; a port names the builds it was made for");
    Json json = Minimal();
    json.erase("versions");
    EXPECT_EQ(Error(json), "versions: missing or empty; a port names the builds it was made for");
    EXPECT_EQ(Error(With("versions", R"([{"version": "1.0.0", "modules": {}}])")),
              "versions[0].modules: not an object naming at least one module");
    json = Minimal();
    json["versions"][0]["modules"]["main"] = std::string(kMain.substr(0, 40));  // trailing zeros left off
    EXPECT_EQ(Error(json), "versions[0].modules.main: not a build ID of 64 hex digits, as biwa info prints it");
    json["versions"][0]["modules"]["main"] = "z" + std::string(kMain.substr(1));
    EXPECT_EQ(Error(json), "versions[0].modules.main: not a build ID of 64 hex digits, as biwa info prints it");
    json = Minimal();
    json["versions"][0]["modules"]["subsdk10"] = std::string(kMain);
    EXPECT_EQ(Error(json), "versions[0].modules.subsdk10: 'subsdk10' is no ExeFS module (rtld, main, subsdk0-9, sdk)");
    json = Minimal();
    json["versions"][0]["modules"]["main"] = "0123456789ABCDEF0123456789ABCDEF01234567000000000000000000000000";
    const biwa::Result<Port> upper = ParsePort(json);
    ASSERT_TRUE(upper) << upper.error();
    EXPECT_EQ(upper->versions[0].modules.at("main"), Id(kMain));
}

TEST(PortTest, PlacesNeedTheirModulePinnedByEveryVersion) {
    EXPECT_EQ(Error(With("hooks", R"([{"module": "subsdk1", "offset": "0x100", "call": "f"}])")),
              "hooks[0]: versions[0] does not pin subsdk1's build ID, so its offsets refer to no build");
    Json json = With("patches", R"([{"module": "sdk", "offset": "0x100", "words": ["0x0"]}])");
    json["versions"].push_back(
        Json::parse(R"({"version": "1.1.0", "modules": {"main": ")" + std::string(kMain) + R"("}})"));
    EXPECT_EQ(Error(json), "patches[0]: versions[1] does not pin sdk's build ID, so its offsets refer to no build");
}

TEST(PortTest, ChecksTakeoversAndHooks) {
    EXPECT_EQ(Error(With("takeovers", R"([{"with": "f"}])")),
              R"(takeovers[0]: needs either "symbol" or "module" and "offset")");
    EXPECT_EQ(Error(With("takeovers", R"([{"symbol": "memcpy", "module": "main", "offset": "0x100", "with": "f"}])")),
              R"(takeovers[0]: needs either "symbol" or "module" and "offset")");
    EXPECT_EQ(Error(With("takeovers", R"([{"module": "main", "with": "f"}])")), "takeovers[0].offset: missing");
    EXPECT_EQ(Error(With("takeovers", R"([{"symbol": "memcpy"}])")), "takeovers[0].with: missing");
    EXPECT_EQ(Error(With("takeovers", R"([{"symbol": "memcpy", "with": "f"}, {"symbol": "memcpy", "with": "g"}])")),
              "takeovers[1]: 'memcpy' is already taken over");
    EXPECT_EQ(Error(With("takeovers", R"([{"module": "main", "offset": "0x100", "with": "f"},
                                          {"module": "main", "offset": "0x100", "with": "g"}])")),
              "takeovers[1]: main 0x100 is already taken over");
    // One function may replace several.
    EXPECT_TRUE(ParsePort(With("takeovers", R"([{"symbol": "memcpy", "with": "f"}, {"symbol": "memmove", "with": "f"},
                                                {"module": "sdk", "offset": "0x100", "with": "f"}])")));
    EXPECT_EQ(Error(With("hooks", R"([{"module": "main", "offset": "0x100", "call": "f"},
                                      {"module": "main", "offset": "0x100", "call": "g"}])")),
              "hooks[1]: main 0x100 already has a hook");
    Json json = With("takeovers", R"([{"symbol": "memcpy", "with": "f"}])");
    json["hooks"] = Json::parse(R"([{"module": "main", "offset": "0x100", "call": "f"}])");
    EXPECT_EQ(Error(json), "hooks[0].call: 'f' is also a takeover function");
}

TEST(PortTest, RejectsOverlappingPatches) {
    // Adjacent, and in different modules: fine.
    EXPECT_TRUE(ParsePort(With("patches", R"([{"module": "main", "offset": "0x108", "words": ["0x1"]},
                                              {"module": "main", "offset": "0x100", "words": ["0x2", "0x3"]},
                                              {"module": "sdk", "offset": "0x104", "words": ["0x4"]}])")));
    EXPECT_EQ(Error(With("patches", R"([{"module": "main", "offset": "0x104", "words": ["0x1"]},
                                        {"module": "sdk", "offset": "0x100", "words": ["0x1"]},
                                        {"module": "main", "offset": "0x100", "words": ["0x2", "0x3"]}])")),
              "patches[2]: overlaps patches[0] in main");
}

TEST(PortTest, MatchesTheModulesToAVersion) {
    Json json = Minimal();
    json["versions"].push_back(
        Json::parse(R"({"version": "1.1.0", "modules": {"main": ")" + std::string(kSdk) + R"("}})"));
    const biwa::Result<Port> port = ParsePort(json);
    ASSERT_TRUE(port) << port.error();

    const biwa::Result<const biwa::lift::PortVersion*> first =
        biwa::lift::MatchVersion(*port, 0x0100000000010000, {{"main", Id(kMain)}, {"sdk", Id(kSdk)}, {"rtld", {}}});
    ASSERT_TRUE(first) << first.error();
    EXPECT_EQ((*first)->version, "1.0.0");
    const biwa::Result<const biwa::lift::PortVersion*> second =
        biwa::lift::MatchVersion(*port, 0x0100000000010000, {{"main", Id(kSdk)}});
    ASSERT_TRUE(second) << second.error();
    EXPECT_EQ((*second)->version, "1.1.0");

    const auto error = [&](std::uint64_t title, const std::map<std::string, BuildId>& ids) {
        const biwa::Result<const biwa::lift::PortVersion*> version = biwa::lift::MatchVersion(*port, title, ids);
        EXPECT_FALSE(version);
        return version ? "" : version.error().message();
    };
    EXPECT_EQ(error(0x0100000000020000, {{"main", Id(kMain)}, {"sdk", Id(kSdk)}}),
              "the port is for title 0100000000010000, the work folder holds 0100000000020000");
    EXPECT_EQ(error(0x0100000000010000, {{"main", Id(kMain)}}),
              "the modules match none of the port's versions; 1.0.0: sdk is missing; 1.1.0: main has another build ID");
}

TEST(PortTest, ChecksPlacesAgainstTheModules) {
    Module main;
    main.text = {0, 0x1000};
    main.image.resize(0x3000);
    const std::map<std::string, const Module*> modules = {{"main", &main}};
    const auto check = [&](std::string_view key, std::string_view value) -> std::string {
        const biwa::Result<Port> port = ParsePort(With(key, value));
        EXPECT_TRUE(port) << port.error();
        const biwa::Status status = biwa::lift::CheckPlaces(*port, modules);
        return status ? "" : status.error().message();
    };
    EXPECT_EQ(check("entries", R"([{"module": "main", "offset": "0xffc"}])"), "");
    EXPECT_EQ(check("entries", R"([{"module": "main", "offset": "0x1000"}])"),
              "entries[0]: 0x1000..0x1004 is outside main's .text (0x0..0x1000)");
    EXPECT_EQ(check("entries", R"([{"module": "sdk", "offset": "0x0"}])"), "entries[0]: there is no module sdk");
    EXPECT_EQ(check("ignored", R"([{"module": "main", "offset": "0xff0", "size": "0x20"}])"),
              "ignored[0]: 0xff0..0x1010 is outside main's .text (0x0..0x1000)");
    EXPECT_EQ(check("patches", R"([{"module": "main", "offset": "0xff8", "words": ["0x1", "0x2"]}])"), "");
    EXPECT_EQ(check("patches", R"([{"module": "main", "offset": "0xffc", "words": ["0x1", "0x2"]}])"),
              "patches[0]: 0xffc..0x1004 is outside main's .text (0x0..0x1000)");
    EXPECT_EQ(check("hooks", R"([{"module": "main", "offset": "0x2000", "call": "f"}])"),
              "hooks[0]: 0x2000..0x2004 is outside main's .text (0x0..0x1000)");
    EXPECT_EQ(check("takeovers", R"([{"module": "main", "offset": "0x2000", "with": "f"}])"),
              "takeovers[0]: 0x2000..0x2004 is outside main's .text (0x0..0x1000)");
    const std::string table =
        R"([{"module": "main", "branch": "0x100", "table": "TABLE", "base": "BASE", "entry_size": 4, "count": 4}])";
    const auto jump_table = [&](std::string_view at, std::string_view base) {
        std::string text = table;
        text.replace(text.find("TABLE"), 5, at);
        text.replace(text.find("BASE"), 4, base);
        return check("jump_tables", text);
    };
    EXPECT_EQ(jump_table("0x2ff0", "0x104"), "");  // the table is data: anywhere in the image
    EXPECT_EQ(jump_table("0x2ff4", "0x104"),
              "jump_tables[0].table: 0x2ff4..0x3004 is outside main's image (0x0..0x3000)");
    EXPECT_EQ(jump_table("0x2000", "0x1000"),
              "jump_tables[0].base: 0x1000..0x1004 is outside main's .text (0x0..0x1000)");
}

TEST(PortTest, GivesEntriesAndTakeoversByAddressAsEntries) {
    const biwa::Result<Port> port =
        ParsePort(Json::parse(R"({
        "title_id": "0100000000010000",
        "versions": [{"version": "1.0.0", "modules": {"main": ")" +
                              std::string(kMain) + R"(", "sdk": ")" + std::string(kSdk) + R"("}}],
        "entries": [{"module": "main", "offset": "0x100"}, {"module": "sdk", "offset": "0x200"},
                    {"module": "main", "offset": "0x300"}],
        "takeovers": [{"symbol": "memcpy", "with": "f"}, {"module": "main", "offset": "0x400", "with": "g"}]
    })"));
    ASSERT_TRUE(port) << port.error();
    EXPECT_EQ(biwa::lift::ProfileEntries(*port, "main"), (std::vector<biwa::lift::Entry>{
                                                             {0x100, EntrySource::kProfile, 0},
                                                             {0x300, EntrySource::kProfile, 2},
                                                             {0x400, EntrySource::kTakeover, 1},
                                                         }));
    EXPECT_EQ(biwa::lift::ProfileEntries(*port, "sdk"),
              (std::vector<biwa::lift::Entry>{{0x200, EntrySource::kProfile, 1}}));
    EXPECT_TRUE(biwa::lift::ProfileEntries(*port, "rtld").empty());
}

TEST(PortTest, ReadsTheFile) {
    const biwa::test::TempDir dir;
    std::ofstream(dir / "port.json") << Minimal().dump();
    const biwa::Result<Port> port = biwa::lift::ReadPort(dir / "port.json");
    ASSERT_TRUE(port) << port.error();
    EXPECT_EQ(port->versions[0].version, "1.0.0");

    std::ofstream(dir / "typo.json") << With("hoks", "[]").dump();
    const biwa::Result<Port> typo = biwa::lift::ReadPort(dir / "typo.json");
    ASSERT_FALSE(typo);
    EXPECT_EQ(typo.error().message(), "typo.json: unknown key 'hoks'");
    EXPECT_FALSE(biwa::lift::ReadPort(dir / "missing.json"));
}

TEST(PortTest, GivesTheAnalysisItsIgnoredRangesAndJumpTables) {
    Json json = Minimal();
    json.update(Json::parse(R"({
        "ignored": [{"module": "main", "offset": "0x200", "size": "0x40"}, {"module": "sdk", "offset": "0x0", "size": "0x4"}],
        "jump_tables": [{"module": "main", "branch": "0x100", "table": "0x2000", "entry_size": 2, "signed": true,
                         "base": "0x104", "shift": 2, "count": 3}]
    })"));
    const biwa::Result<Port> port = ParsePort(json);
    ASSERT_TRUE(port) << port.error();
    const biwa::lift::AnalysisOptions main = biwa::lift::ProfileAnalysisOptions(*port, "main");
    ASSERT_EQ(main.ignored.size(), 1U);
    EXPECT_EQ(main.ignored[0].begin, 0x200U);
    EXPECT_EQ(main.ignored[0].end, 0x240U);
    EXPECT_EQ(main.jump_tables, (std::vector<biwa::lift::JumpTable>{{0x100, 0x2000, 0x104, 2, true, 2, 3, {}}}));
    const biwa::lift::AnalysisOptions sdk = biwa::lift::ProfileAnalysisOptions(*port, "sdk");
    EXPECT_EQ(sdk.ignored.size(), 1U);
    EXPECT_TRUE(sdk.jump_tables.empty());
}

TEST(PortTest, PatchesTheImage) {
    const biwa::Result<Port> port =
        ParsePort(With("patches", R"([{"module": "main", "offset": "0x4", "words": ["0x52800020", "0xD65F03C0"]},
                                      {"module": "sdk", "offset": "0x0", "words": ["0xFFFFFFFF"]}])"));
    ASSERT_TRUE(port) << port.error();
    Module main;
    main.image.resize(0x10);
    ASSERT_TRUE(biwa::lift::ApplyPatches(*port, "main", main));
    const std::vector<std::uint8_t> expected = {0, 0, 0, 0, 0x20, 0x00, 0x80, 0x52, 0xC0, 0x03, 0x5F, 0xD6, 0, 0, 0, 0};
    for (std::size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(main.image[i], std::byte{expected[i]}) << i;
    }
    main.image.resize(0x8);
    const biwa::Status outside = biwa::lift::ApplyPatches(*port, "main", main);
    ASSERT_FALSE(outside);
    EXPECT_EQ(outside.error().message(), "patches[0]: 0x4..0xc is outside main's image");
}

}  // namespace
