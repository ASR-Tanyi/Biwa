// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// `biwa port init <work> <port>`: a port's first port.json, from a work folder (docs/design/10-game-bring-up.md).

#include "biwa/lift/port.h"

#include <cstdint>
#include <filesystem>
#include <format>
#include <map>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

#include "biwa/cli/run.h"
#include "biwa/core/error.h"
#include "biwa/core/hex.h"
#include "biwa/core/json.h"
#include "biwa/nx/nso.h"
#include "biwa/nx/storage.h"
#include "commands.h"

namespace biwa::cli {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kUsage = "init <work> <port>";

// The version's name: the game's own (control data's display version, as `biwa extract` keeps it in
// the manifest), else the update's version number, else "base".
std::string VersionName(const Json& manifest) {
    if (manifest.contains("title") && manifest.at("title").is_object()) {
        const Json& title = manifest.at("title");
        if (title.contains("display_version") && title.at("display_version").is_string() &&
            !title.at("display_version").get<std::string>().empty()) {
            return title.at("display_version").get<std::string>();
        }
    }
    if (manifest.contains("update") && manifest.at("update").is_object() && manifest.at("update").contains("version") &&
        manifest.at("update").at("version").is_number_unsigned()) {
        return std::format("v{}", manifest.at("update").at("version").get<std::uint64_t>());
    }
    return "base";
}

int Init(const fs::path& work, const fs::path& port, std::ostream& out, std::ostream& err) {
    const fs::path file = port / "port.json";
    std::error_code ec;
    if (fs::exists(file, ec)) {
        return Report(
            "port",
            Error(Errc::kInvalidArgument, std::format("{} exists; a port is never written over", PathText(file))), err);
    }
    Result<Json> manifest = ReadJson(work / "manifest.json");
    if (!manifest) {
        return Report("port", manifest.error(), err);
    }
    const Json* title = manifest->is_object() && manifest->contains("title_id") ? &manifest->at("title_id") : nullptr;
    if (title == nullptr || !title->is_string() || title->get<std::string>().size() != 16) {
        return Report(
            "port",
            Error(Errc::kCorrupt, std::format("{}: no title_id of 16 hex digits", PathText(work / "manifest.json"))),
            err);
    }
    // Each ExeFS module's build ID, in Horizon's load order.
    Json modules = Json::object();
    for (const std::string& name : lift::ModuleNames()) {
        const fs::path path = work / "exefs" / name;
        if (!fs::is_regular_file(path, ec)) {
            continue;
        }
        Result<nx::StoragePtr> storage = nx::OpenFileStorage(path);
        if (!storage) {
            return Report("port", storage.error(), err);
        }
        Result<nx::Nso> nso = nx::ReadNso(**storage);
        if (!nso) {
            return Report("port", std::move(nso).error().WithContext(PathText(path)), err);
        }
        modules[name] = ToHex(nso->build_id);
    }
    if (modules.empty()) {
        return Report("port", Error(Errc::kNotFound, std::format("no modules in {}", PathText(work / "exefs"))), err);
    }
    Json json = Json::object();
    json["title_id"] = title->get<std::string>();
    json["versions"] = Json::array({Json{{"version", VersionName(*manifest)}, {"modules", modules}}});
    // What biwa build will read back.
    if (Result<lift::Port> parsed = lift::ParsePort(json); !parsed) {
        return Report("port", parsed.error(), err);
    }
    fs::create_directories(port, ec);
    if (ec) {
        return Report("port", Error(Errc::kIo, std::format("{}: {}", PathText(port), ec.message())), err);
    }
    if (Status written = WriteJson(file, json); !written) {
        return Report("port", written.error(), err);
    }
    out << std::format("wrote {}: title {}, version {}, {} modules\n", PathText(file), title->get<std::string>(),
                       json["versions"][0]["version"].get<std::string>(), modules.size());
    return kExitOk;
}

}  // namespace

int RunPort(Args args, std::ostream& out, std::ostream& err) {
    if (args.empty() || args[0] != "init") {
        return UsageError("port", kUsage,
                          args.empty() ? "needs a subcommand" : std::format("unknown subcommand '{}'", args[0]), err);
    }
    if (args.size() != 3) {
        return UsageError("port", kUsage, "init needs a work folder and a port folder", err);
    }
    return Init(fs::path(std::u8string(args[1].begin(), args[1].end())),
                fs::path(std::u8string(args[2].begin(), args[2].end())), out, err);
}

}  // namespace biwa::cli
