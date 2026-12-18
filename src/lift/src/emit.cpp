// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/emit.h"

#include <algorithm>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <map>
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

using Registers = std::bitset<CallWriter::kRegisters>;

// The registers phase 2 keeps in locals, and the flags among them.
Registers Promoted() {
    Registers registers;
    for (unsigned reg = 0; reg < CallWriter::kRegisters; ++reg) {
        registers.set(reg, CallWriter::Promoted(reg));
    }
    return registers;
}
Registers Flags() { return Registers().set(CallWriter::kFlags); }

// Where code that keeps registers in locals (phase 2) meets code that reads or changes them in `c`,
// and what is written back there and read again after (docs/design/04-cpu-recompiler.md,
// "Registers in locals"). The flags are not kept across calls and returns: AAPCS64 leaves them
// undefined there, and compiled code never reads them before setting them.
enum class SyncKind : std::uint8_t {
    kCall,      // BL, BLR, a guarded call: the registers but the flags written back; all read again
    kContinue,  // SVC, a port's hook: all written back, all read again
    kFpcr,      // MSR FPCR: the registers but the flags written back and read again (a barrier)
    kExit,      // dispatch, a tail call, a trap: all written back
    kReturn,    // RET to the caller: the registers but the flags written back
};

struct Sync {
    SyncKind kind;
    bool guarded = false;  // a guarded call, which may go on at the function's resume sites
    Registers dirty;       // the locals that may differ from `c` before it
    Registers write_back;
    Registers reload;
};

