// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/emit.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "biwa/a64/decoder.h"
#include "biwa/a64/lowering.h"

namespace biwa::lift {
namespace {

using a64::CallWriter;

constexpr std::string_view kDispatch = "__attribute__((musttail)) return rt_jump(c, ret);";

std::string Hex(std::uint64_t value) { return CallWriter::Hex(value); }
std::string Label(std::uint64_t address) { return std::format("L_{:016x}", address); }

// Writes the functions, one at a time, and what their branches become.
class Emitter final : public a64::Terminators {
   public:
    Emitter(const Module& module, const Analysis& analysis, const EmitOptions& options)
        : module_(module), options_(options) {
        for (const Function& function : analysis.functions) {
            lifted_.insert(options.base + function.entry);
        }
    }

    // The function's name: a takeover's, a lifted function's, or nothing for code that is neither.
    // The names it gives are the function's calls.
    [[nodiscard]] std::optional<std::string> Callee(std::uint64_t target) const {
        std::optional<std::string> name;
        if (const auto takeover = options_.takeovers.find(target); takeover != options_.takeovers.end()) {
            name = TakeoverEntry(options_.prefix, takeover->second);
        } else if (lifted_.contains(target) || options_.functions.contains(target)) {
            name = FunctionName(target, options_);
        }
        if (name) {
            emitted_->calls.insert(*name);
        }
        return name;
    }

    EmittedFunction Write(const Function& function) {
        EmittedFunction emitted{.address = options_.base + function.entry, .code = {}, .calls = {}, .hooks = {}};
        emitted.calls.insert(FunctionName(emitted.address, options_));
        emitted_ = &emitted;
        const std::uint64_t base = options_.base;
        std::set<std::uint64_t> begins;
        for (const Block& block : function.blocks) {
            begins.insert(base + block.begin);
        }
        // Labels for the blocks something branches to.
        labels_.clear();
        const auto label = [&](std::uint64_t address) {
            if (begins.contains(address)) {
                labels_.insert(address);
            }
        };
        for (std::size_t i = 0; i < function.blocks.size(); ++i) {
            const Block& block = function.blocks[i];
            if (block.exit == BlockExit::kBranch || block.exit == BlockExit::kConditional) {
                label(base + block.target);
            }
            if ((block.exit == BlockExit::kFallthrough || block.exit == BlockExit::kConditional) &&
                !Follows(function, i)) {
                label(base + block.end);
            }
        }
        for (const JumpTable& table : function.jump_tables) {
            for (const std::uint64_t target : table.targets) {
                label(base + target);
            }
        }
        // Resume sites: a guarded call goes there when it returns one.
        owner_ = base + function.entry;
        resume_sites_.clear();
        for (const std::uint64_t site : function.resume_sites) {
            if (begins.contains(base + site)) {
                labels_.insert(base + site);
                resume_sites_.push_back(base + site);
            }
        }

        CallWriter writer;
        writer.terminators = this;
        writer.fast_fp = options_.fast_fp;
        writer.text = std::format("BIWA_LIFTED_CODE void {}(BiwaCpu* restrict c, uint64_t ret) {{\n",
                                  FunctionName(base + function.entry, options_));
        // Blocks go in address order, so code an entry inside other code branches back to comes
        // before the entry's own block (an entry from coverage, such as a jump table's target).
        if (!function.blocks.empty() && function.blocks.front().begin != function.entry) {
            labels_.insert(base + function.entry);
            writer.text += std::format("goto {};\n", Label(base + function.entry));
        }
        for (std::size_t i = 0; i < function.blocks.size(); ++i) {
            const Block& block = function.blocks[i];
            block_ = &block;
            table_ = nullptr;
            for (const JumpTable& table : function.jump_tables) {
                if (table.branch + 4 == block.end) {
                    table_ = &table;
                }
            }
            if (labels_.contains(base + block.begin)) {
                writer.text += Label(base + block.begin) + ":;\n";
            }
            for (std::uint64_t at = block.begin; at < block.end; at += 4) {
                Instruction(writer, at, at + 4 == block.end);
            }
            const std::uint64_t next = base + block.end;
            switch (block.exit) {
                case BlockExit::kFallthrough:
                case BlockExit::kConditional:
                    if (!Follows(function, i)) {
                        writer.text += labels_.contains(next) ? std::format("goto {};\n", Label(next))
                                                              : std::format("c->pc = {}; {}\n", Hex(next), kDispatch);
                    }
                    break;
                case BlockExit::kOutOfRange:  // on to the code after it, as the CPU would go
                    writer.text += std::format("c->pc = {}; {}\n", Hex(next), kDispatch);
                    break;
                default:  // the last instruction branched, returned or trapped
                    break;
            }
        }
        writer.text += "}\n\n";
        emitted.code = std::move(writer.text);
        emitted_ = nullptr;
        return emitted;
    }

