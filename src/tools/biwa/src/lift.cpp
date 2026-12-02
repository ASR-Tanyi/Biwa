// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// `biwa lift`: function discovery on a work folder's modules (docs/design/04-cpu-recompiler.md).
// For now it reports what it finds; writing C comes with the emitter. `--explain` shows how one
// address was found, the functions it belongs to, their blocks, and the code there.

#include <capstone/capstone.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "biwa/cli/run.h"
#include "biwa/lift/entries.h"
#include "biwa/lift/functions.h"
#include "biwa/lift/module.h"
#include "biwa/lift/port.h"
#include "biwa/nx/nso.h"
#include "biwa/nx/storage.h"
#include "commands.h"

namespace biwa::cli {
namespace {

constexpr std::string_view kUsage = "[--explain <module>:<offset>] <work>";

struct Analyzed {
    std::string name;
    lift::Module module;
    lift::Analysis analysis;
};

Result<Analyzed> AnalyzeModule(const std::filesystem::path& path, std::string_view name) {
    Result<lift::Module> module = LoadExefsModule(path);
    if (!module) {
        return std::unexpected(std::move(module).error());
    }
    Analyzed out{.name = std::string(name), .module = std::move(*module), .analysis = {}};
    out.analysis = lift::Analyze(out.module, lift::SeedEntries(out.module));
    return out;
}

// "main+0x1234".
std::string Where(std::string_view module, std::uint64_t offset) { return std::format("{}+{:#x}", module, offset); }

std::string_view ExitName(lift::BlockExit exit) {
    static constexpr std::array<std::string_view, 10> kNames = {"falls through",
                                                                "branches",
                                                                "branches if",
                                                                "tail-calls",
                                                                "returns",
                                                                "jumps indirectly",
                                                                "traps",
                                                                "runs out of its FDE",
                                                                "jumps through the table at",
                                                                "calls the import in the GOT slot at"};
    return kNames[static_cast<std::size_t>(exit)];
}

// How an entry was found, in words.
std::string Source(const Analyzed& m, const lift::Entry& entry) {
    switch (entry.source) {
        case lift::EntrySource::kSymbol:
            return std::format("symbol {}", m.module.symbols[entry.from].name);
        case lift::EntrySource::kFde:
            return std::format("FDE #{} ({:#x} bytes)", entry.from, m.module.fdes[entry.from].size);
        case lift::EntrySource::kCall:
            return std::format("called or tail-called from {}", Where(m.name, entry.from));
        case lift::EntrySource::kRelocation:
            return std::format("relocation target, place {}", Where(m.name, entry.from));
        case lift::EntrySource::kAddress:
            return std::format("address constant built at {}", Where(m.name, entry.from));
        default:
            return std::string(lift::EntrySourceName(entry.source));
    }
}

// Disassembles the words in [begin, end) of the module's image, one line each.
std::string Disassemble(const Analyzed& m, std::uint64_t begin, std::uint64_t end, std::uint64_t mark) {
    csh handle = 0;
    if (cs_open(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN, &handle) != CS_ERR_OK) {
        return "    (no disassembler)\n";
    }
    cs_insn* insn = cs_malloc(handle);
    std::string out;
    for (std::uint64_t at = begin; at < end && at + 4 <= m.module.image.size(); at += 4) {
        std::uint32_t word = 0;
        std::memcpy(&word, m.module.image.data() + at, 4);
        const auto* code = reinterpret_cast<const std::uint8_t*>(m.module.image.data() + at);
        std::size_t size = 4;
        std::uint64_t address = at;
        const bool decoded = cs_disasm_iter(handle, &code, &size, &address, insn);
        std::string text = decoded ? insn->mnemonic : "(not an instruction)";
        if (decoded && insn->op_str[0] != '\0') {
            text += std::string(" ") + insn->op_str;
        }
        out += std::format("  {} {:<16} {:08x}  {}\n", at == mark ? "->" : "  ", Where(m.name, at), word, text);
    }
    cs_free(insn, 1);
    cs_close(&handle);
    return out;
}

std::string Explain(const Analyzed& m, std::uint64_t offset) {
    std::string out = std::format("{}\n", Where(m.name, offset));
    const auto entry = std::ranges::lower_bound(m.analysis.entries, offset, {}, &lift::Entry::address);
    const auto rejected = std::ranges::lower_bound(m.analysis.rejected, offset, {}, &lift::Entry::address);
    if (entry != m.analysis.entries.end() && entry->address == offset) {
        out += std::format("  entry: {}\n", Source(m, *entry));
    } else if (rejected != m.analysis.rejected.end() && rejected->address == offset) {
        out += std::format("  rejected entry ({}): its first word is not an instruction\n", Source(m, *rejected));
    } else {
        out += "  not an entry\n";
    }
    // The functions whose blocks hold the address (code shared by several is in each).
    std::size_t shown = 0;
    std::optional<lift::Block> holding;
    for (std::size_t i = 0; i < m.analysis.functions.size(); ++i) {
        const lift::Function& function = m.analysis.functions[i];
        const auto block = std::ranges::find_if(
            function.blocks, [&](const lift::Block& b) { return offset >= b.begin && offset < b.end; });
        if (block == function.blocks.end()) {
            continue;
        }
        holding = *block;
        if (++shown > 4) {
            continue;
        }
        out += std::format("  in the function at {} ({}), {} block{}:\n", Where(m.name, function.entry),
                           Source(m, m.analysis.entries[i]), function.blocks.size(),
                           function.blocks.size() == 1 ? "" : "s");
        for (const lift::Block& b : function.blocks) {
            std::string exit(ExitName(b.exit));
            if (b.exit == lift::BlockExit::kBranch || b.exit == lift::BlockExit::kConditional ||
                b.exit == lift::BlockExit::kTailCall) {
                exit += " to " + Where(m.name, b.target);
            } else if (b.exit == lift::BlockExit::kJumpTable || b.exit == lift::BlockExit::kImport) {
                exit += " " + Where(m.name, b.target);
            }
            out += std::format("  {} {}..{} {}\n", &b == &*block ? "->" : "  ", Where(m.name, b.begin),
                               Where(m.name, b.end), exit);
        }
    }
    if (shown > 4) {
        out += std::format("  and in {} more functions\n", shown - 4);
    }
    if (holding) {
        out += "  code of its block:\n" + Disassemble(m, holding->begin, holding->end, offset);
    } else {
        out += "  not in any function found; the code around it:\n" +
               Disassemble(m, offset >= 16 ? offset - 16 : 0, offset + 20, offset);
    }
    return out;
}

// "<module>:<offset>", the offset in hex with or without 0x.
std::optional<std::pair<std::string, std::uint64_t>> ParseTarget(std::string_view text) {
    const std::size_t colon = text.find(':');
    if (colon == std::string_view::npos || colon == 0) {
        return std::nullopt;
    }
    std::string_view number = text.substr(colon + 1);
    if (number.starts_with("0x") || number.starts_with("0X")) {
        number.remove_prefix(2);
    }
    std::uint64_t offset = 0;
    const auto [end, ec] = std::from_chars(number.data(), number.data() + number.size(), offset, 16);
    if (ec != std::errc() || end != number.data() + number.size() || number.empty()) {
        return std::nullopt;
    }
    return std::pair{std::string(text.substr(0, colon)), offset};
}

}  // namespace

Result<lift::Module> LoadExefsModule(const std::filesystem::path& path) {
    Result<nx::StoragePtr> file = nx::OpenFileStorage(path);
    if (!file) {
        return std::unexpected(std::move(file).error());
    }
    Result<nx::Nso> nso = nx::ReadNso(**file);
    if (!nso) {
        return std::unexpected(std::move(nso).error().WithContext(PathText(path)));
    }
    Result<lift::Module> module = lift::LoadModule(std::move(*nso));
    if (!module) {
        return std::unexpected(std::move(module).error().WithContext(PathText(path)));
    }
    return module;
}

int RunLift(Args args, std::ostream& out, std::ostream& err) {
    std::optional<std::pair<std::string, std::uint64_t>> target;
    std::optional<std::string_view> work;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--explain") {
            target = i + 1 < args.size() ? ParseTarget(args[i + 1]) : std::nullopt;
            if (!target) {
                return UsageError("lift", kUsage, "--explain needs <module>:<offset>, for example main:0x1234", err);
            }
            ++i;
        } else if (!work && !args[i].starts_with('-')) {
            work = args[i];
        } else {
            return UsageError("lift", kUsage, std::format("unexpected argument '{}'", args[i]), err);
        }
    }
    if (!work) {
        return UsageError("lift", kUsage, "no work folder", err);
    }
    const std::filesystem::path exefs = std::filesystem::path(*work) / "exefs";
    bool any = false;
    for (const std::string& name : lift::ModuleNames()) {
        const std::filesystem::path path = exefs / name;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) || (target && target->first != name)) {
            continue;
        }
        any = true;
        Result<Analyzed> m = AnalyzeModule(path, name);
        if (!m) {
            return Report("lift", m.error(), err);
        }
        if (target) {
            out << Explain(*m, target->second);
            continue;
        }
        std::size_t blocks = 0;
        std::size_t tables = 0;
        std::size_t imports = 0;
        std::size_t indirect = 0;
        for (const lift::Function& function : m->analysis.functions) {
            blocks += function.blocks.size();
            for (const lift::Block& block : function.blocks) {
                tables += block.exit == lift::BlockExit::kJumpTable ? 1 : 0;
                imports += block.exit == lift::BlockExit::kImport ? 1 : 0;
                indirect += block.exit == lift::BlockExit::kIndirect ? 1 : 0;
            }
        }
        out << std::format(
            "{:<8} {} functions, {} blocks, {} jump tables, {} import stubs, {} other indirect branches, "
            "{} rejected entries\n",
            name, m->analysis.functions.size(), blocks, tables, imports, indirect, m->analysis.rejected.size());
    }
    if (!any) {
        return Report("lift",
                      target ? Error(Errc::kNotFound, std::format("no module {} in {}", target->first, PathText(exefs)))
                             : Error(Errc::kNotFound, std::format("no modules in {}", PathText(exefs))),
                      err);
    }
    return kExitOk;
}

}  // namespace biwa::cli
