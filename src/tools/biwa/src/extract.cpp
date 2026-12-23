// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// `biwa extract`: turns a game's dumps, NSPs or XCIs (the base game, its update, add-on content),
// into a work folder (docs/design/03-extract.md, "The work folder").

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <format>
#include <iterator>
#include <optional>
#include <ostream>
#include <string>
#include <system_error>
#include <vector>

#include "biwa/cli/run.h"
#include "biwa/core/file.h"
#include "biwa/core/hex.h"
#include "biwa/core/json.h"
#include "biwa/core/sha256.h"
#include "biwa/core/version.h"
#include "biwa/nx/cnmt.h"
#include "biwa/nx/content.h"
#include "biwa/nx/keys.h"
#include "biwa/nx/nacp.h"
#include "biwa/nx/nca.h"
#include "biwa/nx/npdm.h"
#include "biwa/nx/nso.h"
#include "biwa/nx/package.h"
#include "biwa/nx/pfs0.h"
#include "biwa/nx/romfs.h"
#include "biwa/nx/storage.h"
#include "commands.h"

namespace biwa::cli {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kUsage = "-k <prod.keys> -o <work> [--no-verify] [-j N] <nsp or xci>...";

struct OpenedNca {
    std::string name;
    nx::StoragePtr storage;
    nx::NcaHeader header;
};

// One title of an input: its content meta, and the input's NCAs.
struct Package {
    fs::path path;
    std::vector<OpenedNca> ncas;
    nx::Cnmt cnmt;
};

std::string TitleText(std::uint64_t id) { return std::format("{:016X}", id); }

Result<std::vector<std::byte>> ReadAll(const nx::Storage& storage) {
    std::vector<std::byte> bytes(static_cast<std::size_t>(storage.Size()));
    BIWA_RETURN_IF_ERROR(storage.Read(0, bytes));
    return bytes;
}

// The content meta in a meta NCA.
Result<nx::Cnmt> ReadMeta(const OpenedNca& meta, const nx::KeySet& keys, const nx::TicketMap& tickets,
                          nx::HashCheck check) {
    if (meta.header.sections.empty()) {
        return Fail(Errc::kCorrupt, "no sections");
    }
    Result<nx::StoragePtr> fs =
        nx::OpenSectionFs(meta.storage, meta.header, meta.header.sections[0], keys, tickets, check);
    if (!fs) {
        return std::unexpected(std::move(fs).error());
    }
    Result<nx::Pfs0> files = nx::Pfs0::Open(std::move(*fs));
    if (!files) {
        return std::unexpected(std::move(files).error());
    }
    const auto entry =
        std::ranges::find_if(files->entries(), [](const nx::Pfs0Entry& e) { return e.name.ends_with(".cnmt"); });
    if (entry == files->entries().end()) {
        return Fail(Errc::kCorrupt, "no .cnmt file");
    }
    const Result<nx::StoragePtr> storage = files->OpenEntry(*entry);
    if (!storage) {
        return std::unexpected(storage.error());
    }
    const Result<std::vector<std::byte>> bytes = ReadAll(**storage);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    return nx::ParseCnmt(*bytes);
}

// Opens an NSP or an XCI: reads its tickets into `tickets`, every NCA header, and the content metas.
// A title for each meta: a game card may hold an update and add-on content beside the game.
Result<std::vector<Package>> OpenPackages(const fs::path& path, const nx::KeySet& keys, nx::TicketMap& tickets,
                                          nx::HashCheck check, std::ostream& err) {
    Result<nx::StoragePtr> storage = nx::OpenFileStorage(path);
    if (!storage) {
        return std::unexpected(std::move(storage).error());
    }
    const Result<nx::GamePackage> opened = nx::OpenGamePackage(std::move(*storage));
    if (!opened) {
        return std::unexpected(Error(opened.error()).WithContext(PathText(path)));
    }
    const nx::Pfs0& files = opened->files;
    tickets.merge(nx::ReadTickets(files, [&](std::string_view name, const Error& error) {
        err << "biwa extract: warning: " << name << ": " << error.message() << '\n';
    }));

    std::vector<OpenedNca> ncas;
    for (const nx::Pfs0Entry& entry : files.entries()) {
        if (!entry.name.ends_with(".nca")) {
            continue;
        }
        Result<nx::StoragePtr> nca = files.OpenEntry(entry);
        Result<nx::NcaHeader> header =
            nca ? nx::ReadNcaHeader(**nca, keys) : Result<nx::NcaHeader>(std::unexpected(nca.error()));
        if (!header) {
            return std::unexpected(std::move(header).error().WithContext(entry.name));
        }
        ncas.push_back({entry.name, std::move(*nca), std::move(*header)});
    }

    std::vector<Package> packages;
    for (const OpenedNca& nca : ncas) {
        if (nca.header.content_type != nx::NcaContentType::kMeta) {
            continue;
        }
        Result<nx::Cnmt> cnmt = ReadMeta(nca, keys, tickets, check);
        if (!cnmt) {
            return std::unexpected(std::move(cnmt).error().WithContext(nca.name));
        }
        packages.push_back({.path = path, .ncas = ncas, .cnmt = std::move(*cnmt)});
    }
    if (packages.empty()) {
        return Failf(Errc::kInvalidArgument, "{} has no meta NCA", PathText(path));
    }
    return packages;
}

// The NCA the content meta lists for `type`, or nullptr if it lists none.
Result<const OpenedNca*> FindContent(const Package& package, nx::ContentType type) {
    const auto record = std::ranges::find(package.cnmt.contents, type, &nx::ContentRecord::type);
    if (record == package.cnmt.contents.end()) {
        return nullptr;
    }
    const std::string name = ToHex(record->id) + ".nca";
    const auto nca = std::ranges::find(package.ncas, name, &OpenedNca::name);
    if (nca == package.ncas.end()) {
        return Failf(Errc::kCorrupt, "{} lists {} but does not contain it", PathText(package.path), name);
    }
    return &*nca;
}

// The inputs, sorted out by what they are.
struct Inputs {
    Package base;
    std::optional<Package> update;
    std::vector<Package> dlc;
};

// Of several updates, or several versions of one add-on content, the latest is the one kept: a game
// card may hold an update older than the one given with it.
Result<Inputs> SortInputs(std::vector<Package> packages) {
    std::optional<Package> update;
    std::vector<Package> dlc;
    const auto application =
        std::ranges::find(packages, nx::ContentMetaType::kApplication, [](const Package& p) { return p.cnmt.type; });
    if (application == packages.end()) {
        return Fail(Errc::kInvalidArgument, "the base game's NSP or XCI is needed");
    }
    const std::uint64_t title = application->cnmt.title_id;
    for (Package& package : packages) {
        const std::string file = PathText(package.path.filename());
        const bool addition =
            package.cnmt.type == nx::ContentMetaType::kPatch || package.cnmt.type == nx::ContentMetaType::kAddOnContent;
        if (addition && package.cnmt.related_title_id != title) {
            return Failf(Errc::kInvalidArgument, "{} is for {}, not for {}", file,
                         TitleText(package.cnmt.related_title_id), TitleText(title));
        }
        switch (package.cnmt.type) {
            case nx::ContentMetaType::kApplication:
                if (&package != &*application) {
                    return Failf(Errc::kInvalidArgument, "{}: only one base game at a time", file);
                }
                break;
            case nx::ContentMetaType::kPatch:
                if (!update || update->cnmt.version < package.cnmt.version) {
                    update = std::move(package);
                }
                break;
            case nx::ContentMetaType::kAddOnContent: {
                const auto same = std::ranges::find(dlc, package.cnmt.title_id,
                                                    [](const Package& other) { return other.cnmt.title_id; });
                if (same == dlc.end()) {
                    dlc.push_back(std::move(package));
                } else if (same->cnmt.version < package.cnmt.version) {
                    *same = std::move(package);
                }
                break;
            }
            default:
                return Failf(Errc::kUnsupported, "{}: {} packages are not supported", file,
                             nx::ContentMetaTypeName(package.cnmt.type));
        }
    }
    Inputs inputs{std::move(*application), std::move(update), std::move(dlc)};
    return inputs;
}

Json SegmentJson(const nx::NsoSegment& segment) {
    return Json{{"memory_offset", segment.memory_offset},
                {"size", segment.size},
                {"file_size", segment.file_size},
                {"compressed", segment.compressed}};
}

Json ModuleJson(std::string_view name, const nx::Nso& nso) {
    Json json{{"name", name},
              {"build_id", ToHex(nso.build_id)},
              {"image_size", nso.image.size()},
              {"bss_size", nso.bss_size},
              {"segments",
               {{"text", SegmentJson(nso.segment(nx::NsoSegmentKind::kText))},
                {"rodata", SegmentJson(nso.segment(nx::NsoSegmentKind::kRodata))},
                {"data", SegmentJson(nso.segment(nx::NsoSegmentKind::kData))}}}};
    if (nso.mod0) {
        json["mod0"] = Json{{"offset", nso.mod0->offset},
                            {"dynamic", nso.mod0->dynamic},
                            {"bss_start", nso.mod0->bss_start},
                            {"bss_end", nso.mod0->bss_end},
                            {"eh_frame_hdr_start", nso.mod0->eh_frame_hdr_start},
                            {"eh_frame_hdr_end", nso.mod0->eh_frame_hdr_end},
                            {"module_object", nso.mod0->module_object}};
    } else {
        json["mod0"] = nullptr;
    }
    return json;
}

Json NpdmJson(const nx::Npdm& npdm) {
    const nx::KernelCapabilities& caps = npdm.capabilities;
    Json svcs = Json::array();
    for (std::size_t i = 0; i < caps.svcs.size(); ++i) {
        if (caps.svcs.test(i)) {
            svcs.push_back(i);
        }
    }
    Json json{{"name", npdm.name},
              {"program_id", TitleText(npdm.program_id)},
              {"is_64bit", npdm.is_64bit},
              {"address_space_type", npdm.address_space_type},
              {"main_thread",
               {{"priority", npdm.main_thread_priority},
                {"core", npdm.main_thread_core},
                {"stack_size", npdm.main_thread_stack_size}}},
              {"system_resource_size", npdm.system_resource_size}};
    if (caps.thread_info) {
        json["thread_priorities"] = {{"highest", caps.thread_info->highest_priority},
                                     {"lowest", caps.thread_info->lowest_priority}};
        json["cores"] = {{"min", caps.thread_info->min_core}, {"max", caps.thread_info->max_core}};
    }
    json["svcs"] = std::move(svcs);
    json["services"] = npdm.services;
    auto optional = [&](std::string_view key, const std::optional<std::uint32_t>& value) {
        json[key] = value ? Json(*value) : Json(nullptr);
    };
    optional("kernel_version", caps.kernel_version);
    optional("handle_table_size", caps.handle_table_size);
    optional("program_type", caps.program_type);
    optional("debug_flags", caps.debug_flags);
    return json;
}

Json InputJson(const Package& package) {
    Json contents = Json::array();
    for (const nx::ContentRecord& record : package.cnmt.contents) {
        contents.push_back(
            {{"type", nx::ContentTypeName(record.type)}, {"id", ToHex(record.id)}, {"size", record.size}});
    }
    return Json{{"file", PathText(package.path.filename())},
                {"type", nx::ContentMetaTypeName(package.cnmt.type)},
                {"title_id", TitleText(package.cnmt.title_id)},
                {"version", package.cnmt.version},
                {"required_system_version", package.cnmt.required_system_version},
                {"contents", std::move(contents)}};
}

// Writes the files of the work folder and records each in the manifest's output list.
class WorkFolder {
   public:
    explicit WorkFolder(fs::path root) : root_(std::move(root)) {}