    // B: a label in the function, or a tail call.
    [[nodiscard]] Around Jump(std::uint64_t target) const override {
        if (!(last_ && block_->exit == BlockExit::kTailCall) && labels_.contains(target)) {
            return {std::format("goto {};", Label(target)), ""};
        }
        return {TailCall(target), ""};
    }
    [[nodiscard]] Around JumpIf(std::uint64_t target) const override {
        if (labels_.contains(target)) {
            return {"if (", std::format(") goto {};", Label(target))};
        }
        return {"if (", std::format(") {{ {} }}", TailCall(target))};
    }
    // BR: a switch over its jump table's targets, a tail call to an import when the slot holds what
    // the build bound it to, or dispatch.
    [[nodiscard]] Around JumpIndirect() const override {
        if (last_ && block_->exit == BlockExit::kImport) {
            const auto import = options_.imports.find(options_.base + block_->target);
            if (import != options_.imports.end() && Callee(import->second)) {
                return {"{ const uint64_t target = ",
                        std::format("; if (target == {}) {} c->pc = target; {} }}", Hex(import->second),
                                    TailCall(import->second), kDispatch)};
            }
        }
        if (last_ && block_->exit == BlockExit::kJumpTable && table_ != nullptr) {
            std::string cases;
            for (const std::uint64_t target : table_->targets) {
                if (labels_.contains(options_.base + target)) {
                    cases +=
                        std::format("case {}: goto {}; ", Hex(options_.base + target), Label(options_.base + target));
                }
            }
            return {"{ const uint64_t target = ",
                    std::format("; switch (target) {{ {}default: c->pc = target; {} }} }}", cases, kDispatch)};
        }
        return {"c->pc = ", std::format("; {}", kDispatch)};
    }
    // BL: a direct call, or dispatch. In a function with resume sites, a guarded call.
    [[nodiscard]] Around CallDirect(std::uint64_t target, std::uint64_t next) const override {
        const std::optional<std::string> callee = Callee(target);
        if (!resume_sites_.empty()) {
            return {std::format("{{ const uint64_t resume = rt_guarded_call(c, {}, {}, {}, {}); {} }}",
                                callee.value_or("0"), Hex(target), Hex(next), Hex(owner_), Resume()),
                    ""};
        }
        if (callee) {
            return {std::format("{}(c, {});", *callee, Hex(next)), ""};
        }
        return {std::format("rt_call(c, {}, {});", Hex(target), Hex(next)), ""};
    }
    [[nodiscard]] Around CallIndirect(std::uint64_t next) const override {
        if (!resume_sites_.empty()) {
            return {"{ const uint64_t resume = rt_guarded_call(c, 0, ",
                    std::format(", {}, {}); {} }}", Hex(next), Hex(owner_), Resume())};
        }
        return {"rt_call(c, ", std::format(", {});", Hex(next))};
    }
    // RET: back to the caller when the target is the address it called from; anywhere else
    // (longjmp, the unwinder, a changed X30) through dispatch.
    [[nodiscard]] Around Return() const override {
        return {"{ const uint64_t r = ", std::format("; if (r == ret) return; c->pc = r; {} }}", kDispatch)};
    }
    [[nodiscard]] Around SupervisorCall(unsigned imm) const override {
        return {std::format("c->pc = {}; rt_svc(c, {});", Hex(pc_ + 4), imm), ""};
    }
    [[nodiscard]] std::string Trap(a64::Trap trap) const override {
        return Stop(trap == a64::Trap::kBreakpoint ? "BIWA_TRAP_BREAKPOINT" : "BIWA_TRAP_ALIGNMENT");
    }