// What an instruction does to the locals, in order: reads them, writes them, or meets `c`.
struct Step {
    enum class Type : std::uint8_t { kRead, kWrite, kSync } type;
    Registers registers;   // kRead, kWrite
    std::size_t sync = 0;  // kSync: the index in the function's syncs
};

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
        strict_ = options_.strict_state;
        writer.locals = !strict_;
        syncs_.clear();
        traps_.clear();
        branches_.clear();
        steps_.assign(function.blocks.size(), {});
        used_.reset();
        writer.text = std::format("BIWA_LIFTED_CODE void {}(BiwaCpu* restrict c, uint64_t ret) {{\n",
                                  FunctionName(base + function.entry, options_));
        const std::size_t declarations = writer.text.size();  // where the locals go, once known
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
            steps_block_ = &steps_[i];
            for (std::uint64_t at = block.begin; at < block.end; at += 4) {
                Instruction(writer, at, at + 4 == block.end);
            }
            const std::uint64_t next = base + block.end;
            switch (block.exit) {
                case BlockExit::kFallthrough:
                case BlockExit::kConditional:
                    if (!Follows(function, i)) {
                        writer.text += labels_.contains(next) ? std::format("goto {};\n", Label(next))
                                                              : std::format("c->pc = {}; {}\n", Hex(next), Dispatch());
                    }
                    break;
                case BlockExit::kOutOfRange:  // on to the code after it, as the CPU would go
                    writer.text += std::format("c->pc = {}; {}\n", Hex(next), Dispatch());
                    break;
                default:  // the last instruction branched, returned or trapped
                    break;
            }
            Take(branches_);  // the dispatch at its end, a step of this block
        }
        writer.text += "}\n\n";
        if (writer.locals) {
            Analyze(function);
            writer.text.insert(declarations, CallWriter::Declarations(used_));
            writer.text = Fill(writer.text);
        }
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
                const std::string tail = Statement(TailCall(import->second));
                return {"{ const uint64_t target = ", std::format("; if (target == {}) {} c->pc = target; {} }}",
                                                                  Hex(import->second), tail, Dispatch())};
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
                    std::format("; switch (target) {{ {}default: c->pc = target; {} }} }}", cases, Dispatch())};
        }
        return {"c->pc = ", std::format("; {}", Dispatch())};
    }
    // BL: a direct call, or dispatch. In a function with resume sites, a guarded call.
    [[nodiscard]] Around CallDirect(std::uint64_t target, std::uint64_t next) const override {
        const std::optional<std::string> callee = Callee(target);
        const bool guarded = !resume_sites_.empty();
        const std::size_t sync = Record(SyncKind::kCall, guarded);
        if (guarded) {
            const std::string resume = Resume();
            return {
                std::format("{{ {}const uint64_t resume = rt_guarded_call(c, {}, {}, {}, {}); {}{} }}", Before(sync),
                            callee.value_or("0"), Hex(target), Hex(next), Hex(owner_), After(sync), resume),
                ""};
        }
        if (callee) {
            return {std::format("{}{}(c, {});{}", Before(sync), *callee, Hex(next), After(sync)), ""};
        }
        return {std::format("{}rt_call(c, {}, {});{}", Before(sync), Hex(target), Hex(next), After(sync)), ""};
    }
    [[nodiscard]] Around CallIndirect(std::uint64_t next) const override {
        const bool guarded = !resume_sites_.empty();
        const std::size_t sync = Record(SyncKind::kCall, guarded);
        if (strict_) {  // phase 1: the target read in the call
            if (guarded) {
                const std::string resume = Resume();
                return {"{ const uint64_t resume = rt_guarded_call(c, 0, ",
                        std::format(", {}, {}); {} }}", Hex(next), Hex(owner_), resume)};
            }
            return {"rt_call(c, ", std::format(", {});", Hex(next))};
        }
        if (guarded) {
            const std::string resume = Resume();
            return {"{ const uint64_t target = ",
                    std::format("; {}const uint64_t resume = rt_guarded_call(c, 0, target, {}, {}); {}{} }}",
                                Before(sync), Hex(next), Hex(owner_), After(sync), resume)};
        }
        return {"{ const uint64_t target = ",
                std::format("; {}rt_call(c, target, {});{} }}", Before(sync), Hex(next), After(sync))};
    }
    // RET: back to the caller when the target is the address it called from; anywhere else
    // (longjmp, the unwinder, a changed X30) through dispatch.
    [[nodiscard]] Around Return() const override {
        const std::size_t sync = Record(SyncKind::kReturn);
        const std::string back = Statement(Before(sync) + "return;");
        return {"{ const uint64_t r = ", std::format("; if (r == ret) {} c->pc = r; {} }}", back, Dispatch())};
    }
    [[nodiscard]] Around SupervisorCall(unsigned imm) const override {
        const std::size_t sync = Record(SyncKind::kContinue);
        return {std::format("c->pc = {}; {}rt_svc(c, {});{}", Hex(pc_ + 4), Before(sync), imm, After(sync)), ""};
    }
    // MSR FPCR: the registers written back before and read again after, so that no FP operation
    // moves across it (docs/design/04-cpu-recompiler.md, "Fast path in lifted code").
    [[nodiscard]] Around WriteFpcr() const override {
        if (strict_) {
            return Terminators::WriteFpcr();
        }
        const std::size_t sync = Record(SyncKind::kFpcr);
        return {"{ const uint64_t fpcr = ", std::format("; {}BIWA_WRITE_FPCR(fpcr);{} }}", Before(sync), After(sync))};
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
    // Phase 2: the function's syncs, each block's steps, and the registers it uses. The syncs the
    // instruction being lowered makes before its writes (traps) and after them (branches, calls,
    // MSR FPCR).
    bool strict_ = false;  // phase 1 for the function being written (options.strict_state)
    mutable std::vector<Sync> syncs_;
    std::vector<std::vector<Step>> steps_;
    std::vector<Step>* steps_block_ = nullptr;
    Registers used_;
    mutable std::vector<std::size_t> traps_;
    mutable std::vector<std::size_t> branches_;
    mutable bool trapping_ = false;  // in Stop: its sync is a trap's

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
            const std::size_t sync = Record(SyncKind::kContinue);
            Take(branches_);  // before the instruction
            writer.text += std::format("c->pc = {}; {}{{ BIWA_HOST_FP_SCOPE(c); {}(c); }}{}\n", Hex(pc_), Before(sync),
                                       hook->second, After(sync));
            emitted_->hooks.insert(hook->second);
        }
        writer.read_registers.reset();
        writer.written_registers.reset();
        const std::optional<a64::Op> op = a64::Decode(word);
        if (!op) {
            writer.text += Stop("BIWA_TRAP_UNDEFINED") + "\n";
            Take(traps_);
            return;
        }
        writer.text += "{\n";
        bool done = a64::Lower(writer, *op, word, pc_) == a64::Lowered::kDone;
        if (!done) {
            writer.text += Stop("BIWA_TRAP_UNDEFINED") + "\n";
        }
        writer.text += "}\n";
        // The steps: reads, the traps (before any write), writes (unless it stopped), the rest.
        const Registers promoted = Promoted();
        used_ |= (writer.read_registers | writer.written_registers) & promoted;
        if (steps_block_ != nullptr) {
            steps_block_->push_back(Step{Step::Type::kRead, writer.read_registers & promoted});
        }
        Take(traps_);
        if (done && steps_block_ != nullptr) {
            steps_block_->push_back(Step{Step::Type::kWrite, writer.written_registers & promoted});
        }
        Take(branches_);
    }

    // The syncs made since the last call, as steps of the block, in the order they were made.
    void Take(std::vector<std::size_t>& syncs) {
        for (const std::size_t sync : syncs) {
            if (steps_block_ != nullptr) {
                steps_block_->push_back(Step{Step::Type::kSync, {}, sync});
            }
        }
        syncs.clear();
    }

    // A sync of the function, with placeholders for its write-back (Before) and reload (After),
    // which Fill replaces. Nothing in phase 1.
    std::size_t Record(SyncKind kind, bool guarded = false) const {
        syncs_.push_back(Sync{.kind = kind, .guarded = guarded, .dirty = {}, .write_back = {}, .reload = {}});
        (trapping_ ? traps_ : branches_).push_back(syncs_.size() - 1);
        return syncs_.size() - 1;
    }
    [[nodiscard]] std::string Before(std::size_t sync) const { return strict_ ? "" : std::format("\x1d{}b\x1d", sync); }
    [[nodiscard]] std::string After(std::size_t sync) const { return strict_ ? "" : std::format("\x1d{}a\x1d", sync); }

    // `code` as one statement: in braces when phase 2 wrote a write-back before it.
    [[nodiscard]] std::string Statement(const std::string& code) const { return strict_ ? code : "{ " + code + " }"; }

    // Dispatch from here: an exit.
    [[nodiscard]] std::string Dispatch() const {
        const std::size_t sync = Record(SyncKind::kExit);
        return Before(sync) + std::string(kDispatch);
    }

    // A guest exception at this instruction: the runtime stops; the function returns if it does not.
    [[nodiscard]] std::string Stop(std::string_view kind) const {
        trapping_ = true;
        const std::size_t sync = Record(SyncKind::kExit);
        trapping_ = false;
        return std::format("{{ c->pc = {}; {}rt_trap(c, {}); return; }}", Hex(pc_), Before(sync), kind);
    }

    // After a guarded call: on to the resume site it returned, if any.
    [[nodiscard]] std::string Resume() const {
        std::string cases;
        for (const std::uint64_t site : resume_sites_) {
            cases += std::format("case {}: goto {}; ", Hex(site), Label(site));
        }
        return std::format("if (resume != 0) {{ switch (resume) {{ {}default: c->pc = resume; {} }} }}", cases,
                           Dispatch());
    }

    [[nodiscard]] std::string TailCall(std::uint64_t target) const {
        if (const std::optional<std::string> callee = Callee(target)) {
            const std::size_t sync = Record(SyncKind::kExit);
            return std::format("{}__attribute__((musttail)) return {}(c, ret);", Before(sync), *callee);
        }
        return std::format("c->pc = {}; {}", Hex(target), Dispatch());
    }

    // The blocks each block goes on to, as its code does (gotos, its jump table), and the resume
    // sites a guarded call in it may go on at; by index.
    struct Edges {
        std::vector<std::vector<std::size_t>> next;
        std::vector<std::size_t> resume;  // the resume sites' blocks
    };
    [[nodiscard]] Edges EdgesOf(const Function& function) const {
        const std::uint64_t base = options_.base;
        std::map<std::uint64_t, std::size_t> at;
        for (std::size_t i = 0; i < function.blocks.size(); ++i) {
            at.emplace(base + function.blocks[i].begin, i);
        }
        Edges edges{.next = std::vector<std::vector<std::size_t>>(function.blocks.size()), .resume = {}};
        const auto edge = [&](std::size_t from, std::uint64_t to) {
            if (const auto found = at.find(to); found != at.end() && labels_.contains(to)) {
                edges.next[from].push_back(found->second);
            }
        };
        for (std::size_t i = 0; i < function.blocks.size(); ++i) {
            const Block& block = function.blocks[i];
            switch (block.exit) {
                case BlockExit::kFallthrough:
                case BlockExit::kConditional:
                    if (Follows(function, i)) {
                        edges.next[i].push_back(i + 1);
                    } else {
                        edge(i, base + block.end);
                    }
                    if (block.exit == BlockExit::kConditional) {
                        edge(i, base + block.target);
                    }
                    break;
                case BlockExit::kBranch:
                    edge(i, base + block.target);
                    break;
                case BlockExit::kJumpTable:
                    for (const JumpTable& table : function.jump_tables) {
                        if (table.branch + 4 == block.end) {
                            for (const std::uint64_t target : table.targets) {
                                edge(i, base + target);
                            }
                        }
                    }
                    break;
                default:
                    break;
            }
        }
        for (const std::uint64_t site : resume_sites_) {
            edges.resume.push_back(at.at(site));
        }
        return edges;
    }

    // Phase 2's analysis of the function's steps: forward, the locals that may differ from `c` at
    // each sync (written since the last sync on some path); backward, the locals each sync must
    // read again (those a later step reads, or writes back while they may still hold the value
    // read here, before writing them).
    void Analyze(const Function& function) {
        const Edges edges = EdgesOf(function);
        const std::size_t blocks = function.blocks.size();
        const Registers flags = Flags();
        const Registers all = Promoted();
        // Forward: dirty at each block's start, from the function's entry (nothing dirty).
        std::vector<Registers> dirty_in(blocks);
        std::vector<bool> reached(blocks, false);
        for (std::size_t i = 0; i < blocks; ++i) {
            if (function.blocks[i].begin == function.entry) {
                reached[i] = true;
            }
        }
        for (const std::size_t site : edges.resume) {
            reached[site] = true;  // after a guarded call's reload: nothing dirty
        }
        const auto forward = [&](std::size_t i, bool record) {
            Registers dirty = dirty_in[i];
            for (const Step& step : steps_[i]) {
                if (step.type == Step::Type::kWrite) {
                    dirty |= step.registers;
                } else if (step.type == Step::Type::kSync) {
                    Sync& sync = syncs_[step.sync];
                    if (record) {
                        sync.dirty |= dirty;
                    }
                    switch (sync.kind) {
                        case SyncKind::kCall:
                        case SyncKind::kContinue:
                            dirty.reset();
                            break;
                        case SyncKind::kFpcr:
                            dirty &= flags;
                            break;
                        default:  // an exit: what goes on past it is unchanged
                            break;
                    }
                }
            }
            return dirty;
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (std::size_t i = 0; i < blocks; ++i) {
                if (!reached[i]) {
                    continue;
                }
                const Registers out = forward(i, false);
                for (const std::size_t next : edges.next[i]) {
                    const Registers in = dirty_in[next] | out;
                    if (in != dirty_in[next] || !reached[next]) {
                        dirty_in[next] = in;
                        reached[next] = true;
                        changed = true;
                    }
                }
            }
        }
        for (std::size_t i = 0; i < blocks; ++i) {
            (void)forward(i, true);
        }
        for (Sync& sync : syncs_) {
            sync.write_back =
                sync.dirty & (sync.kind == SyncKind::kExit || sync.kind == SyncKind::kContinue ? all : all & ~flags);
        }
        // Backward: live at each block's start.
        std::vector<Registers> live_in(blocks);
        const auto backward = [&](std::size_t i, bool record) {
            Registers live;
            for (const std::size_t next : edges.next[i]) {
                live |= live_in[next];
            }
            for (auto step = steps_[i].rbegin(); step != steps_[i].rend(); ++step) {
                switch (step->type) {
                    case Step::Type::kRead:
                        live |= step->registers;
                        break;
                    case Step::Type::kWrite:
                        live &= ~step->registers;
                        break;
                    case Step::Type::kSync: {
                        Sync& sync = syncs_[step->sync];
                        if (sync.kind == SyncKind::kExit || sync.kind == SyncKind::kReturn) {
                            live |= sync.write_back;
                            break;
                        }
                        Registers after = live;
                        if (sync.guarded) {
                            for (const std::size_t site : edges.resume) {
                                after |= live_in[site];
                            }
                        }
                        const Registers reloaded = sync.kind == SyncKind::kFpcr ? all & ~flags : all;
                        if (record) {
                            sync.reload = after & reloaded;
                        }
                        live = (after & ~reloaded) | sync.write_back;
                        break;
                    }
                }
            }
            return live;
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (std::size_t i = blocks; i-- > 0;) {
                const Registers in = backward(i, false);
                if (in != live_in[i]) {
                    live_in[i] = in;
                    changed = true;
                }
            }
        }
        for (std::size_t i = 0; i < blocks; ++i) {
            (void)backward(i, true);
        }
    }

    // `text` with each sync's placeholders replaced by its write-back and reload.
    [[nodiscard]] std::string Fill(const std::string& text) const {
        std::string out;
        out.reserve(text.size() + text.size() / 4);
        std::size_t from = 0;
        for (std::size_t at = text.find('\x1d'); at != std::string::npos; at = text.find('\x1d', from)) {
            const std::size_t end = text.find('\x1d', at + 1);
            out.append(text, from, at - from);
            const std::size_t sync = std::stoul(text.substr(at + 1, end - at - 2));
            out += text[end - 1] == 'b' ? CallWriter::WriteBack(syncs_[sync].write_back)
                                        : CallWriter::Reload(syncs_[sync].reload);
            from = end + 1;
        }
        out.append(text, from);
        return out;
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