    Status Write(const std::string& relative, std::span<const std::byte> bytes) {
        const fs::path path = root_ / fs::path(relative);
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (ec) {
            return Failf(Errc::kIo, "cannot create {}: {}", PathText(path.parent_path()), ec.message());
        }
        BIWA_RETURN_IF_ERROR(WriteFileAtomic(path, bytes));
        outputs_.push_back({{"path", relative}, {"size", bytes.size()}, {"sha256", ToHex(Sha256Of(bytes))}});
        return {};
    }

    Status WriteJsonFile(const std::string& relative, const Json& json) {
        const std::string text = json.dump(2) + "\n";
        return Write(relative, std::as_bytes(std::span(text)));
    }

    // A large image: copied in pieces over several threads (hash-checked as it is read, unless
    // checks are off), written under a temporary name and renamed when complete. Its manifest
    // entry names the hash that covers it instead of a SHA-256 of the copy.
    Status CopyImage(const std::string& relative, const nx::Storage& image, const Json& source,
                     nx::CopyOptions options) {
        const fs::path path = root_ / fs::path(relative);
        fs::path part = path;
        part += ".part";
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (ec) {
            return Failf(Errc::kIo, "cannot create {}: {}", PathText(path.parent_path()), ec.message());
        }
        const Status status = [&]() -> Status {  // the file is closed when this returns
            Result<OutputFile> file = OutputFile::Create(part);
            if (!file) {
                return std::unexpected(file.error());
            }
            BIWA_RETURN_IF_ERROR(file->SetSize(image.Size()));
            BIWA_RETURN_IF_ERROR(nx::CopyStorage(image, *file, 0, options));
            return file->Close();
        }();
        if (!status) {
            fs::remove(part, ec);
            return std::unexpected(Error(status.error()).WithContext(relative));
        }
        fs::rename(part, path, ec);
        if (ec) {
            return Failf(Errc::kIo, "cannot rename {}: {}", PathText(part), ec.message());
        }
        outputs_.push_back({{"path", relative}, {"size", image.Size()}, {"source", source}});
        return {};
    }