   private:
    const Module& module_;
    const EmitOptions& options_;
    std::set<std::uint64_t> lifted_;  // the lifted functions' addresses
    EmittedFunction* emitted_ = nullptr;
    // The function, block and instruction being written.
    std::set<std::uint64_t> labels_;
    std::uint64_t owner_ = 0;                  // the function's entry
    std::vector<std::uint64_t> resume_sites_;  // its resume sites, each with a label
    const Block* block_ = nullptr;
    const JumpTable* table_ = nullptr;
    std::uint64_t pc_ = 0;
    bool last_ = false;

    // Whether the block after block i in the function is where block i runs on to.
    static bool Follows(const Function& function, std::size_t i) {
        return i + 1 < function.blocks.size() && function.blocks[i + 1].begin == function.blocks[i].end;
    }

    void Instruction(CallWriter& writer, std::uint64_t at, bool last) {
        pc_ = options_.base + at;
        last_ = last;
        std::uint32_t word = 0;
        std::memcpy(&word, module_.image.data() + at, 4);
        writer.text += std::format("/* {:#x}: {:08x} */\n", pc_, word);
        if (const auto hook = options_.hooks.find(pc_); hook != options_.hooks.end()) {
            writer.text += std::format("c->pc = {}; {{ BIWA_HOST_FP_SCOPE(c); {}(c); }}\n", Hex(pc_), hook->second);
            emitted_->hooks.insert(hook->second);
        }
        const std::optional<a64::Op> op = a64::Decode(word);
        if (!op) {
            writer.text += Stop("BIWA_TRAP_UNDEFINED") + "\n";
            return;
        }
        writer.text += "{\n";
        if (a64::Lower(writer, *op, word, pc_) != a64::Lowered::kDone) {
            writer.text += Stop("BIWA_TRAP_UNDEFINED") + "\n";
        }
        writer.text += "}\n";
    }

    // A guest exception at this instruction: the runtime stops; the function returns if it does not.
    [[nodiscard]] std::string Stop(std::string_view kind) const {
        return std::format("{{ c->pc = {}; rt_trap(c, {}); return; }}", Hex(pc_), kind);
    }

    // After a guarded call: on to the resume site it returned, if any.
    [[nodiscard]] std::string Resume() const {
        std::string cases;
        for (const std::uint64_t site : resume_sites_) {
            cases += std::format("case {}: goto {}; ", Hex(site), Label(site));
        }
        return std::format("if (resume != 0) {{ switch (resume) {{ {}default: c->pc = resume; {} }} }}", cases,
                           kDispatch);
    }

