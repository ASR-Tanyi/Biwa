// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/functions.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string_view>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/decoder.h"

namespace biwa::lift {
namespace {

using a64::Op;

// A function stops being followed after this many instructions (a guard against runaway code).
constexpr std::size_t kMaxInstructions = std::size_t{1} << 20;

// How many instructions a backward slice from a BR looks at, at most (tables' addresses are
// often set up well before the dispatch, outside a loop).
constexpr std::uint64_t kSliceLength = 1024;

// The most entries a table bounded by a low-bit mask alone (no CMP) may have: a byte's values.
// Clang bounds a switch over all values of a masked field (`switch (x & 3)`) by the AND alone.
constexpr std::uint64_t kMaxMaskedEntries = 256;

// What an instruction does to control flow.
enum class Flow : std::uint8_t {
    kNext,
    kCall,
    kBranch,
    kConditional,
    kTailCall,
    kReturn,
    kIndirect,
    kTrap,
    kJumpTable,
    kImport,
};

struct Instruction {
    Flow flow = Flow::kNext;
    std::uint64_t target = 0;  // kCall, kBranch, kConditional, kTailCall; the table or GOT slot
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
            if ((word & 15) >= 14) {  // B.AL and B.NV always branch
                return {.flow = Flow::kBranch, .target = Target(address, word, 5, 19)};
            }
            return {.flow = Flow::kConditional, .target = Target(address, word, 5, 19)};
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

// The module's code: .text words outside the ignored ranges, its FDEs, and the given jump tables.
class Code {
   public:
    Code(const Module& module, const AnalysisOptions& options) : module_(module), ignored_(options.ignored) {
        for (const Fde& fde : module.fdes) {
            boundaries_.push_back(fde.begin);
            boundaries_.push_back(fde.begin + fde.size);
        }
        std::ranges::sort(boundaries_);
        std::ranges::sort(ignored_, {}, &Range::begin);
        for (const JumpTable& table : options.jump_tables) {
            given_.emplace(table.branch, table);
        }
    }

    // Whether `address` is an instruction slot in .text, outside the ignored ranges.
    [[nodiscard]] bool Contains(std::uint64_t address) const {
        if (address % 4 != 0 || !module_.text.Contains(address) || address + 4 > module_.image.size()) {
            return false;
        }
        const auto after = std::ranges::upper_bound(ignored_, address, {}, &Range::begin);
        return std::none_of(ignored_.begin(), after, [&](const Range& range) { return range.Contains(address); });
    }

