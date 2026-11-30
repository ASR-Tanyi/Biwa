// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/functions.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <map>
#include <optional>
#include <set>

#include "biwa/a64/decoder.h"

namespace biwa::lift {
namespace {

using a64::Op;

// A function stops being followed after this many instructions (a guard against runaway code).
constexpr std::size_t kMaxInstructions = std::size_t{1} << 20;

// What an instruction does to control flow.
enum class Flow : std::uint8_t { kNext, kCall, kBranch, kConditional, kTailCall, kReturn, kIndirect, kTrap };

struct Instruction {
    Flow flow = Flow::kNext;
    std::uint64_t target = 0;  // kCall, kBranch, kConditional, kTailCall
};

std::uint64_t SignExtend(std::uint64_t value, unsigned bits) {
    const std::uint64_t sign = std::uint64_t{1} << (bits - 1);
    return ((value & ((sign << 1) - 1)) ^ sign) - sign;
}

// The branch target of a PC-relative immediate in bits [low, low + width) of `word`, in words.
std::uint64_t Target(std::uint64_t address, std::uint32_t word, unsigned low, unsigned width) {
    return address + 4 * SignExtend((word >> low) & ((1u << width) - 1), width);
}

Instruction Classify(std::optional<Op> op, std::uint32_t word, std::uint64_t address) {
    if (!op) {
        return {.flow = Flow::kTrap};
    }
    switch (*op) {
        case Op::B_uncond:
            return {.flow = Flow::kBranch, .target = Target(address, word, 0, 26)};
        case Op::BL:
            return {.flow = Flow::kCall, .target = Target(address, word, 0, 26)};
        case Op::B_cond:
        case Op::CBZ:
        case Op::CBNZ:
            return {.flow = Flow::kConditional, .target = Target(address, word, 5, 19)};
        case Op::TBZ:
        case Op::TBNZ:
            return {.flow = Flow::kConditional, .target = Target(address, word, 5, 14)};
        case Op::BR:
            return {.flow = Flow::kIndirect};
        case Op::RET:
            return {.flow = Flow::kReturn};
        case Op::BRK:
            return {.flow = Flow::kTrap};
        default:
            return {};
    }
}

bool EndsBlock(Flow flow) { return flow != Flow::kNext && flow != Flow::kCall; }

// The module's code: .text words and its FDEs.
class Code {
   public:
    explicit Code(const Module& module) : module_(module) {
        for (const Fde& fde : module.fdes) {
            boundaries_.push_back(fde.begin);
            boundaries_.push_back(fde.begin + fde.size);
        }
        std::ranges::sort(boundaries_);
    }

    // Whether `address` is an instruction slot in .text.
    [[nodiscard]] bool Contains(std::uint64_t address) const {
        return address % 4 == 0 && module_.text.Contains(address) && address + 4 <= module_.image.size();
    }

    [[nodiscard]] std::uint32_t Word(std::uint64_t address) const {
        std::uint32_t word = 0;
        std::memcpy(&word, module_.image.data() + address, 4);
        return word;
    }

    // Whether running on from the instruction before `next` leaves the code it belongs to: the end
    // of .text, or an FDE's end or start (FDEs do not overlap).
    [[nodiscard]] bool StopsFallthrough(std::uint64_t next) const {
        return !Contains(next) || std::ranges::binary_search(boundaries_, next);
    }

    // Whether a B at `site` to `target` leaves the function that starts at `entry`: a target
    // outside .text or in another FDE (or out of the site's FDE), or an entry that is not inside
    // the site's FDE (a mid-function entry, such as an ADR's label, stays a branch).
    [[nodiscard]] bool IsTailCall(std::uint64_t entry, std::uint64_t site, std::uint64_t target,
                                  const std::map<std::uint64_t, Entry>& entries) const {
        if (target == entry) {
            return false;
        }
        if (!Contains(target)) {
            return true;
        }
        const std::size_t fde = FdeOf(target);
        if (fde != FdeOf(site)) {
            return true;
        }
        return entries.contains(target) && (fde == module_.fdes.size() || module_.fdes[fde].begin == target);
    }

    // Whether `address` lies inside an FDE, past its start: a label of that function.
    [[nodiscard]] bool IsInsideFde(std::uint64_t address) const {
        const std::size_t fde = FdeOf(address);
        return fde != module_.fdes.size() && module_.fdes[fde].begin != address;
    }

    // The FDE `address` lies in, or the number of FDEs when none does.
    [[nodiscard]] std::size_t FdeOf(std::uint64_t address) const {
        const auto it = std::ranges::upper_bound(module_.fdes, address, {}, [](const Fde& fde) { return fde.begin; });
        if (it == module_.fdes.begin()) {
            return module_.fdes.size();
        }
        const auto& fde = *std::prev(it);
        return address < fde.begin + fde.size ? static_cast<std::size_t>(std::prev(it) - module_.fdes.begin())
                                              : module_.fdes.size();
    }