    [[nodiscard]] std::string TailCall(std::uint64_t target) const {
        if (const std::optional<std::string> callee = Callee(target)) {
            return std::format("__attribute__((musttail)) return {}(c, ret);", *callee);
        }
        return std::format("c->pc = {}; {}", Hex(target), kDispatch);
    }
};

}  // namespace

std::string FunctionName(std::uint64_t address, const EmitOptions& options) {
    return std::format("{}{:016x}", options.prefix, address);
}

std::vector<EmittedFunction> EmitFunctions(const Module& module, const Analysis& analysis, const EmitOptions& options) {
    std::vector<EmittedFunction> functions;
    Emitter emitter(module, analysis, options);
    for (const Function& function : analysis.functions) {
        if (!options.takeovers.contains(options.base + function.entry)) {
            functions.push_back(emitter.Write(function));
        }
    }
    std::ranges::sort(functions, {}, &EmittedFunction::address);
    return functions;
}

namespace {

// A file of `functions` that also declares `more` (lifted functions or takeovers).
std::string File(const std::vector<const EmittedFunction*>& functions, std::set<std::string> more,
                 const EmitOptions& options) {
    std::set<std::string>& calls = more;
    std::set<std::string> hooks;
    for (const EmittedFunction* function : functions) {
        calls.insert(function->calls.begin(), function->calls.end());
        hooks.insert(function->hooks.begin(), function->hooks.end());
    }
    std::string code = std::format(
        "/* Generated by biwa: {} functions{}. */\n\n"
        "#include \"biwa/a64/{}\"\n"
        "#include \"biwa/a64/lifted.h\"\n\n"
        "#define BIWA_READ_FPSR() sem_get_fpsr(c)\n"
        "#define BIWA_WRITE_FPSR(v) sem_set_fpsr(c, (v))\n"
        "#define BIWA_WRITE_FPCR(v) {}(c, (v))\n"
        "#define BIWA_READ_CNTPCT() rt_counter()\n\n",
        functions.size(), options.fast_fp ? "" : ", strict_fp", options.fast_fp ? "a64_fast.h" : "a64_sem.h",
        options.fast_fp ? "biwa_write_fpcr_fast" : "biwa_write_fpcr");
    for (const std::string& name : calls) {
        code += std::format("void {}(BiwaCpu* restrict c, uint64_t ret);\n", name);
    }
    for (const std::string& name : hooks) {
        code += std::format("void {}(BiwaCpu* restrict c);\n", name);
    }
    code += '\n';
    for (const EmittedFunction* function : functions) {
        code += function->code;
    }
    return code;
}

}  // namespace

std::string EmitFile(const std::vector<const EmittedFunction*>& functions, const EmitOptions& options) {
    return File(functions, {}, options);
}

std::map<std::uint64_t, std::uint64_t> ResumeSites(const Analysis& analysis, const EmitOptions& options) {
    std::map<std::uint64_t, std::uint64_t> sites;
    for (const Function& function : analysis.functions) {
        const std::uint64_t address = options.base + function.entry;
        if (!options.takeovers.contains(address)) {
            for (const std::uint64_t site : function.resume_sites) {
                sites.try_emplace(options.base + site, address);
            }
        }
    }
    return sites;
}

std::string TakeoverEntry(std::string_view prefix, std::string_view takeover) {
    return std::format("{}takeover_{}", prefix, takeover);
}

std::string TakeoverWrappers(std::string_view prefix, const std::set<std::string>& takeovers) {
    std::string code;
    for (const std::string& name : takeovers) {
        code += std::format(
            "void {0}(BiwaCpu* restrict c, uint64_t ret);\n"
            "void {1}(BiwaCpu* restrict c, uint64_t ret) {{\n"
            "    BIWA_HOST_FP_SCOPE(c);\n"
            "    {0}(c, ret);\n"
            "}}\n\n",
            name, TakeoverEntry(prefix, name));
    }
    return code;
}

std::map<std::uint64_t, std::string> TableEntries(const Analysis& analysis, const EmitOptions& options) {
    std::map<std::uint64_t, std::string> entries;
    for (const auto& [address, name] : options.takeovers) {
        entries.emplace(address, TakeoverEntry(options.prefix, name));
    }
    for (const Function& function : analysis.functions) {
        const std::uint64_t address = options.base + function.entry;
        entries.try_emplace(address, FunctionName(address, options));
    }
    return entries;
}

namespace {

// `text` inside a C string literal: printable ASCII as it is (escaped where C wants it), anything
// else as three octal digits.
std::string CString(std::string_view text) {
    std::string out;
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (byte >= 0x20 && byte < 0x7F && c != '?') {  // '?': no trigraphs
            out += c;
        } else {
            out += std::format("\\{:03o}", byte);
        }
    }
    return out;
}

// The table's definition, for a file that declares its functions.
std::string TableDefinition(const std::map<std::uint64_t, std::string>& functions, std::string_view table) {
    std::string code = std::format("const BiwaLiftedFunction {}[] = {{\n", table);
    for (const auto& [address, name] : functions) {
        code += std::format("    {{{}, {}}},\n", Hex(address), name);
    }
    if (functions.empty()) {
        code += "    {0, 0},\n";
    }
    code += std::format("}};\nconst unsigned {}_count = {};\n", table, functions.size());
    return code;
}

}  // namespace