    // The jump table given for the BR at `at`, with its targets read: those in code, sorted.
    [[nodiscard]] std::optional<JumpTable> GivenTable(std::uint64_t at) const {
        const auto found = given_.find(at);
        if (found == given_.end()) {
            return std::nullopt;
        }
        JumpTable table = found->second;
        table.targets.clear();
        for (std::uint64_t i = 0; i < table.count; ++i) {
            const std::optional<std::uint64_t> raw = Read(table.table + i * table.entry_size, table.entry_size);
            if (!raw) {
                break;
            }
            const std::uint64_t value = table.is_signed ? SignExtend(*raw, 8 * table.entry_size) : *raw;
            if (const std::uint64_t target = table.base + (value << table.shift); Contains(target)) {
                table.targets.push_back(target);
            }
        }
        std::ranges::sort(table.targets);
        const auto [first, last] = std::ranges::unique(table.targets);
        table.targets.erase(first, last);
        return table;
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

    // The `size` bytes (1, 2, 4 or 8) of the image at `offset`, little-endian, if they lie in it.
    [[nodiscard]] std::optional<std::uint64_t> Read(std::uint64_t offset, unsigned size) const {
        if (offset > module_.image.size() || module_.image.size() - offset < size) {
            return std::nullopt;
        }
        std::uint64_t value = 0;
        std::memcpy(&value, module_.image.data() + offset, size);
        return value;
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

    [[nodiscard]] std::size_t FdeCount() const { return module_.fdes.size(); }

    // The landing pads of the FDE that starts at `entry`; none when no FDE starts there.
    [[nodiscard]] std::span<const std::uint64_t> LandingPads(std::uint64_t entry) const {
        const std::size_t fde = FdeOf(entry);
        if (fde == module_.fdes.size() || module_.fdes[fde].begin != entry) {
            return {};
        }
        return module_.fdes[fde].landing_pads;
    }

    [[nodiscard]] const Module& module() const { return module_; }

   private:
    const Module& module_;
    std::vector<std::uint64_t> boundaries_;
    std::vector<Range> ignored_;  // by start
    std::map<std::uint64_t, JumpTable> given_;
};

// An instruction of a backward slice.
struct Insn {
    std::uint64_t at = 0;
    std::uint32_t word = 0;
    std::optional<Op> op;
    bool taken = false;  // a conditional branch the slice goes on from at its target

    [[nodiscard]] unsigned Rd() const { return word & 31; }
    [[nodiscard]] unsigned Rn() const { return (word >> 5) & 31; }
    [[nodiscard]] unsigned Rm() const { return (word >> 16) & 31; }
};

// Whether `insn` may write general register `r`. Conservative: a word that does not decode, and
// any general-register form not known to leave its bits 4..0 unwritten, counts as a write.
bool MayWrite(const Insn& insn, unsigned r) {
    if (!insn.op) {
        return true;
    }
    const std::uint32_t w = insn.word;
    if (((w >> 25) & 5) == 4 && ((w >> 26) & 1) != 0) {
        // SIMD & FP load or store: only a writeback changes a general register.
        switch (*insn.op) {
            case Op::STR_imm_fpsimd_1:  // pre- and post-indexed
            case Op::LDR_imm_fpsimd_1:
            case Op::STx_mult_2:  // the structure forms with a post-index register
            case Op::LDx_mult_2:
            case Op::ST1_sngl_2:
            case Op::ST2_sngl_2:
            case Op::ST3_sngl_2:
            case Op::ST4_sngl_2:
            case Op::LD1_sngl_2:
            case Op::LD2_sngl_2:
            case Op::LD3_sngl_2:
            case Op::LD4_sngl_2:
            case Op::LD1R_2:
            case Op::LD2R_2:
            case Op::LD3R_2:
            case Op::LD4R_2:
                return insn.Rn() == r;
            case Op::STP_LDP_fpsimd:
                return ((w >> 23) & 3) != 2 && insn.Rn() == r;  // all but the signed-offset form
            default:
                return false;
        }
    }
    if (((w >> 25) & 7) == 7) {  // SIMD & FP data processing: a few forms write a general register
        switch (*insn.op) {
            case Op::FMOV_float_gen:
            case Op::UMOV:
            case Op::SMOV:
            case Op::FCVTNS_float:
            case Op::FCVTNU_float:
            case Op::FCVTAS_float:
            case Op::FCVTAU_float:
            case Op::FCVTPS_float:
            case Op::FCVTPU_float:
            case Op::FCVTMS_float:
            case Op::FCVTMU_float:
            case Op::FCVTZS_float_int:
            case Op::FCVTZU_float_int:
            case Op::FCVTZS_float_fix:
            case Op::FCVTZU_float_fix:
                return insn.Rd() == r;
            default:
                return false;
        }
    }
    switch (*insn.op) {
        case Op::B_cond:
        case Op::CBZ:
        case Op::CBNZ:
        case Op::TBZ:
        case Op::TBNZ:
        case Op::B_uncond:
        case Op::BR:
        case Op::RET:
        case Op::NOP:
        case Op::HINT:
        case Op::CCMP_reg:  // bits 4..0 are the flags to set, not a register
        case Op::CCMN_reg:
        case Op::CCMP_imm:
        case Op::CCMN_imm:
            return false;
        case Op::STRx_reg:  // with LDRx_reg: STR, LDR, LDRS and PRFM (register offset), by opc
        case Op::LDRx_reg: {
            const unsigned opc = (w >> 22) & 3;
            const bool prefetch = (w >> 30) == 3 && opc == 2;
            return opc != 0 && !prefetch && insn.Rd() == r;
        }
        case Op::BL:
        case Op::BLR:
            return r <= 18 || r == 30;  // a call may change the caller-saved registers
        case Op::SVC:
            return r <= 7;  // results come back in X0..X7
        case Op::STXR:
        case Op::STLXR:
        case Op::STXP:
        case Op::STLXP:
            return insn.Rm() == r;  // the status register
        case Op::LDXP:
        case Op::LDAXP:
            return insn.Rd() == r || ((w >> 10) & 31) == r;
        case Op::STNP_LDNP_gen:
            return ((w >> 22) & 1) != 0 && (insn.Rd() == r || ((w >> 10) & 31) == r);
        case Op::STRx_LDRx_imm_1: {  // pre- or post-indexed: writes the base too
            const bool load = ((w >> 22) & 3) != 0;
            return insn.Rn() == r || (load && insn.Rd() == r);
        }
        case Op::STRx_LDRx_imm_2:
            return ((w >> 22) & 3) != 0 && insn.Rd() == r;
        case Op::STP_LDP_gen: {
            const bool load = ((w >> 22) & 1) != 0;
            const bool writeback = ((w >> 23) & 3) != 2;
            return (writeback && insn.Rn() == r) || (load && (insn.Rd() == r || ((w >> 10) & 31) == r));
        }
        default:
            return insn.Rd() == r;
    }
}

bool SetsFlags(const Insn& insn) {
    if (!insn.op) {
        return true;
    }
    switch (*insn.op) {
        case Op::ADDS_imm:
        case Op::SUBS_imm:
        case Op::ADDS_shift:
        case Op::SUBS_shift:
        case Op::ADDS_ext:
        case Op::SUBS_ext:
        case Op::ANDS_imm:
        case Op::ANDS_shift:
        case Op::BICS:
        case Op::ADCS:
        case Op::SBCS:
        case Op::CCMN_reg:
        case Op::CCMP_reg:
        case Op::CCMN_imm:
        case Op::CCMP_imm:
        case Op::FCMP_float:
        case Op::FCMPE_float:
        case Op::FCCMP_float:
        case Op::FCCMPE_float:
        case Op::MSR_reg:
            return true;
        default:
            return false;
    }
}

// The slice's instruction that last writes `r` before slice[before], if any.
std::optional<std::size_t> Writer(const std::vector<Insn>& slice, std::size_t before, unsigned r) {
    for (std::size_t i = before; i-- > 0;) {
        if (MayWrite(slice[i], r)) {
            return i;
        }
    }
    return std::nullopt;
}

// The address `r` holds before slice[before], when the slice builds it with ADR, or ADRP and ADDs.
std::optional<std::uint64_t> Constant(const std::vector<Insn>& slice, std::size_t before, unsigned r) {
    if (r == 31) {
        return std::nullopt;  // SP or XZR: no address the slice builds
    }
    const std::optional<std::size_t> writer = Writer(slice, before, r);
    if (!writer) {
        return std::nullopt;
    }
    const Insn& insn = slice[*writer];
    const std::uint64_t imm21 = (((insn.word >> 5) & 0x7FFFF) << 2) | ((insn.word >> 29) & 3);
    if (insn.op == Op::ADR) {
        return insn.at + SignExtend(imm21, 21);
    }
    if (insn.op == Op::ADRP) {
        return (insn.at & ~std::uint64_t{0xFFF}) + (SignExtend(imm21, 21) << 12);
    }
    if (insn.op == Op::ADD_imm && (insn.word >> 31) != 0 && ((insn.word >> 22) & 3) <= 1) {
        const std::optional<std::uint64_t> base = Constant(slice, *writer, insn.Rn());
        if (base) {
            return *base + (std::uint64_t{(insn.word >> 10) & 0xFFF} << (((insn.word >> 22) & 1) * 12));
        }
    }
    return std::nullopt;
}

// A value as the slice computes it: register `reg` as written by slice[writer] (or as it was
// before the slice), with only its low bits in `mask` kept by copies and zero-extensions since.
struct Root {
    std::optional<std::size_t> writer;
    unsigned reg = 0;
    std::uint64_t mask = ~std::uint64_t{0};
    std::optional<std::size_t> masked_at;  // the last AND / UBFM #0 that narrowed `mask`
};

// The low-bit mask (2^k - 1) of an AND (immediate) or UBFM #0 that keeps the low bits, if it is one.
std::optional<std::uint64_t> LowBitsMask(const Insn& insn) {
    const std::uint32_t w = insn.word;
    const bool sf = (w >> 31) != 0;
    const unsigned n = (w >> 22) & 1;
    const unsigned immr = (w >> 16) & 0x3F;
    const unsigned imms = (w >> 10) & 0x3F;
    if ((insn.op != Op::AND_imm && insn.op != Op::UBFM) || immr != 0 || n != (sf ? 1u : 0u) || (!sf && imms >= 31) ||
        (insn.op == Op::AND_imm && imms == 63)) {  // all ones: a reserved logical immediate
        return std::nullopt;
    }
    return imms == 63 ? ~std::uint64_t{0} : (std::uint64_t{1} << (imms + 1)) - 1;
}

// Follows `reg` before slice[before] back through register copies and low-bit masks.
Root Trace(const std::vector<Insn>& slice, std::size_t before, unsigned reg) {
    Root root{.writer = std::nullopt, .reg = reg, .mask = ~std::uint64_t{0}, .masked_at = std::nullopt};
    for (int step = 0; step < 8; ++step) {
        root.writer = Writer(slice, before, root.reg);
        if (!root.writer) {
            return root;
        }
        const Insn& insn = slice[*root.writer];
        const std::uint64_t width = (insn.word >> 31) != 0 ? ~std::uint64_t{0} : 0xFFFFFFFF;
        if (insn.op == Op::ORR_shift && insn.Rn() == 31 && ((insn.word >> 10) & 0x3F) == 0) {  // MOV
            root.reg = insn.Rm();
        } else if (const std::optional<std::uint64_t> mask = LowBitsMask(insn)) {
            root.reg = insn.Rn();
            if ((root.mask & *mask) != root.mask) {
                root.masked_at = root.writer;
            }
            root.mask &= *mask;
        } else {
            // Data processing on W registers clears the upper half.
            const bool data_processing = ((insn.word >> 26) & 7) == 4 || ((insn.word >> 25) & 7) == 5;
            if (data_processing && (insn.word >> 31) == 0) {
                root.mask &= 0xFFFFFFFF;
            }
            return root;
        }
        root.mask &= width;
        before = *root.writer;
    }
    return root;
}

// The index of the last slice instruction before slice[before] that `match` accepts.
template <class Match>
std::optional<std::size_t> Last(const std::vector<Insn>& slice, std::size_t before, Match match) {
    for (std::size_t i = before; i > 0; --i) {
        if (match(slice[i - 1])) {
            return i - 1;
        }
    }
    return std::nullopt;
}

// The number of table entries the bounds check that ends in slice[b], a B.cond, allows: a CMP with
// an immediate of the index register (or of one it was copied or masked from), then the branch
// that leaves the table code for larger indices.
std::optional<std::uint64_t> BoundBy(const std::vector<Insn>& slice, std::size_t b, std::size_t load, unsigned index) {
    const Insn& branch = slice[b];
    const unsigned cond = branch.word & 15;
    std::uint64_t extra = 0;
    if ((cond == 8 && !branch.taken) || (cond == 9 && branch.taken)) {  // HI leaves it, or LS enters it
        extra = 1;
    } else if (!((cond == 2 && !branch.taken) || (cond == 3 && branch.taken))) {  // HS leaves, LO enters
        return std::nullopt;
    }
    const std::optional<std::size_t> c = Last(slice, b, SetsFlags);
    if (!c || slice[*c].op != Op::SUBS_imm || slice[*c].Rd() != 31) {
        return std::nullopt;
    }
    const Insn& compare = slice[*c];
    if (compare.Rn() == 31 || index == 31) {
        return std::nullopt;  // CMP of SP, or an index of XZR: no table index
    }
    // The index and the compared register must hold the same value, up to low-bit masks that
    // keep the index no larger than the compared value.
    Root compared = Trace(slice, *c, compare.Rn());
    Root indexed = Trace(slice, load, index);
    const unsigned option = (slice[load].word >> 13) & 7;
    if ((compare.word >> 31) == 0 || option == 2 || option == 6) {
        // A CMP of Wn, or a W index (UXTW, or SXTW of a value an unsigned 32-bit check keeps
        // positive): compilers check the low half only when the upper half is known to be zero.
        compared.mask &= 0xFFFFFFFF;
        indexed.mask &= 0xFFFFFFFF;
    }
    if (indexed.reg != compared.reg || indexed.writer != compared.writer || indexed.mask > compared.mask) {
        return std::nullopt;
    }
    const std::uint64_t imm = std::uint64_t{(compare.word >> 10) & 0xFFF} << (((compare.word >> 22) & 1) * 12);
    return imm + extra;
}

// The bound of the last check of the index before slice[load], past branches that check something else.
std::optional<std::uint64_t> Bound(const std::vector<Insn>& slice, std::size_t load, unsigned index) {
    std::size_t before = load;
    while (const std::optional<std::size_t> b = Last(slice, before, [](const Insn& i) { return i.op == Op::B_cond; })) {
        if (const std::optional<std::uint64_t> bound = BoundBy(slice, *b, load, index)) {
            return bound;
        }
        before = *b;
    }
    return std::nullopt;
}

// The entries of a table bounded by its index's bits alone, with no CMP: k bits of another value,
// kept by an AND (or UBFM #0) or taken out by a shift or a UBFX (of a loaded byte, those of its 8
// bits left), so 2^k entries, at most kMaxMaskedEntries.
std::optional<std::uint64_t> MaskBound(const std::vector<Insn>& slice, std::size_t load, unsigned index) {
    if (index == 31) {
        return std::nullopt;  // XZR: no table index
    }
    const Root root = Trace(slice, load, index);
    std::uint64_t mask = root.mask;
    if (!root.masked_at) {
        if (!root.writer || slice[*root.writer].op != Op::UBFM) {
            return std::nullopt;
        }
        const Insn& field = slice[*root.writer];
        const unsigned low = (field.word >> 16) & 0x3F;
        const unsigned high = (field.word >> 10) & 0x3F;
        if (high < low) {
            return std::nullopt;  // moved up, not taken out
        }
        unsigned bits = high - low + 1;
        const std::optional<std::size_t> source = Writer(slice, *root.writer, field.Rn());
        if (source && slice[*source].op == Op::STRx_LDRx_imm_2 && (slice[*source].word >> 30) == 0 &&
            ((slice[*source].word >> 22) & 3) == 1 && low < 8) {
            bits = std::min(bits, 8 - low);
        }
        if (bits >= 64) {
            return std::nullopt;
        }
        mask &= (std::uint64_t{1} << bits) - 1;
    }
    if ((mask & (mask + 1)) != 0 || mask >= kMaxMaskedEntries) {
        return std::nullopt;
    }
    return mask + 1;
}

// The jump table behind the BR that ends `slice` (the code the descent went through to it), by
// Clang's patterns: a target computed as base + (entry << shift) from an entry loaded from
// table + index * size.
std::optional<JumpTable> MatchJumpTable(const Code& code, const std::vector<Insn>& slice) {
    const std::uint64_t at = slice.back().at;
    const std::size_t br = slice.size() - 1;
    const std::optional<std::size_t> add = Writer(slice, br, slice[br].Rn());
    if (!add || (slice[*add].word >> 31) == 0) {
        return std::nullopt;
    }
    const Insn& sum = slice[*add];
    unsigned shift = 0;
    unsigned extend = 3;  // UXTX: the value as it is
    if (sum.op == Op::ADD_shift && ((sum.word >> 22) & 3) == 0) {
        shift = (sum.word >> 10) & 0x3F;
    } else if (sum.op == Op::ADD_ext) {
        shift = (sum.word >> 10) & 7;
        extend = (sum.word >> 13) & 7;
    } else {
        return std::nullopt;
    }
    if (shift > 4) {
        return std::nullopt;
    }
    // Which operand is the loaded entry: Rm, or Rn when an unshifted ADD has it first.
    for (const bool entry_in_rm : {true, false}) {
        if (!entry_in_rm && (shift != 0 || sum.op != Op::ADD_shift)) {
            break;
        }
        const unsigned entry_reg = entry_in_rm ? sum.Rm() : sum.Rn();
        const unsigned base_reg = entry_in_rm ? sum.Rn() : sum.Rm();
        const std::optional<std::size_t> load = Writer(slice, *add, entry_reg);
        if (!load || (slice[*load].op != Op::LDRx_reg && slice[*load].op != Op::STRx_reg)) {
            continue;  // (LDRSW and LDRSB / LDRSH into X decode as STRx_reg, with opc 2)
        }
        const Insn& ldr = slice[*load];
        const unsigned size = ldr.word >> 30;
        const unsigned opc = (ldr.word >> 22) & 3;
        const bool scaled = ((ldr.word >> 12) & 1) != 0;
        if (opc == 0 || (size == 3 && opc != 1) || (size > 0 && !scaled)) {
            continue;
        }
        const std::optional<std::uint64_t> table = Constant(slice, *load, ldr.Rn());
        const std::optional<std::uint64_t> base = Constant(slice, *add, base_reg);
        std::optional<std::uint64_t> count = Bound(slice, *load, ldr.Rm());
        if (!count) {
            count = MaskBound(slice, *load, ldr.Rm());  // no CMP: a mask may bound it
        }
        if (!table || !base || !count || *count == 0 || *count > 0x10000) {
            continue;
        }
        JumpTable jt{.branch = at,
                     .table = *table,
                     .base = *base,
                     .entry_size = 1u << size,
                     .is_signed = opc != 1,
                     .shift = shift,
                     .count = *count,
                     .targets = {}};
        const std::size_t fde = code.FdeOf(at);
        bool valid = true;
        for (std::uint64_t i = 0; i < jt.count && valid; ++i) {
            const std::optional<std::uint64_t> raw = code.Read(jt.table + i * jt.entry_size, jt.entry_size);
            if (!raw) {
                valid = false;
                break;
            }
            std::uint64_t value = jt.is_signed ? SignExtend(*raw, 8 * jt.entry_size) : *raw;
            if (opc == 3) {
                value &= 0xFFFFFFFF;  // sign-extended to 32 bits only
            }
            value = sem_extend(value, extend, 0);  // the ADD's extend (UXTX for a shifted ADD)
            const std::uint64_t target = jt.base + (value << shift);
            valid = code.Contains(target) && (fde == code.FdeCount() || code.FdeOf(target) == fde);
            jt.targets.push_back(target);
        }
        if (!valid) {
            continue;
        }
        std::ranges::sort(jt.targets);
        const auto [first, last] = std::ranges::unique(jt.targets);
        jt.targets.erase(first, last);
        return jt;
    }
    return std::nullopt;
}

// The GOT slot a PLT stub ending at the BR at `at` jumps through: ADRP x16; LDR x17, [x16, #o];
// ADD x16, x16, #o; BR x17 (with any registers).
std::optional<std::uint64_t> MatchPlt(const Code& code, std::uint64_t at) {
    if (at < 12 || !code.Contains(at - 12)) {
        return std::nullopt;
    }
    const std::uint32_t br = code.Word(at);
    const std::uint32_t add = code.Word(at - 4);
    const std::uint32_t ldr = code.Word(at - 8);
    const std::uint32_t adrp = code.Word(at - 12);
    const unsigned target = (br >> 5) & 31;
    const unsigned page = adrp & 31;
    // The ADD and the LDR both take the slot's low 12 bits (the LDR's scaled by 8).
    const bool shape = a64::Decode(adrp) == Op::ADRP && page != 31 && target != 31 &&
                       (ldr & 0xFFC00000) == 0xF9400000 && (ldr & 31) == target && ((ldr >> 5) & 31) == page &&
                       (add & 0xFFC00000) == 0x91000000 && (add & 31) == page && ((add >> 5) & 31) == page &&
                       ((add >> 10) & 0xFFF) == ((ldr >> 10) & 0xFFF) * 8;
    if (!shape) {
        return std::nullopt;
    }
    const std::uint64_t imm21 = (((adrp >> 5) & 0x7FFFF) << 2) | ((adrp >> 29) & 3);
    const std::uint64_t slot =
        ((at - 12) & ~std::uint64_t{0xFFF}) + (SignExtend(imm21, 21) << 12) + std::uint64_t{(ldr >> 10) & 0xFFF} * 8;
    if (!code.Read(slot, 8)) {
        return std::nullopt;
    }
    return slot;
}

// Follows the code reachable from `entry` and cuts it into blocks. Entries it finds (calls, tail
// calls out of the FDE, ADR / ADRP + ADD constants in .text) go to `found`.
Function Build(const Code& code, std::uint64_t entry, const std::map<std::uint64_t, Entry>& entries,
               const std::set<std::uint64_t>& returns_twice, std::vector<Entry>& found) {
    const auto discover = [&](std::uint64_t address, EntrySource source, std::uint64_t from) {
        if (code.Contains(address) && !entries.contains(address) &&
            (source != EntrySource::kAddress || !code.IsInsideFde(address))) {
            found.push_back({.address = address, .source = source, .from = from});
        }
    };
    std::map<std::uint64_t, Instruction> seen;
    std::vector<JumpTable> tables;
    std::set<std::uint64_t> leaders{entry};
    // Where runs of code to follow start, and the branch each was found by: the entry and landing
    // pads by none (their own address).
    struct Run {
        std::uint64_t at = 0;
        std::uint64_t from = 0;
    };
    std::vector<Run> work{{.at = entry, .from = entry}};
    std::map<std::uint64_t, std::uint64_t> found_by;  // the runs followed: `from`, by `at`
    // The code the descent went through to reach the BR at `at`, at most kSliceLength
    // instructions of it: what bounds a jump table's index may lie anywhere in the function, as the
    // compiler moves a table's code away from its check.
    const auto path_to = [&](std::uint64_t at) {
        std::vector<Insn> path;
        bool taken = false;
        while (path.size() < kSliceLength) {
            const std::uint32_t word = code.Word(at);
            path.push_back({.at = at, .word = word, .op = a64::Decode(word), .taken = taken});
            const auto run = found_by.find(at);
            if (run == found_by.end()) {
                taken = false;
                at -= 4;
            } else if (run->second != at) {
                taken = run->second + 4 != at;
                at = run->second;
            } else {
                break;
            }
        }
        std::ranges::reverse(path);
        return path;
    };
    // Landing pads: only the unwinder goes there, so nothing else would lead the descent to them.
    std::set<std::uint64_t> resume_sites;
    for (const std::uint64_t pad : code.LandingPads(entry)) {
        if (code.Contains(pad)) {
            resume_sites.insert(pad);
            leaders.insert(pad);
            work.push_back({.at = pad, .from = pad});
        }
    }
    while (!work.empty() && seen.size() < kMaxInstructions) {
        std::uint64_t at = work.back().at;
        if (!seen.contains(at)) {
            found_by.emplace(at, work.back().from);
        }
        work.pop_back();
        // ADRP results along this run, for X0..X30, until something may write their register;
        // `tracked` has a bit for each page held.
        std::array<std::uint64_t, 31> pages{};
        std::uint32_t tracked = 0;
        while (!seen.contains(at)) {
            const std::uint32_t word = code.Word(at);
            const std::optional<Op> op = a64::Decode(word);
            Instruction instruction = Classify(op, word, at);
            if (op == Op::ADR) {
                discover(at + SignExtend((((word >> 5) & 0x7FFFF) << 2) | ((word >> 29) & 3), 21),
                         EntrySource::kAddress, at);
            } else if (op == Op::ADD_imm && (word >> 31) != 0 && ((word >> 22) & 1) == 0) {
                // ADD Xd, Xn, #:lo12:symbol (64-bit, no LSL #12) on a page: an address constant.
                const unsigned n = (word >> 5) & 31;  // 31 is SP
                if (n != 31 && (tracked & (1u << n)) != 0) {
                    discover(pages[n] + ((word >> 10) & 0xFFF), EntrySource::kAddress, at);
                }
            }
            const Insn insn{.at = at, .word = word, .op = op};
            for (std::uint32_t held = tracked; held != 0; held &= held - 1) {
                const auto r = static_cast<unsigned>(std::countr_zero(held));
                if (MayWrite(insn, r)) {
                    tracked &= ~(1u << r);  // a call, a load, a move, ...: the page is gone
                }
            }
            if (op == Op::ADRP && (word & 31) != 31) {
                const std::uint64_t page = (((word >> 5) & 0x7FFFF) << 2) | ((word >> 29) & 3);
                pages[word & 31] = (at & ~std::uint64_t{0xFFF}) + (SignExtend(page, 21) << 12);
                tracked |= 1u << (word & 31);
            }
            if (instruction.flow == Flow::kIndirect) {
                // A table the profile gives, a PLT stub, or a table the slice finds.
                std::optional<JumpTable> table = code.GivenTable(at);
                const std::optional<std::uint64_t> slot = table ? std::nullopt : MatchPlt(code, at);
                if (!table && !slot) {
                    table = MatchJumpTable(code, path_to(at));
                }
                if (slot) {
                    instruction = {.flow = Flow::kImport, .target = *slot};
                } else if (table) {
                    instruction = {.flow = Flow::kJumpTable, .target = table->table};
                    for (const std::uint64_t target : table->targets) {
                        leaders.insert(target);
                        work.push_back({.at = target, .from = at});
                    }
                    tables.push_back(std::move(*table));
                }
            }
            if (instruction.flow == Flow::kBranch && code.IsTailCall(entry, at, instruction.target, entries)) {
                instruction.flow = Flow::kTailCall;
                discover(instruction.target, EntrySource::kCall, at);
            }
            seen.emplace(at, instruction);
            if (instruction.flow == Flow::kCall) {
                discover(instruction.target, EntrySource::kCall, at);
                if (returns_twice.contains(instruction.target) && code.Contains(at + 4)) {
                    resume_sites.insert(at + 4);  // where longjmp comes back
                    leaders.insert(at + 4);
                }
            }
            if ((instruction.flow == Flow::kBranch || instruction.flow == Flow::kConditional) &&
                code.Contains(instruction.target)) {
                leaders.insert(instruction.target);
                work.push_back({.at = instruction.target, .from = at});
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
                work.push_back({.at = at, .from = at - 4});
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
            case Flow::kJumpTable:
                close(BlockExit::kJumpTable);
                break;
            case Flow::kImport:
                close(BlockExit::kImport);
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
    std::ranges::sort(tables, {}, &JumpTable::branch);
    function.jump_tables = std::move(tables);
    function.resume_sites.assign(resume_sites.begin(), resume_sites.end());
    return function;
}

// The addresses of functions that return twice: kReturnsTwice's names, defined in the module or
// reached through a PLT stub whose slot a JUMP_SLOT relocation of one of them fills.
std::set<std::uint64_t> ReturnsTwice(const Code& code) {
    const Module& module = code.module();
    const auto named = [](const Symbol& symbol) {
        return std::ranges::find(kReturnsTwice, std::string_view(symbol.name)) != kReturnsTwice.end();
    };
    std::set<std::uint64_t> found;
    std::set<std::uint64_t> slots;
    for (const Symbol& symbol : module.symbols) {
        if (symbol.defined && named(symbol)) {
            found.insert(symbol.value);
        }
    }
    for (const Relocation& relocation : module.relocations) {
        if (relocation.type == kRelocJumpSlot && relocation.symbol < module.symbols.size() &&
            named(module.symbols[relocation.symbol])) {
            slots.insert(relocation.offset);
        }
    }
    if (slots.empty()) {
        return found;
    }
    // PLT stubs: ADRP, LDR, ADD, BR, the BR's slot among those.
    for (std::uint64_t at = module.text.begin; at + 16 <= module.text.end; at += 4) {
        if (a64::Decode(code.Word(at + 12)) == Op::BR) {
            if (const std::optional<std::uint64_t> slot = MatchPlt(code, at + 12); slot && slots.contains(*slot)) {
                found.insert(at);
            }
        }
    }
    return found;
}

}  // namespace

Analysis Analyze(const Module& module, const std::vector<Entry>& seeds, const AnalysisOptions& options) {
    const Code code(module, options);
    const std::set<std::uint64_t> returns_twice = ReturnsTwice(code);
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
        Build(code, address, entries, returns_twice, found);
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
        found.clear();  // every entry is known by now
        analysis.functions.push_back(Build(code, entry.address, accepted, returns_twice, found));
    }
    return analysis;
}

}  // namespace biwa::lift