    [[nodiscard]] const Json& outputs() const { return outputs_; }

   private:
    fs::path root_;
    Json outputs_ = Json::array();
};

// exefs/, modules/ and npdm.json, from the program NCA's ExeFS.
Status WriteExefs(const OpenedNca& program, const nx::KeySet& keys, const nx::TicketMap& tickets, nx::HashCheck check,
                  WorkFolder& work, std::ostream& out) {
    const auto section =
        std::ranges::find(program.header.sections, nx::NcaFsType::kPartitionFs, &nx::NcaSection::fs_type);
    if (section == program.header.sections.end()) {
        return Failf(Errc::kCorrupt, "{} has no ExeFS", program.name);
    }
    Result<nx::StoragePtr> fs = nx::OpenSectionFs(program.storage, program.header, *section, keys, tickets, check);
    if (!fs) {
        return std::unexpected(std::move(fs).error().WithContext(program.name));
    }
    Result<nx::Pfs0> exefs = nx::Pfs0::Open(std::move(*fs));
    if (!exefs) {
        return std::unexpected(std::move(exefs).error().WithContext(program.name + " ExeFS"));
    }
    for (const nx::Pfs0Entry& entry : exefs->entries()) {
        Result<nx::StoragePtr> file = exefs->OpenEntry(entry);
        Result<std::vector<std::byte>> bytes =
            file ? ReadAll(**file) : Result<std::vector<std::byte>>(std::unexpected(file.error()));
        if (!bytes) {
            return std::unexpected(std::move(bytes).error().WithContext("exefs/" + entry.name));
        }
        BIWA_RETURN_IF_ERROR(work.Write("exefs/" + entry.name, *bytes));
        if (entry.name == "main.npdm") {
            Result<nx::Npdm> npdm = nx::ParseNpdm(*bytes);
            if (!npdm) {
                return std::unexpected(std::move(npdm).error().WithContext("exefs/main.npdm"));
            }
            BIWA_RETURN_IF_ERROR(work.WriteJsonFile("npdm.json", NpdmJson(*npdm)));
            continue;
        }
        Result<nx::Nso> nso = nx::ReadNso(*nx::MakeMemoryStorage(std::move(*bytes)));
        if (!nso) {
            if (nso.error().code() == Errc::kInvalidArgument) {
                continue;  // not a module (e.g. the logo files some ExeFS carry)
            }
            return std::unexpected(std::move(nso).error().WithContext("exefs/" + entry.name));
        }
        BIWA_RETURN_IF_ERROR(work.Write("modules/" + entry.name + ".bin", nso->image));
        BIWA_RETURN_IF_ERROR(work.WriteJsonFile("modules/" + entry.name + ".json", ModuleJson(entry.name, *nso)));
        out << std::format("  module {:<10} build ID {}, {} bytes\n", entry.name, ToHex(nso->build_id),
                           nso->image.size())
            << std::flush;
    }
    return {};
}

// What a RomFS image was made from, for the manifest: the NCA and the master hash of the section
// whose hash tree covers it.
Json ImageSource(const OpenedNca& nca, const nx::NcaSection& section, nx::HashCheck check) {
    const std::span<const std::byte> master = std::span(section.hash_data).subspan(0xC0, 0x20);
    return Json{{"nca", nca.name},
                {"section", section.index},
                {"ivfc_master_hash",
                 section.hash_type == nx::NcaHashType::kHierarchicalIntegrity
                     ? Json(ToHex(std::span(reinterpret_cast<const std::uint8_t*>(master.data()), master.size())))
                     : Json(nullptr)},
                {"hashes_checked", check == nx::HashCheck::kOn}};
}

const nx::NcaSection* RomfsSection(const OpenedNca& nca) {
    const auto section = std::ranges::find(nca.header.sections, nx::NcaFsType::kRomFs, &nx::NcaSection::fs_type);
    return section == nca.header.sections.end() ? nullptr : &*section;
}

// romfs.bin: the base game's RomFS, with the update's patch laid over it when there is one.
Status WriteRomfs(const Inputs& inputs, const OpenedNca& base_program, const nx::KeySet& keys,
                  const nx::TicketMap& tickets, nx::HashCheck check, nx::CopyOptions options, WorkFolder& work,
                  std::ostream& out) {
    const nx::NcaSection* base_section = RomfsSection(base_program);
    const OpenedNca* program = &base_program;
    const nx::NcaSection* section = base_section;
    Result<nx::StoragePtr> fs = Fail(Errc::kInternal, "no RomFS");
    if (inputs.update) {
        Result<const OpenedNca*> update_program = FindContent(*inputs.update, nx::ContentType::kProgram);
        if (!update_program) {
            return std::unexpected(update_program.error());
        }
        if (*update_program != nullptr && RomfsSection(**update_program) != nullptr) {
            program = *update_program;
            section = RomfsSection(*program);
        }
    }
    if (section == nullptr) {
        out << "  no RomFS\n" << std::flush;
        return {};
    }
    if (section->HasPatch()) {
        if (base_section == nullptr) {
            return Fail(Errc::kCorrupt, "the update patches a RomFS the base game does not have");
        }
        fs = nx::OpenPatchedSectionFs(base_program.storage, base_program.header, program->storage, program->header,
                                      *section, keys, tickets, check);
    } else {
        fs = nx::OpenSectionFs(program->storage, program->header, *section, keys, tickets, check);
    }
    if (!fs) {
        return std::unexpected(std::move(fs).error().WithContext(program->name));
    }
    BIWA_RETURN_IF_ERROR(work.CopyImage("romfs.bin", **fs, ImageSource(*program, *section, check), options));
    out << std::format("  romfs.bin {} bytes\n", (*fs)->Size()) << std::flush;
    return {};
}

// aoc/<index>.bin: each add-on content's RomFS.
Status WriteAddOnContent(const Inputs& inputs, const nx::KeySet& keys, const nx::TicketMap& tickets,
                         nx::HashCheck check, nx::CopyOptions options, WorkFolder& work, std::ostream& out) {
    // Add-on content IDs count up from the application's ID + 0x1000.
    const std::uint64_t first = inputs.base.cnmt.title_id + 0x1000;
    for (const Package& dlc : inputs.dlc) {
        const std::uint64_t index = dlc.cnmt.title_id - first;
        if (dlc.cnmt.title_id < first || index >= 0x1000) {
            return Failf(Errc::kInvalidArgument, "{}: add-on content ID {} is out of range",
                         PathText(dlc.path.filename()), TitleText(dlc.cnmt.title_id));
        }
        Result<const OpenedNca*> data = FindContent(dlc, nx::ContentType::kData);
        if (!data) {
            return std::unexpected(data.error());
        }
        const nx::NcaSection* section = *data == nullptr ? nullptr : RomfsSection(**data);
        if (section == nullptr) {
            return Failf(Errc::kCorrupt, "{} has no data NCA with a RomFS", PathText(dlc.path.filename()));
        }
        Result<nx::StoragePtr> fs =
            nx::OpenSectionFs((*data)->storage, (*data)->header, *section, keys, tickets, check);
        if (!fs) {
            return std::unexpected(std::move(fs).error().WithContext((*data)->name));
        }
        const std::string name = std::format("aoc/{}.bin", index);
        BIWA_RETURN_IF_ERROR(work.CopyImage(name, **fs, ImageSource(**data, *section, check), options));
        out << std::format("  {} {} bytes\n", name, (*fs)->Size()) << std::flush;
    }
    return {};
}

// The RomFS of a package's control NCA, if it has one.
Result<std::optional<nx::Romfs>> OpenControl(const Package& package, const nx::KeySet& keys,
                                             const nx::TicketMap& tickets, nx::HashCheck check) {
    Result<const OpenedNca*> control = FindContent(package, nx::ContentType::kControl);
    if (!control) {
        return std::unexpected(control.error());
    }
    const nx::NcaSection* section = *control == nullptr ? nullptr : RomfsSection(**control);
    if (section == nullptr) {
        return std::optional<nx::Romfs>();
    }
    Result<nx::StoragePtr> fs =
        nx::OpenSectionFs((*control)->storage, (*control)->header, *section, keys, tickets, check);
    if (!fs) {
        return std::unexpected(std::move(fs).error().WithContext((*control)->name));
    }
    Result<nx::Romfs> romfs = nx::Romfs::Open(std::move(*fs));
    if (!romfs) {
        return std::unexpected(std::move(romfs).error().WithContext((*control)->name));
    }
    return std::optional<nx::Romfs>(std::move(*romfs));
}

Result<std::vector<std::byte>> ReadControlFile(const nx::Romfs& romfs, std::string_view path) {
    Result<nx::StoragePtr> file = romfs.OpenFile(path);
    if (!file) {
        return std::unexpected(file.error());
    }
    if ((*file)->Size() > (std::uint64_t{64} << 20)) {
        return Failf(Errc::kCorrupt, "control file {} is {} bytes", path, (*file)->Size());
    }
    return ReadAll(**file);
}

Result<nx::Nacp> ReadNacp(const nx::Romfs& control) {
    const Result<std::vector<std::byte>> bytes = ReadControlFile(control, "control.nacp");
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    return nx::ParseNacp(*bytes);
}

// control/: every file of the control RomFS, with the icons (icon_<language>.dat, JPEG) renamed
// to .jpg.
Status WriteControl(const nx::Romfs& control, WorkFolder& work) {
    return control.ForEachFile([&](std::string_view path, std::uint64_t) -> Status {
        const Result<std::vector<std::byte>> bytes = ReadControlFile(control, path);
        if (!bytes) {
            return std::unexpected(bytes.error());
        }
        std::string name(path.substr(1));  // without the leading '/'
        if (name.starts_with("icon_") && name.ends_with(".dat")) {
            name.replace(name.size() - 4, 4, ".jpg");
        }
        return work.Write("control/" + name, *bytes);
    });
}

// The title for the manifest: the display version from `current` (the update's NACP when there is
// one), the name and publisher from the first NACP whose titles are not compressed.
Json TitleJson(const std::optional<nx::Nacp>& current, const std::optional<nx::Nacp>& base) {
    if (!current) {
        return nullptr;
    }
    const nx::Nacp* names = !current->titles_compressed        ? &*current
                            : base && !base->titles_compressed ? &*base
                                                               : nullptr;
    const nx::NacpTitle* title = names == nullptr || names->titles.empty() ? nullptr : &names->titles.front();
    return Json{{"name", title == nullptr ? Json(nullptr) : Json(title->name)},
                {"publisher", title == nullptr ? Json(nullptr) : Json(title->publisher)},
                {"display_version", current->display_version}};
}

// control/ (from `code`, the update when there is one: its display version is the current one),
// and the title for the manifest, or null without a control NCA.
Result<Json> WriteControlData(const Inputs& inputs, const Package& code, const nx::KeySet& keys,
                              const nx::TicketMap& tickets, nx::HashCheck check, WorkFolder& work) {
    std::optional<nx::Nacp> current_nacp;
    std::optional<nx::Nacp> base_nacp;
    Result<std::optional<nx::Romfs>> control = OpenControl(code, keys, tickets, check);
    if (!control) {
        return std::unexpected(control.error());
    }
    if (*control) {
        Result<nx::Nacp> nacp = ReadNacp(**control);
        if (!nacp) {
            return std::unexpected(std::move(nacp).error().WithContext("control.nacp"));
        }
        BIWA_RETURN_IF_ERROR(WriteControl(**control, work));
        current_nacp = std::move(*nacp);
    }
    if (inputs.update && current_nacp && current_nacp->titles_compressed) {
        // Only for the names: the base game's NACP has them uncompressed.
        Result<std::optional<nx::Romfs>> base_control = OpenControl(inputs.base, keys, tickets, check);
        if (!base_control) {
            return std::unexpected(base_control.error());
        }
        if (*base_control) {
            Result<nx::Nacp> nacp = ReadNacp(**base_control);
            if (!nacp) {
                return std::unexpected(std::move(nacp).error().WithContext("control.nacp"));
            }
            base_nacp = std::move(*nacp);
        }
    }
    return TitleJson(current_nacp, base_nacp);
}

Status Extract(const Inputs& inputs, const nx::KeySet& keys, const nx::TicketMap& tickets, nx::HashCheck check,
               nx::CopyOptions options, const fs::path& root, std::ostream& out) {
    WorkFolder work(root);
    const Package& base = inputs.base;
    out << std::format("{} version {}", TitleText(base.cnmt.title_id), base.cnmt.version);
    if (inputs.update) {
        out << std::format(", update version {}", inputs.update->cnmt.version);
    }
    out << '\n' << std::flush;  // progress shows while the large copies run

    // Small outputs first, so problems show before the large copies. The update's ExeFS replaces the
    // base game's.
    const Package& code = inputs.update ? *inputs.update : base;
    Result<const OpenedNca*> program = FindContent(code, nx::ContentType::kProgram);
    if (!program) {
        return std::unexpected(program.error());
    }
    if (*program == nullptr) {
        return Failf(Errc::kCorrupt, "{} has no program NCA", PathText(code.path.filename()));
    }
    BIWA_RETURN_IF_ERROR(WriteExefs(**program, keys, tickets, check, work, out));

    const Result<Json> title = WriteControlData(inputs, code, keys, tickets, check, work);
    if (!title) {
        return std::unexpected(title.error());
    }
    if (!title->is_null()) {
        out << std::format("  control/ {} {}\n",
                           (*title)["name"].is_string() ? (*title)["name"].get<std::string>() : "",
                           (*title)["display_version"].get<std::string>())
            << std::flush;
    }

    Result<const OpenedNca*> base_program = FindContent(base, nx::ContentType::kProgram);
    if (!base_program) {
        return std::unexpected(base_program.error());
    }
    if (*base_program == nullptr) {
        return Failf(Errc::kCorrupt, "{} has no program NCA", PathText(base.path.filename()));
    }
    BIWA_RETURN_IF_ERROR(WriteRomfs(inputs, **base_program, keys, tickets, check, options, work, out));
    BIWA_RETURN_IF_ERROR(WriteAddOnContent(inputs, keys, tickets, check, options, work, out));

    Json manifest{{"format", 1},
                  {"biwa", std::format("{} ({})", Version(), SourceCommit())},
                  {"title_id", TitleText(base.cnmt.title_id)},
                  {"version", base.cnmt.version},
                  {"title", *title}};
    manifest["update"] = inputs.update ? Json{{"title_id", TitleText(inputs.update->cnmt.title_id)},
                                              {"version", inputs.update->cnmt.version}}
                                       : Json(nullptr);
    Json dlc_list = Json::array();
    for (const Package& dlc : inputs.dlc) {
        dlc_list.push_back({{"title_id", TitleText(dlc.cnmt.title_id)},
                            {"version", dlc.cnmt.version},
                            {"index", dlc.cnmt.title_id - (base.cnmt.title_id + 0x1000)}});
    }
    manifest["dlc"] = std::move(dlc_list);
    Json input_list = Json::array({InputJson(base)});
    if (inputs.update) {
        input_list.push_back(InputJson(*inputs.update));
    }
    for (const Package& dlc : inputs.dlc) {
        input_list.push_back(InputJson(dlc));
    }
    manifest["inputs"] = std::move(input_list);
    manifest["outputs"] = work.outputs();
    BIWA_RETURN_IF_ERROR(WriteJson(root / "manifest.json", manifest));
    out << std::format("wrote {} files to {}\n", work.outputs().size() + 1, PathText(root));
    return {};
}

}  // namespace