std::string EmitTables(const ExecutableTables& tables) {
    std::string code = std::format(
        "/* Generated by biwa: the executable's tables, {} modules, {} functions, {} hooks. */\n\n"
        "#include \"biwa/a64/lifted.h\"\n\n",
        tables.modules.size(), tables.functions.size(), tables.hooks.size());
    std::set<std::string> declared;
    for (const std::string& name : tables.takeovers) {
        declared.insert(TakeoverEntry(tables.prefix, name));  // defined below
    }
    for (const auto& [address, name] : tables.functions) {
        if (declared.insert(name).second) {
            code += std::format("void {}(BiwaCpu* restrict c, uint64_t ret);\n", name);
        }
    }
    for (const auto& [address, name] : tables.hooks) {
        if (declared.insert(name).second) {
            code += std::format("void {}(BiwaCpu* restrict c);\n", name);
        }
    }
    code += '\n' + TakeoverWrappers(tables.prefix, tables.takeovers);
    code += "const BiwaModule biwa_modules[] = {\n";
    for (const ExecutableModule& module : tables.modules) {
        std::string id;
        for (const std::uint8_t byte : module.build_id) {
            id += std::format("{}{:#04x}", id.empty() ? "" : ", ", byte);
        }
        code += std::format("    {{\"{}\", {}, {}, {{{}}}}},\n", module.name, Hex(module.base), Hex(module.size), id);
    }
    if (tables.modules.empty()) {
        code += "    {0, 0, 0, {0}},\n";
    }
    code += std::format("}};\nconst unsigned biwa_modules_count = {};\n\n", tables.modules.size());
    code += TableDefinition(tables.functions, "biwa_functions");
    std::map<std::uint64_t, std::string> takeover_entries;
    for (const auto& [address, name] : tables.functions) {
        if (declared.contains(name) && std::ranges::any_of(tables.takeovers, [&](const std::string& takeover) {
                return TakeoverEntry(tables.prefix, takeover) == name;
            })) {
            takeover_entries.emplace(address, name);
        }
    }
    code += '\n' + TableDefinition(takeover_entries, "biwa_takeovers");
    code += "\nconst BiwaHookEntry biwa_hooks[] = {\n";
    for (const auto& [address, name] : tables.hooks) {
        code += std::format("    {{{}, {}}},\n", Hex(address), name);
    }
    if (tables.hooks.empty()) {
        code += "    {0, 0},\n";
    }
    code += std::format("}};\nconst unsigned biwa_hooks_count = {};\n\n", tables.hooks.size());
    code += "const BiwaResumeSite biwa_resume_sites[] = {\n";
    for (const auto& [address, function] : tables.resume_sites) {
        code += std::format("    {{{}, {}}},\n", Hex(address), Hex(function));
    }
    if (tables.resume_sites.empty()) {
        code += "    {0, 0},\n";
    }
    code += std::format("}};\nconst unsigned biwa_resume_sites_count = {};\n\n", tables.resume_sites.size());
    std::string words;
    std::string patches;
    std::size_t next = 0;
    for (const auto& [address, patch] : tables.patches) {
        for (const std::uint32_t word : patch) {
            words += std::format("{}{:#010x}", words.empty() ? "" : ", ", word);
        }
        patches += std::format("    {{{}, {}, biwa_patch_words + {}}},\n", Hex(address), patch.size(), next);
        next += patch.size();
    }
    code += std::format("static const uint32_t biwa_patch_words[] = {{{}}};\n", words.empty() ? "0" : words);
    code += "const BiwaPatch biwa_patches[] = {\n" + (patches.empty() ? std::string("    {0, 0, 0},\n") : patches);
    code += std::format("}};\nconst unsigned biwa_patches_count = {};\n\n", tables.patches.size());
    code += std::format("const int biwa_strict_fp = {};\n\n", tables.strict_fp ? 1 : 0);
    code += "const BiwaSymbol biwa_symbols[] = {\n";
    for (const auto& [address, symbol] : tables.symbols) {
        code += std::format("    {{{}, {}, \"{}\"}},\n", Hex(address), Hex(symbol.size), CString(symbol.name));
    }
    if (tables.symbols.empty()) {
        code += "    {0, 0, 0},\n";
    }
    return code + std::format("}};\nconst unsigned biwa_symbols_count = {};\n", tables.symbols.size());
}

std::string Emit(const Module& module, const Analysis& analysis, const EmitOptions& options) {
    const std::vector<EmittedFunction> functions = EmitFunctions(module, analysis, options);
    std::vector<const EmittedFunction*> all;
    all.reserve(functions.size());
    for (const EmittedFunction& function : functions) {
        all.push_back(&function);
    }
    std::set<std::string> takeovers;
    std::set<std::string> entries;  // the table holds them, called or not
    for (const auto& [address, name] : options.takeovers) {
        takeovers.insert(name);
        entries.insert(TakeoverEntry(options.prefix, name));
    }
    return File(all, std::move(entries), options) + TakeoverWrappers(options.prefix, takeovers) +
           TableDefinition(TableEntries(analysis, options), options.table);
}

}  // namespace biwa::lift
