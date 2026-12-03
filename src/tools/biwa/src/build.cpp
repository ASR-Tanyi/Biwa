// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// `biwa build`: lifts a work folder's modules with a port's profile into C, and writes the Ninja
// file that compiles it (docs/design/01-build-and-toolchain.md, "How a game is built"). Linking the
// game executable comes with the runtime library.

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "biwa/cli/run.h"
#include "biwa/core/file.h"
#include "biwa/core/json.h"
#include "biwa/lift/emit.h"
#include "biwa/lift/entries.h"
#include "biwa/lift/functions.h"
#include "biwa/lift/link.h"
#include "biwa/lift/module.h"
#include "biwa/lift/port.h"
#include "biwa/rt/coverage.h"
#include "commands.h"

namespace biwa::cli {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kUsage =
    "[--cc <clang>] [--ar <llvm-ar>] [--cflags <flags>] [--include <dir>] <port> <work>";

// Lifted C is split by guest address: each file holds the functions that start in one 64 KiB of
// a module (about 16,000 instructions, a few MB of C), so a change in one function recompiles only
// its file, and the files compile in parallel.
constexpr std::uint64_t kChunkBytes = 0x10000;

// Lifted code's flags: those its semantics need, and errors for C that is wrong rather than odd.
constexpr std::string_view kLiftedFlags =
    "-std=gnu17 -O2 -march=x86-64-v3 -fno-strict-aliasing -fexceptions -Werror=implicit-function-declaration "
    "-Werror=incompatible-pointer-types -Werror=int-conversion";
// The port's hooks are hand-written: every warning.
constexpr std::string_view kHookFlags = "-O2 -march=x86-64-v3 -fno-strict-aliasing -fexceptions -Wall -Wextra";

#ifdef BIWA_A64_INCLUDE_DIR
constexpr std::string_view kIncludeDir = BIWA_A64_INCLUDE_DIR;
#else
constexpr std::string_view kIncludeDir;
#endif

struct Lifted {
    std::string name;
    lift::Module module;
    std::size_t covered = 0;  // entries from the coverage file
    lift::Analysis analysis;
};

Result<std::uint64_t> ReadTitleId(const fs::path& work) {
    const fs::path path = work / "manifest.json";
    Result<Json> manifest = ReadJson(path);
    if (!manifest) {
        return std::unexpected(std::move(manifest).error());
    }
    const Json* title = manifest->is_object() && manifest->contains("title_id") ? &manifest->at("title_id") : nullptr;
    const std::string text = title != nullptr && title->is_string() ? title->get<std::string>() : "";
    std::uint64_t id = 0;
    if (text.size() != 16 || std::from_chars(text.data(), text.data() + text.size(), id, 16).ptr != text.data() + 16) {
        return Failf(Errc::kCorrupt, "{}: no title_id of 16 hex digits", PathText(path));
    }
    return id;
}

// Writes `text` to `path` unless the file holds it already, so Ninja rebuilds only what changed.
// Returns whether it wrote.
Result<bool> WriteIfChanged(const fs::path& path, const std::string& text) {
    std::error_code ec;
    if (fs::is_regular_file(path, ec)) {
        if (Result<std::string> old = ReadFileText(path); old && *old == text) {
            return false;
        }
    }
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        return Failf(Errc::kIo, "{}: {}", PathText(path.parent_path()), ec.message());
    }
    BIWA_RETURN_IF_ERROR(
        WriteFileAtomic(path, std::span(reinterpret_cast<const std::byte*>(text.data()), text.size())));
    return true;
}

// The path with forward slashes, which Ninja and Clang take on every system.
std::string GenericText(const fs::path& path) {
    const std::u8string text = path.generic_u8string();
    return {text.begin(), text.end()};
}

// A path in a Ninja build line: `$`, space and colon escaped.
std::string NinjaPath(const fs::path& path) {
    std::string out;
    for (const char ch : GenericText(path)) {
        if (ch == '$' || ch == ' ' || ch == ':') {
            out += '$';
        }
        out += ch;
    }
    return out;
}

// A path as one argument of a command in a Ninja variable: double quotes (for sh and for Windows
// command lines alike), `$` escaped for Ninja.
Result<std::string> CommandPath(const fs::path& path) {
    const std::string text = GenericText(path);
    if (text.contains('"')) {
        return Failf(Errc::kInvalidArgument, "{}: a path with a double quote cannot be passed to the compiler", text);
    }
    std::string out = "\"";
    for (const char ch : text) {
        out += ch == '$' ? "$$" : std::string(1, ch);
    }
    return out + "\"";
}