int RunExtract(Args args, std::ostream& out, std::ostream& err) {
    std::optional<std::string_view> keys_path;
    std::optional<std::string_view> work;
    nx::HashCheck check = nx::HashCheck::kOn;
    nx::CopyOptions options;
    std::vector<std::string_view> files;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "-k" || args[i] == "--keys" || args[i] == "-o" || args[i] == "-j") {
            if (i + 1 >= args.size()) {
                return UsageError("extract", kUsage, std::format("{} needs a value", args[i]), err);
            }
            const std::string_view value = args[i + 1];
            if (args[i] == "-o") {
                work = value;
            } else if (args[i] == "-j") {
                unsigned threads = 0;
                const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), threads);
                if (ec != std::errc() || end != value.data() + value.size() || threads == 0 || threads > 256) {
                    return UsageError("extract", kUsage, "-j needs a number of threads from 1 to 256", err);
                }
                options.threads = threads;
            } else {
                keys_path = value;
            }
            ++i;
        } else if (args[i] == "--no-verify") {
            check = nx::HashCheck::kOff;
        } else {
            files.push_back(args[i]);
        }
    }
    if (!keys_path || !work || files.empty()) {
        return UsageError("extract", kUsage, "-k, -o and at least one NSP or XCI are needed", err);
    }
    Result<nx::KeySet> keys = nx::KeySet::Load(fs::path(*keys_path));
    if (!keys) {
        return Report("extract", keys.error(), err);
    }

    nx::TicketMap tickets;
    std::vector<Package> packages;
    for (const std::string_view file : files) {
        Result<std::vector<Package>> opened = OpenPackages(fs::path(file), *keys, tickets, check, err);
        if (!opened) {
            return Report("extract", opened.error(), err);
        }
        std::ranges::move(*opened, std::back_inserter(packages));
    }
    Result<Inputs> inputs = SortInputs(std::move(packages));
    if (!inputs) {
        return Report("extract", inputs.error(), err);
    }
    const Status done = Extract(*inputs, *keys, tickets, check, options, fs::path(*work), out);
    return done ? kExitOk : Report("extract", done.error(), err);
}

}  // namespace biwa::cli