   private:
    const Module& module_;
    std::vector<std::uint64_t> boundaries_;
};

// Follows the code reachable from `entry` and cuts it into blocks. Entries it finds (calls, tail
// calls out of the FDE, ADR / ADRP + ADD constants in .text) go to `found`.
Function Build(const Code& code, std::uint64_t entry, const std::map<std::uint64_t, Entry>& entries,
               std::vector<Entry>& found) {
    const auto discover = [&](std::uint64_t address, EntrySource source, std::uint64_t from) {
        if (code.Contains(address) && !entries.contains(address) &&
            (source != EntrySource::kAddress || !code.IsInsideFde(address))) {
            found.push_back({.address = address, .source = source, .from = from});
        }
    };
    std::map<std::uint64_t, Instruction> seen;
    std::set<std::uint64_t> leaders{entry};
    std::vector<std::uint64_t> work{entry};
    while (!work.empty() && seen.size() < kMaxInstructions) {
        std::uint64_t at = work.back();
        work.pop_back();
        std::array<std::optional<std::uint64_t>, 32> pages{};  // ADRP results along this run
        while (!seen.contains(at)) {
            const std::uint32_t word = code.Word(at);
            const std::optional<Op> op = a64::Decode(word);
            Instruction instruction = Classify(op, word, at);
            if (op == Op::ADR) {
                discover(at + SignExtend((((word >> 5) & 0x7FFFF) << 2) | ((word >> 29) & 3), 21),
                         EntrySource::kAddress, at);
            } else if (op == Op::ADRP) {
                const std::uint64_t page = (((word >> 5) & 0x7FFFF) << 2) | ((word >> 29) & 3);
                pages[word & 31] = (at & ~std::uint64_t{0xFFF}) + (SignExtend(page, 21) << 12);
            } else if (op == Op::ADD_imm && (word >> 31) != 0) {
                const std::optional<std::uint64_t> page = pages[(word >> 5) & 31];
                if (page) {
                    const std::uint64_t imm = std::uint64_t{(word >> 10) & 0xFFF} << (((word >> 22) & 1) * 12);
                    discover(*page + imm, EntrySource::kAddress, at);
                }
                pages[word & 31].reset();
            }
            if (instruction.flow == Flow::kBranch && code.IsTailCall(entry, at, instruction.target, entries)) {
                instruction.flow = Flow::kTailCall;
                discover(instruction.target, EntrySource::kCall, at);
            }
            seen.emplace(at, instruction);
            if (instruction.flow == Flow::kCall) {
                discover(instruction.target, EntrySource::kCall, at);
            }
            if ((instruction.flow == Flow::kBranch || instruction.flow == Flow::kConditional) &&
                code.Contains(instruction.target)) {
                leaders.insert(instruction.target);
                work.push_back(instruction.target);
            }
            if (EndsBlock(instruction.flow) && instruction.flow != Flow::kConditional) {
                break;
            }
            if (code.StopsFallthrough(at + 4)) {
                break;
            }
            at += 4;
            if (instruction.flow == Flow::kConditional) {
                leaders.insert(at);
                work.push_back(at);
                break;
            }
        }
    }

    Function function;
    function.entry = entry;
    std::optional<Block> open;
    const auto close = [&](BlockExit exit) {
        open->exit = exit;
        function.blocks.push_back(*open);
        open.reset();
    };
    for (const auto& [at, instruction] : seen) {
        if (open && (at != open->end || leaders.contains(at))) {
            close(at == open->end ? BlockExit::kFallthrough : BlockExit::kOutOfRange);
        }
        if (!open) {
            open = Block{.begin = at, .end = at};
        }
        open->end = at + 4;
        if (EndsBlock(instruction.flow)) {
            open->target = instruction.target;
        }
        switch (instruction.flow) {
            case Flow::kNext:
            case Flow::kCall:
                break;
            case Flow::kBranch:
                close(BlockExit::kBranch);
                break;
            case Flow::kConditional:
                close(BlockExit::kConditional);
                break;
            case Flow::kTailCall:
                close(BlockExit::kTailCall);
                break;
            case Flow::kReturn:
                close(BlockExit::kReturn);
                break;
            case Flow::kIndirect:
                close(BlockExit::kIndirect);
                break;
            case Flow::kTrap:
                close(BlockExit::kTrap);
                break;
        }
        if (instruction.flow == Flow::kCall) {
            function.calls.push_back(instruction.target);
        }
    }
    if (open) {
        close(BlockExit::kOutOfRange);
    }
    std::ranges::sort(function.calls);
    const auto [first, last] = std::ranges::unique(function.calls);
    function.calls.erase(first, last);
    return function;
}

}  // namespace

Analysis Analyze(const Module& module, const std::vector<Entry>& seeds) {
    const Code code(module);
    std::map<std::uint64_t, Entry> entries;
    std::vector<std::uint64_t> work;
    for (const Entry& seed : seeds) {
        if (code.Contains(seed.address) && entries.try_emplace(seed.address, seed).second) {
            work.push_back(seed.address);
        }
    }
    // Find every entry first, so that the final pass knows them all when it tells a branch from
    // a tail call.
    std::vector<Entry> found;
    while (!work.empty()) {
        const std::uint64_t address = work.back();
        work.pop_back();
        if (!a64::Decode(code.Word(address))) {
            continue;
        }
        found.clear();
        Build(code, address, entries, found);
        for (const Entry& entry : found) {
            if (entries.try_emplace(entry.address, entry).second) {
                work.push_back(entry.address);
            }
        }
    }
    Analysis analysis;
    std::map<std::uint64_t, Entry> accepted;
    for (const auto& [address, entry] : entries) {
        if (a64::Decode(code.Word(address))) {
            accepted.emplace(address, entry);
            analysis.entries.push_back(entry);
        } else {
            analysis.rejected.push_back(entry);
        }
    }
    analysis.functions.reserve(analysis.entries.size());
    for (const Entry& entry : analysis.entries) {
        analysis.functions.push_back(Build(code, entry.address, accepted, found));
    }
    return analysis;
}

}  // namespace biwa::lift