struct NinjaInputs {
    std::string cc;
    std::string ar;
    std::string cflags;  // added to the lifted code's and the hooks' flags
    fs::path include;
    std::vector<fs::path> lifted;  // relative to <work>/gen
    std::vector<fs::path> hooks;   // absolute
};

Result<std::string> Ninja(const NinjaInputs& inputs) {
    Result<std::string> cc = CommandPath(inputs.cc);
    Result<std::string> ar = CommandPath(inputs.ar);
    Result<std::string> include = CommandPath(inputs.include);
    for (Result<std::string>* path : {&cc, &ar, &include}) {
        if (!*path) {
            return std::unexpected(std::move(*path).error());
        }
    }
    std::string cflags;
    for (const char ch : inputs.cflags) {
        cflags += ch == '$' ? "$$" : std::string(1, ch);
    }
    std::string ninja = std::format(
        "# Generated by biwa build; rewritten by every build.\n"
        "ninja_required_version = 1.10\n\n"
        "cc = {}\n"
        "ar = {}\n"
        "includes = -I{}\n"
        "lifted_flags = {}\n"
        "hook_flags = {}\n"
        "extra_flags = {}\n\n"
        "rule lifted\n"
        "  command = $cc $lifted_flags $extra_flags $includes -MD -MF $out.d -c $in -o $out\n"
        "  depfile = $out.d\n"
        "  deps = gcc\n"
        "  description = CC $out\n\n"
        "rule hook_c\n"
        "  command = $cc -std=gnu17 $hook_flags $extra_flags $includes -MD -MF $out.d -c $in -o $out\n"
        "  depfile = $out.d\n"
        "  deps = gcc\n"
        "  description = CC $out\n\n"
        "rule hook_cxx\n"
        "  command = $cc -std=c++20 $hook_flags $extra_flags $includes -MD -MF $out.d -c $in -o $out\n"
        "  depfile = $out.d\n"
        "  deps = gcc\n"
        "  description = CXX $out\n\n"
        "rule archive\n"
        "  command = $ar rcs $out @$out.rsp\n"
        "  rspfile = $out.rsp\n"
        "  rspfile_content = $in\n"
        "  description = AR $out\n\n",
        *cc, *ar, *include, kLiftedFlags, kHookFlags, cflags);
    std::vector<std::string> objects;
    for (const fs::path& file : inputs.lifted) {
        fs::path object = fs::path("obj") / file;
        object.replace_extension(".o");
        objects.push_back(NinjaPath(object));
        ninja += std::format("build {}: lifted {}\n", objects.back(), NinjaPath(fs::path("..") / "gen" / file));
    }
    for (const fs::path& file : inputs.hooks) {
        fs::path object = fs::path("obj") / "hooks" / file.filename();
        object.replace_extension(file.extension() == ".c" ? ".o" : ".cpp.o");
        objects.push_back(NinjaPath(object));
        ninja += std::format("build {}: {} {}\n", objects.back(), file.extension() == ".c" ? "hook_c" : "hook_cxx",
                             NinjaPath(file));
    }
    // Everything the game executable links from the port and the game. A member left from an object
    // that no longer exists is never linked: nothing names its functions.
    ninja += "\nbuild lifted.a: archive";
    for (const std::string& object : objects) {
        ninja += " " + object;
    }
    return ninja + "\ndefault lifted.a\n";
}

// The port's hook sources: <port>/hooks/*.c and *.cpp, by name.
std::vector<fs::path> HookSources(const fs::path& port) {
    std::vector<fs::path> files;
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(port / "hooks", ec)) {
        if (entry.is_regular_file(ec) && (entry.path().extension() == ".c" || entry.path().extension() == ".cpp")) {
            files.push_back(fs::absolute(entry.path(), ec));
        }
    }
    std::ranges::sort(files);
    return files;
}

// Removes the .c files in `dir` that this build did not write, so none is left from an old lift.
void RemoveStale(const fs::path& dir, const std::set<fs::path>& keep) {
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(dir, ec)) {
        if (entry.path().extension() == ".c" && !keep.contains(entry.path().filename())) {
            fs::remove(entry.path(), ec);
        }
    }
}

struct Options {
    std::string cc = "clang";
    std::string ar = "llvm-ar";
    std::string cflags;
    fs::path include{std::string(kIncludeDir)};
    fs::path port;
    fs::path work;
};

