// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/port.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <format>
#include <initializer_list>
#include <limits>
#include <set>
#include <tuple>
#include <utility>

#include "biwa/core/hex.h"

namespace biwa::lift {
namespace {

std::unexpected<Error> Invalid(std::string message) { return Fail(Errc::kInvalidArgument, std::move(message)); }

// "hooks[2]: message", or the message alone for the top level.
std::unexpected<Error> InvalidAt(std::string_view where, std::string_view message) {
    return Invalid(where.empty() ? std::string(message) : std::format("{}: {}", where, message));
}

bool IsHexDigit(char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F'); }

bool IsIdentifier(std::string_view name) {
    const auto word = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_'; };
    return !name.empty() && word(name.front()) &&
           std::ranges::all_of(name, [&](char ch) { return word(ch) || (ch >= '0' && ch <= '9'); });
}

// One JSON object of the profile and where it is ("hooks[2]"), for messages. Each read fails on a
// missing key unless it has a default, and on a value of the wrong type.
class Object {
   public:
    Object(const Json& json, std::string where) : json_(json), where_(std::move(where)) {}

    // Fails unless it is an object whose keys are all among `known`.
    [[nodiscard]] Status Keys(std::initializer_list<std::string_view> known) const {
        if (!json_.is_object()) {
            return InvalidAt(where_, "not an object");
        }
        for (const auto& item : json_.items()) {
            if (std::ranges::find(known, item.key()) == known.end()) {
                return InvalidAt(where_, std::format("unknown key '{}'", item.key()));
            }
        }
        return {};
    }

    [[nodiscard]] bool Has(std::string_view key) const { return json_.contains(key); }
    [[nodiscard]] std::string Where(std::string_view key) const {
        return where_.empty() ? std::string(key) : std::format("{}.{}", where_, key);
    }
    [[nodiscard]] Object Child(std::string_view key) const { return {json_.at(key), Where(key)}; }

    [[nodiscard]] Status String(std::string_view key, std::string& out) const {
        BIWA_RETURN_IF_ERROR(Need(key));
        return StringValue(json_.at(key), Where(key), out);
    }
    // A string, or nothing when absent or null.
    [[nodiscard]] Status OptionalString(std::string_view key, std::optional<std::string>& out) const {
        if (!Has(key) || json_.at(key).is_null()) {
            out.reset();
            return {};
        }
        return StringValue(json_.at(key), Where(key), out.emplace());
    }
    [[nodiscard]] Status Bool(std::string_view key, bool& out) const {  // keeps `out` when absent
        if (!Has(key)) {
            return {};
        }
        if (!json_.at(key).is_boolean()) {
            return Invalid(std::format("{}: not true or false", Where(key)));
        }
        out = json_.at(key).get<bool>();
        return {};
    }
    // A non-negative integer up to `max`.
    [[nodiscard]] Status Integer(std::string_view key, std::uint64_t max, std::uint64_t& out) const {
        BIWA_RETURN_IF_ERROR(Need(key));
        const Json& value = json_.at(key);
        if (!value.is_number_integer() || (!value.is_number_unsigned() && value.get<std::int64_t>() < 0)) {
            return Invalid(std::format("{}: not a non-negative integer", Where(key)));
        }
        out = value.get<std::uint64_t>();
        if (out > max) {
            return Invalid(std::format("{}: {} is more than {}", Where(key), out, max));
        }
        return {};
    }
    [[nodiscard]] Status Hex(std::string_view key, std::uint64_t& out) const {
        BIWA_RETURN_IF_ERROR(Need(key));
        return HexValue(json_.at(key), Where(key), out);
    }
    // A hex offset or size that is a multiple of `align`.
    [[nodiscard]] Status Aligned(std::string_view key, std::uint64_t align, std::uint64_t& out) const {
        BIWA_RETURN_IF_ERROR(Hex(key, out));
        if (out % align != 0) {
            return Invalid(std::format("{}: {:#x} is not a multiple of {}", Where(key), out, align));
        }
        return {};
    }
    [[nodiscard]] Status Location(std::string_view offset_key, PortLocation& out) const {
        BIWA_RETURN_IF_ERROR(String("module", out.module));
        if (std::ranges::find(ModuleNames(), out.module) == ModuleNames().end()) {
            return Invalid(
                std::format("{}: '{}' is no ExeFS module (rtld, main, subsdk0-9, sdk)", Where("module"), out.module));
        }
        return Aligned(offset_key, 4, out.offset);
    }
    // A C identifier: a hook or takeover function.
    [[nodiscard]] Status Identifier(std::string_view key, std::string& out) const {
        BIWA_RETURN_IF_ERROR(String(key, out));
        if (!IsIdentifier(out)) {
            return Invalid(std::format("{}: '{}' is not a C identifier", Where(key), out));
        }
        return {};
    }
    // Each element of the array at `key`, none when absent, as an Object "key[i]" given to `read`.
    template <class Read>
    [[nodiscard]] Status Each(std::string_view key, Read read) const {
        if (!Has(key)) {
            return {};
        }
        const Json& array = json_.at(key);
        if (!array.is_array()) {
            return Invalid(std::format("{}: not an array", Where(key)));
        }
        for (std::size_t i = 0; i < array.size(); ++i) {
            BIWA_RETURN_IF_ERROR(read(Object(array[i], std::format("{}[{}]", Where(key), i))));
        }
        return {};
    }

    [[nodiscard]] const Json& json() const { return json_; }
    [[nodiscard]] const std::string& Name() const { return where_; }

    static Status StringValue(const Json& value, const std::string& where, std::string& out) {
        if (!value.is_string()) {
            return Invalid(std::format("{}: not a string", where));
        }
        out = value.get<std::string>();
        return {};
    }
    // "0x1234": hex digits after 0x, at most 64 bits.
    static Status HexValue(const Json& value, const std::string& where, std::uint64_t& out) {
        std::string text;
        BIWA_RETURN_IF_ERROR(StringValue(value, where, text));
        const std::string_view digits = std::string_view(text).substr(text.starts_with("0x") ? 2 : 0);
        if (!text.starts_with("0x") || digits.empty() || !std::ranges::all_of(digits, IsHexDigit) ||
            std::from_chars(digits.data(), digits.data() + digits.size(), out, 16).ec != std::errc()) {
            return Invalid(std::format("{}: '{}' is not a hex number like \"0x1234\"", where, text));
        }
        return {};
    }

   private:
    const Json& json_;
    std::string where_;

    [[nodiscard]] Status Need(std::string_view key) const {
        if (!Has(key)) {
            return Invalid(std::format("{}: missing", Where(key)));
        }
        return {};
    }
};

Status ReadVersion(const Object& object, PortVersion& version) {
    BIWA_RETURN_IF_ERROR(object.Keys({"version", "modules"}));
    BIWA_RETURN_IF_ERROR(object.String("version", version.version));
    if (!object.Has("modules") || !object.json().at("modules").is_object() || object.json().at("modules").empty()) {
        return Invalid(std::format("{}: not an object naming at least one module", object.Where("modules")));
    }
    const Object modules = object.Child("modules");
    for (const auto& item : modules.json().items()) {
        const std::string where = modules.Where(item.key());
        if (std::ranges::find(ModuleNames(), item.key()) == ModuleNames().end()) {
            return Invalid(std::format("{}: '{}' is no ExeFS module (rtld, main, subsdk0-9, sdk)", where, item.key()));
        }
        std::string text;
        BIWA_RETURN_IF_ERROR(Object::StringValue(item.value(), where, text));
        const Result<std::vector<std::uint8_t>> bytes = ParseHex(text);
        if (text.size() != 64 || !bytes) {
            return Invalid(std::format("{}: not a build ID of 64 hex digits, as biwa info prints it", where));
        }
        BuildId id{};
        std::ranges::copy(*bytes, id.begin());
        version.modules.emplace(item.key(), id);
    }
    return {};
}

Status ReadJumpTable(const Object& object, PortJumpTable& table) {
    BIWA_RETURN_IF_ERROR(object.Keys({"module", "branch", "table", "base", "entry_size", "signed", "shift", "count"}));
    BIWA_RETURN_IF_ERROR(object.Location("branch", table.branch));
    std::uint64_t entry_size = 0;
    BIWA_RETURN_IF_ERROR(object.Integer("entry_size", 4, entry_size));
    if (entry_size != 1 && entry_size != 2 && entry_size != 4) {
        return Invalid(std::format("{}: {} is not 1, 2 or 4", object.Where("entry_size"), entry_size));
    }
    table.entry_size = static_cast<unsigned>(entry_size);
    BIWA_RETURN_IF_ERROR(object.Aligned("table", entry_size, table.table));
    BIWA_RETURN_IF_ERROR(object.Aligned("base", 4, table.base));
    BIWA_RETURN_IF_ERROR(object.Bool("signed", table.is_signed));
    std::uint64_t shift = 0;
    if (object.Has("shift")) {
        BIWA_RETURN_IF_ERROR(object.Integer("shift", 63, shift));
    }
    table.shift = static_cast<unsigned>(shift);
    BIWA_RETURN_IF_ERROR(object.Integer("count", std::numeric_limits<std::uint32_t>::max(), table.count));
    if (table.count == 0) {
        return Invalid(std::format("{}: 0 entries", object.Where("count")));
    }
    return {};
}

Status ReadTakeover(const Object& object, PortTakeover& takeover) {
    BIWA_RETURN_IF_ERROR(object.Keys({"symbol", "module", "offset", "with"}));
    BIWA_RETURN_IF_ERROR(object.Identifier("with", takeover.with));
    const bool by_symbol = object.Has("symbol");
    const bool by_address = object.Has("module") || object.Has("offset");
    if (by_symbol == by_address) {
        return Invalid(std::format("{}: needs either \"symbol\" or \"module\" and \"offset\"", object.Name()));
    }
    if (by_symbol) {
        BIWA_RETURN_IF_ERROR(object.String("symbol", takeover.symbol));
        if (takeover.symbol.empty()) {
            return Invalid(std::format("{}: empty", object.Where("symbol")));
        }
        return {};
    }
    return object.Location("offset", takeover.at.emplace());
}

Status ReadPatch(const Object& object, PortPatch& patch) {
    BIWA_RETURN_IF_ERROR(object.Keys({"module", "offset", "words"}));
    BIWA_RETURN_IF_ERROR(object.Location("offset", patch.at));
    if (!object.Has("words") || !object.json().at("words").is_array() || object.json().at("words").empty()) {
        return Invalid(std::format("{}: not an array of at least one word", object.Where("words")));
    }
    const Json& words = object.json().at("words");
    for (std::size_t i = 0; i < words.size(); ++i) {
        const std::string where = std::format("{}[{}]", object.Where("words"), i);
        std::uint64_t word = 0;
        BIWA_RETURN_IF_ERROR(Object::HexValue(words[i], where, word));
        if (word > std::numeric_limits<std::uint32_t>::max()) {
            return Invalid(std::format("{}: {:#x} is wider than 32 bits", where, word));
        }
        patch.words.push_back(static_cast<std::uint32_t>(word));
    }
    return {};
}

Status ReadRuntime(const Object& object, PortRuntime& runtime) {
    BIWA_RETURN_IF_ERROR(object.Keys({"core_model", "safepoints", "strict_fp", "strict_state", "nvn_api",
                                      "report_system_version", "shader_discovery"}));
    BIWA_RETURN_IF_ERROR(object.Bool("core_model", runtime.core_model));
    BIWA_RETURN_IF_ERROR(object.Bool("safepoints", runtime.safepoints));
    BIWA_RETURN_IF_ERROR(object.Bool("strict_fp", runtime.strict_fp));
    BIWA_RETURN_IF_ERROR(object.Bool("strict_state", runtime.strict_state));
    if (object.Has("nvn_api")) {
        BIWA_RETURN_IF_ERROR(object.String("nvn_api", runtime.nvn_api));
    }
    if (object.Has("report_system_version")) {
        BIWA_RETURN_IF_ERROR(object.String("report_system_version", runtime.report_system_version));
    }
    return object.OptionalString("shader_discovery", runtime.shader_discovery);
}

Status ReadFields(const Object& root, Port& port) {
    BIWA_RETURN_IF_ERROR(root.Keys({"title_id", "versions", "entries", "ignored", "jump_tables", "takeovers", "hooks",
                                    "patches", "nros", "accept", "runtime"}));
    std::string title;
    BIWA_RETURN_IF_ERROR(root.String("title_id", title));
    if (title.size() != 16 || !std::ranges::all_of(title, IsHexDigit)) {
        return Invalid(std::format("title_id: '{}' is not 16 hex digits", title));
    }
    std::from_chars(title.data(), title.data() + title.size(), port.title_id, 16);

    BIWA_RETURN_IF_ERROR(
        root.Each("versions", [&](const Object& object) { return ReadVersion(object, port.versions.emplace_back()); }));
    if (port.versions.empty()) {
        return Invalid("versions: missing or empty; a port names the builds it was made for");
    }
    BIWA_RETURN_IF_ERROR(root.Each("entries", [&](const Object& object) -> Status {
        BIWA_RETURN_IF_ERROR(object.Keys({"module", "offset"}));
        return object.Location("offset", port.entries.emplace_back());
    }));
    BIWA_RETURN_IF_ERROR(root.Each("ignored", [&](const Object& object) -> Status {
        BIWA_RETURN_IF_ERROR(object.Keys({"module", "offset", "size"}));
        PortRange& range = port.ignored.emplace_back();
        BIWA_RETURN_IF_ERROR(object.Location("offset", range.at));
        BIWA_RETURN_IF_ERROR(object.Aligned("size", 4, range.size));
        if (range.size == 0) {
            return Invalid(std::format("{}: 0 bytes", object.Where("size")));
        }
        return {};
    }));
    BIWA_RETURN_IF_ERROR(root.Each(
        "jump_tables", [&](const Object& object) { return ReadJumpTable(object, port.jump_tables.emplace_back()); }));
    BIWA_RETURN_IF_ERROR(root.Each(
        "takeovers", [&](const Object& object) { return ReadTakeover(object, port.takeovers.emplace_back()); }));
    BIWA_RETURN_IF_ERROR(root.Each("hooks", [&](const Object& object) -> Status {
        BIWA_RETURN_IF_ERROR(object.Keys({"module", "offset", "call"}));
        PortHook& hook = port.hooks.emplace_back();
        BIWA_RETURN_IF_ERROR(object.Location("offset", hook.at));
        return object.Identifier("call", hook.call);
    }));
    BIWA_RETURN_IF_ERROR(
        root.Each("patches", [&](const Object& object) { return ReadPatch(object, port.patches.emplace_back()); }));
    BIWA_RETURN_IF_ERROR(root.Each("nros", [&](const Object& object) -> Status {
        BIWA_RETURN_IF_ERROR(object.Keys({"path"}));
        std::string& path = port.nros.emplace_back();
        BIWA_RETURN_IF_ERROR(object.String("path", path));
        if (!path.starts_with('/')) {
            return Invalid(std::format("{}: '{}' is not a RomFS path starting with /", object.Where("path"), path));
        }
        return {};
    }));
    BIWA_RETURN_IF_ERROR(root.Each("accept", [&](const Object& object) -> Status {
        BIWA_RETURN_IF_ERROR(object.Keys({"service", "command"}));
        PortAccept& accept = port.accept.emplace_back();
        BIWA_RETURN_IF_ERROR(object.String("service", accept.service));
        if (accept.service.empty() || accept.service.size() > 8) {
            return Invalid(std::format("{}: '{}' is not a service name of 1 to 8 characters", object.Where("service"),
                                       accept.service));
        }
        std::uint64_t command = 0;
        BIWA_RETURN_IF_ERROR(object.Integer("command", std::numeric_limits<std::uint32_t>::max(), command));
        accept.command = static_cast<std::uint32_t>(command);
        return {};
    }));
    if (root.Has("runtime")) {
        BIWA_RETURN_IF_ERROR(ReadRuntime(root.Child("runtime"), port.runtime));
    }
    return {};
}

// What ParsePort checks across fields.
Status CheckConsistent(const Port& port) {
    // Every module a place names is pinned by every version.
    const auto pinned = [&](const PortLocation& at, const std::string& where) -> Status {
        for (std::size_t v = 0; v < port.versions.size(); ++v) {
            if (!port.versions[v].modules.contains(at.module)) {
                return Invalid(
                    std::format("{}: versions[{}] does not pin {}'s build ID, so its offsets refer to no "
                                "build",
                                where, v, at.module));
            }
        }
        return {};
    };
    for (std::size_t i = 0; i < port.entries.size(); ++i) {
        BIWA_RETURN_IF_ERROR(pinned(port.entries[i], std::format("entries[{}]", i)));
    }
    for (std::size_t i = 0; i < port.ignored.size(); ++i) {
        BIWA_RETURN_IF_ERROR(pinned(port.ignored[i].at, std::format("ignored[{}]", i)));
    }
    for (std::size_t i = 0; i < port.jump_tables.size(); ++i) {
        BIWA_RETURN_IF_ERROR(pinned(port.jump_tables[i].branch, std::format("jump_tables[{}]", i)));
    }
    std::set<std::string> takeover_symbols;
    std::set<std::pair<std::string, std::uint64_t>> takeover_places;
    std::set<std::string> takeover_functions;
    for (std::size_t i = 0; i < port.takeovers.size(); ++i) {
        const PortTakeover& takeover = port.takeovers[i];
        const std::string where = std::format("takeovers[{}]", i);
        if (takeover.at) {
            BIWA_RETURN_IF_ERROR(pinned(*takeover.at, where));
            if (!takeover_places.emplace(takeover.at->module, takeover.at->offset).second) {
                return Invalid(
                    std::format("{}: {} {:#x} is already taken over", where, takeover.at->module, takeover.at->offset));
            }
        } else if (!takeover_symbols.insert(takeover.symbol).second) {
            return Invalid(std::format("{}: '{}' is already taken over", where, takeover.symbol));
        }
        takeover_functions.insert(takeover.with);
    }
    std::set<std::pair<std::string, std::uint64_t>> hook_places;
    for (std::size_t i = 0; i < port.hooks.size(); ++i) {
        const PortHook& hook = port.hooks[i];
        const std::string where = std::format("hooks[{}]", i);
        BIWA_RETURN_IF_ERROR(pinned(hook.at, where));
        if (!hook_places.emplace(hook.at.module, hook.at.offset).second) {
            return Invalid(std::format("{}: {} {:#x} already has a hook", where, hook.at.module, hook.at.offset));
        }
        // A takeover is void f(BiwaCpu*, uint64_t), a hook void f(BiwaCpu*): one name cannot be both.
        if (takeover_functions.contains(hook.call)) {
            return Invalid(std::format("{}.call: '{}' is also a takeover function", where, hook.call));
        }
    }
    // Patches: [offset, offset + 4 * words) apart in each module.
    std::vector<std::size_t> order(port.patches.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
        BIWA_RETURN_IF_ERROR(pinned(port.patches[i].at, std::format("patches[{}]", i)));
    }
    std::ranges::sort(order, [&](std::size_t a, std::size_t b) {
        return std::tie(port.patches[a].at.module, port.patches[a].at.offset) <
               std::tie(port.patches[b].at.module, port.patches[b].at.offset);
    });
    for (std::size_t k = 1; k < order.size(); ++k) {
        const PortPatch& before = port.patches[order[k - 1]];
        const PortPatch& after = port.patches[order[k]];
        if (before.at.module == after.at.module && before.at.offset + (4 * before.words.size()) > after.at.offset) {
            return Invalid(std::format("patches[{}]: overlaps patches[{}] in {}", std::max(order[k - 1], order[k]),
                                       std::min(order[k - 1], order[k]), after.at.module));
        }
    }
    return {};
}

}  // namespace

const std::vector<std::string>& ModuleNames() {
    static const std::vector<std::string> kNames = {"rtld",    "main",    "subsdk0", "subsdk1", "subsdk2",
                                                    "subsdk3", "subsdk4", "subsdk5", "subsdk6", "subsdk7",
                                                    "subsdk8", "subsdk9", "sdk"};
    return kNames;
}

Result<Port> ParsePort(const Json& json) {
    Port port;
    BIWA_RETURN_IF_ERROR(ReadFields(Object(json, ""), port));
    BIWA_RETURN_IF_ERROR(CheckConsistent(port));
    return port;
}

Result<Port> ReadPort(const std::filesystem::path& path) {
    Result<Json> json = ReadJson(path);
    if (!json) {
        return std::unexpected(std::move(json).error());
    }
    Result<Port> port = ParsePort(*json);
    if (!port) {
        return std::unexpected(std::move(port).error().WithContext(path.filename().string()));
    }
    return port;
}

Result<const PortVersion*> MatchVersion(const Port& port, std::uint64_t title_id,
                                        const std::map<std::string, BuildId>& build_ids) {
    if (title_id != port.title_id) {
        return Invalid(
            std::format("the port is for title {:016X}, the work folder holds {:016X}", port.title_id, title_id));
    }
    std::string reasons;
    for (const PortVersion& version : port.versions) {
        const auto differs = std::ranges::find_if(version.modules, [&](const auto& pin) {
            const auto found = build_ids.find(pin.first);
            return found == build_ids.end() || found->second != pin.second;
        });
        if (differs == version.modules.end()) {
            return &version;
        }
        reasons += std::format("; {}: {} {}", version.version, differs->first,
                               build_ids.contains(differs->first) ? "has another build ID" : "is missing");
    }
    return Invalid(std::format("the modules match none of the port's versions{}", reasons));
}

Status CheckPlaces(const Port& port, const std::map<std::string, const Module*>& modules) {
    // [offset, offset + size) inside the module's .text (or its image, when `code` is false).
    const auto inside = [&](const PortLocation& at, std::uint64_t size, bool code, const std::string& where) -> Status {
        const auto found = modules.find(at.module);
        if (found == modules.end()) {
            return Invalid(std::format("{}: there is no module {}", where, at.module));
        }
        const Module& module = *found->second;
        const Range range = code ? module.text : Range{0, module.image.size()};
        if (at.offset < range.begin || at.offset > range.end || size > range.end - at.offset) {
            return Invalid(std::format("{}: {:#x}..{:#x} is outside {}'s {} ({:#x}..{:#x})", where, at.offset,
                                       at.offset + size, at.module, code ? ".text" : "image", range.begin, range.end));
        }
        return {};
    };
    for (std::size_t i = 0; i < port.entries.size(); ++i) {
        BIWA_RETURN_IF_ERROR(inside(port.entries[i], 4, true, std::format("entries[{}]", i)));
    }
    for (std::size_t i = 0; i < port.ignored.size(); ++i) {
        BIWA_RETURN_IF_ERROR(inside(port.ignored[i].at, port.ignored[i].size, true, std::format("ignored[{}]", i)));
    }
    for (std::size_t i = 0; i < port.jump_tables.size(); ++i) {
        const PortJumpTable& table = port.jump_tables[i];
        const std::string where = std::format("jump_tables[{}]", i);
        BIWA_RETURN_IF_ERROR(inside(table.branch, 4, true, where + ".branch"));
        BIWA_RETURN_IF_ERROR(inside({table.branch.module, table.base}, 4, true, where + ".base"));
        BIWA_RETURN_IF_ERROR(
            inside({table.branch.module, table.table}, table.count * table.entry_size, false, where + ".table"));
    }
    for (std::size_t i = 0; i < port.takeovers.size(); ++i) {
        if (const std::optional<PortLocation>& at = port.takeovers[i].at) {
            BIWA_RETURN_IF_ERROR(inside(*at, 4, true, std::format("takeovers[{}]", i)));
        }
    }
    for (std::size_t i = 0; i < port.hooks.size(); ++i) {
        BIWA_RETURN_IF_ERROR(inside(port.hooks[i].at, 4, true, std::format("hooks[{}]", i)));
    }
    for (std::size_t i = 0; i < port.patches.size(); ++i) {
        BIWA_RETURN_IF_ERROR(
            inside(port.patches[i].at, 4 * port.patches[i].words.size(), true, std::format("patches[{}]", i)));
    }
    return {};
}

std::vector<Entry> ProfileEntries(const Port& port, std::string_view module) {
    std::vector<Entry> entries;
    for (std::size_t i = 0; i < port.entries.size(); ++i) {
        if (port.entries[i].module == module) {
            entries.push_back({.address = port.entries[i].offset, .source = EntrySource::kProfile, .from = i});
        }
    }
    for (std::size_t i = 0; i < port.takeovers.size(); ++i) {
        if (const std::optional<PortLocation>& at = port.takeovers[i].at; at && at->module == module) {
            entries.push_back({.address = at->offset, .source = EntrySource::kTakeover, .from = i});
        }
    }
    return entries;
}

AnalysisOptions ProfileAnalysisOptions(const Port& port, std::string_view module) {
    AnalysisOptions options;
    for (const PortRange& range : port.ignored) {
        if (range.at.module == module) {
            options.ignored.push_back({.begin = range.at.offset, .end = range.at.offset + range.size});
        }
    }
    for (const PortJumpTable& table : port.jump_tables) {
        if (table.branch.module == module) {
            options.jump_tables.push_back({.branch = table.branch.offset,
                                           .table = table.table,
                                           .base = table.base,
                                           .entry_size = table.entry_size,
                                           .is_signed = table.is_signed,
                                           .shift = table.shift,
                                           .count = table.count,
                                           .targets = {}});
        }
    }
    return options;
}

Status ApplyPatches(const Port& port, std::string_view module, Module& target) {
    for (std::size_t i = 0; i < port.patches.size(); ++i) {
        const PortPatch& patch = port.patches[i];
        if (patch.at.module != module) {
            continue;
        }
        const std::uint64_t size = 4 * patch.words.size();
        if (patch.at.offset > target.image.size() || size > target.image.size() - patch.at.offset) {
            return Invalid(std::format("patches[{}]: {:#x}..{:#x} is outside {}'s image", i, patch.at.offset,
                                       patch.at.offset + size, module));
        }
        for (std::size_t w = 0; w < patch.words.size(); ++w) {
            const std::uint32_t word = patch.words[w];
            for (std::size_t b = 0; b < 4; ++b) {
                target.image[patch.at.offset + (4 * w) + b] = static_cast<std::byte>(word >> (8 * b));
            }
        }
    }
    return {};
}

}  // namespace biwa::lift