int Build(const Options& options, std::ostream& out, std::ostream& err) {
    Result<lift::Port> port = lift::ReadPort(options.port / "port.json");
    if (!port) {
        return Report("build", port.error(), err);
    }
    Result<std::uint64_t> title = ReadTitleId(options.work);
    if (!title) {
        return Report("build", title.error(), err);
    }
    std::vector<Lifted> lifted;
    for (const std::string& name : lift::ModuleNames()) {
        const fs::path path = options.work / "exefs" / name;
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) {
            continue;
        }
        Result<lift::Module> module = LoadExefsModule(path);
        if (!module) {
            return Report("build", module.error(), err);
        }
        lifted.push_back({.name = name, .module = std::move(*module), .covered = 0, .analysis = {}});
    }
    if (lifted.empty()) {
        return Report("build",
                      Error(Errc::kNotFound, std::format("no modules in {}", PathText(options.work / "exefs"))), err);
    }

    // The profile must be for these builds, and its places inside them.
    std::map<std::string, lift::BuildId> build_ids;
    std::map<std::string, const lift::Module*> modules;
    for (const Lifted& m : lifted) {
        build_ids.emplace(m.name, m.module.build_id);
        modules.emplace(m.name, &m.module);
    }
    Result<const lift::PortVersion*> version = lift::MatchVersion(*port, *title, build_ids);
    if (!version) {
        return Report("build", version.error(), err);
    }
    if (Status places = lift::CheckPlaces(*port, modules); !places) {
        return Report("build", places.error(), err);
    }
    out << std::format("port for {:016X}, version {}\n", port->title_id, (*version)->version);

    for (Lifted& m : lifted) {
        if (Status patched = lift::ApplyPatches(*port, m.name, m.module); !patched) {
            return Report("build", patched.error(), err);
        }
        std::vector<lift::Entry> seeds = lift::SeedEntries(m.module);
        const std::vector<lift::Entry> profile = lift::ProfileEntries(*port, m.name);
        seeds.insert(seeds.end(), profile.begin(), profile.end());
        // Where earlier runs started the interpreter (docs/design/04-cpu-recompiler.md, "Interpreter and coverage").
        const fs::path coverage = options.work / "coverage" / (m.name + ".tsv");
        if (std::error_code ec; fs::exists(coverage, ec)) {
            Result<std::vector<std::uint64_t>> offsets = rt::ReadCoverage(coverage);
            if (!offsets) {
                return Report("build", offsets.error(), err);
            }
            for (const std::uint64_t offset : *offsets) {
                seeds.push_back({.address = offset, .source = lift::EntrySource::kCoverage, .from = 0});
            }
            m.covered = offsets->size();
        }
        m.analysis = lift::Analyze(m.module, seeds, lift::ProfileAnalysisOptions(*port, m.name));
    }
    Result<lift::Linked> linked = lift::Link(modules, *port);
    if (!linked) {
        return Report("build", linked.error(), err);
    }

    // What every module's code may name: all lifted functions, takeovers, hooks and bound slots.
    lift::EmitOptions shared;
    shared.fast_fp = !port->runtime.strict_fp;
    shared.takeovers = linked->takeovers;
    shared.imports = linked->slots;
    for (std::size_t i = 0; i < lifted.size(); ++i) {
        const std::uint64_t base = linked->modules[i].base;
        for (const lift::Function& function : lifted[i].analysis.functions) {
            shared.functions.insert(base + function.entry);
        }
        for (const lift::PortHook& hook : port->hooks) {
            if (hook.at.module == lifted[i].name) {
                shared.hooks.emplace(base + hook.at.offset, hook.call);
            }
        }
    }

    const fs::path gen = options.work / "gen";
    NinjaInputs ninja{.cc = options.cc,
                      .ar = options.ar,
                      .cflags = options.cflags,
                      .include = options.include,
                      .lifted = {},
                      .hooks = HookSources(options.port)};
    std::map<std::uint64_t, std::string> table;
    std::map<std::uint64_t, std::uint64_t> resume_sites;
    for (std::size_t i = 0; i < lifted.size(); ++i) {
        const Lifted& m = lifted[i];
        lift::EmitOptions emit = shared;
        emit.base = linked->modules[i].base;
        const std::vector<lift::EmittedFunction> functions = lift::EmitFunctions(m.module, m.analysis, emit);
        table.merge(lift::TableEntries(m.analysis, emit));
        resume_sites.merge(lift::ResumeSites(m.analysis, emit));

        std::map<std::uint64_t, std::vector<const lift::EmittedFunction*>> chunks;  // by offset
        for (const lift::EmittedFunction& function : functions) {
            chunks[(function.address - emit.base) / kChunkBytes * kChunkBytes].push_back(&function);
        }
        std::set<fs::path> names;
        std::size_t written = 0;
        for (const auto& [offset, chunk] : chunks) {
            const fs::path name = std::format("{:08x}.c", offset);
            Result<bool> wrote = WriteIfChanged(gen / m.name / name, lift::EmitFile(chunk, emit));
            if (!wrote) {
                return Report("build", wrote.error(), err);
            }
            written += *wrote ? 1 : 0;
            names.insert(name);
            ninja.lifted.push_back(fs::path(m.name) / name);
        }
        RemoveStale(gen / m.name, names);
        out << std::format("  {:<8} at {:#x}: {} functions in {} files ({} rewritten){}\n", m.name, emit.base,
                           functions.size(), chunks.size(), written,
                           m.covered == 0 ? "" : std::format(", {} entries from coverage", m.covered));
    }
    // Folders of modules this work folder no longer has.
    for (const std::string& name : lift::ModuleNames()) {
        if (!modules.contains(name)) {
            RemoveStale(gen / name, {});
        }
    }
    lift::ExecutableTables tables{.modules = {},
                                  .functions = table,
                                  .hooks = shared.hooks,
                                  .resume_sites = resume_sites,
                                  .takeovers = {},
                                  .patches = {},
                                  .strict_fp = !shared.fast_fp};
    for (const auto& [address, name] : linked->takeovers) {
        tables.takeovers.insert(name);
    }
    for (const lift::PortPatch& patch : port->patches) {
        const auto placed = std::ranges::find(linked->modules, patch.at.module, &lift::PlacedModule::name);
        if (placed != linked->modules.end()) {
            tables.patches.emplace(placed->base + patch.at.offset, patch.words);
        }
    }
    for (std::size_t i = 0; i < lifted.size(); ++i) {
        tables.modules.push_back({.name = lifted[i].name,
                                  .base = linked->modules[i].base,
                                  .size = linked->modules[i].size,
                                  .build_id = lifted[i].module.build_id});
    }
    Result<bool> wrote_table = WriteIfChanged(gen / "functions.c", lift::EmitTables(tables));
    if (!wrote_table) {
        return Report("build", wrote_table.error(), err);
    }
    ninja.lifted.emplace_back("functions.c");

    Result<std::string> file = Ninja(ninja);
    if (!file) {
        return Report("build", file.error(), err);
    }
    const fs::path build = options.work / "build";
    if (Result<bool> wrote = WriteIfChanged(build / "build.ninja", *file); !wrote) {
        return Report("build", wrote.error(), err);
    }
    std::size_t slots = 0;  // JUMP_SLOT and GLOB_DAT relocations, bound or not
    for (const Lifted& m : lifted) {
        slots += static_cast<std::size_t>(std::ranges::count_if(m.module.relocations, [](const lift::Relocation& r) {
            return r.type == lift::kRelocJumpSlot || r.type == lift::kRelocGlobDat;
        }));
    }
    out << std::format("{} functions, {} of {} import slots bound, {} hook files\n", table.size(), linked->slots.size(),
                       slots, ninja.hooks.size())
        << std::format("wrote {}; build lifted.a with: ninja -C {}\n", PathText(build / "build.ninja"),
                       PathText(build));
    return kExitOk;
}

}  // namespace

int RunBuild(Args args, std::ostream& out, std::ostream& err) {
    Options options;
    std::vector<std::string_view> paths;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--cc" || args[i] == "--ar" || args[i] == "--cflags" || args[i] == "--include") {
            if (i + 1 >= args.size()) {
                return UsageError("build", kUsage, std::format("{} needs a value", args[i]), err);
            }
            const std::string_view value = args[i + 1];
            if (args[i] == "--cc") {
                options.cc = std::string(value);
            } else if (args[i] == "--ar") {
                options.ar = std::string(value);
            } else if (args[i] == "--cflags") {
                options.cflags = std::string(value);
            } else {
                options.include = fs::path(std::u8string(value.begin(), value.end()));
            }
            ++i;
        } else if (args[i].starts_with('-')) {
            return UsageError("build", kUsage, std::format("unexpected argument '{}'", args[i]), err);
        } else {
            paths.push_back(args[i]);
        }
    }
    if (paths.size() != 2) {
        return UsageError("build", kUsage, "needs a port folder and a work folder", err);
    }
    if (options.include.empty()) {
        return UsageError("build", kUsage, "this biwa does not know where Biwa's headers are: give --include", err);
    }
    options.port = fs::path(std::u8string(paths[0].begin(), paths[0].end()));
    options.work = fs::path(std::u8string(paths[1].begin(), paths[1].end()));
    return Build(options, out, err);
}

}  // namespace biwa::cli
