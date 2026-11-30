// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <type_traits>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/decoder.h"

// Lowering: each instruction form's operand fields read once, reserved values rejected, and its
// semantics named as one call (docs/design/04-cpu-recompiler.md, "Lowering"). A backend decides
// what a call means: the interpreter makes it; the C emitter writes it as C.
//
// A backend provides
//     template <class Fn, class... Args> void Call(Semantic<Fn> semantic, Args... args);
// where `semantic.fn` takes a BiwaCpu* first and then `args` (decode-time constants: register
// numbers, immediates, flags).

namespace biwa::a64 {

// A semantic function of a64_sem.h and its name.
template <class Fn>
struct Semantic {
    Fn fn;
    std::string_view name;
};

#define BIWA_SEM(f) (::biwa::a64::Semantic<decltype(&(f))>{&(f), #f})

enum class Lowered : std::uint8_t {
    kDone,       // the backend got the instruction's calls
    kUndefined,  // reserved field values: an undefined instruction
    kOther,      // a form this layer does not lower (yet): control flow, system, the groups to come
};

// A backend that writes each call as a C statement, `name(c, args...);`, the way lifted code
// calls the semantics.
struct CallWriter {
    std::string text;

    template <class Fn, class... Args>
    void Call(Semantic<Fn> semantic, Args... args) {
        text += semantic.name;
        text += "(c";
        ((text += ", ", text += Literal(args)), ...);
        text += ");\n";
    }

    template <class T>
    static std::string Literal(T value) {
        if constexpr (std::is_same_v<T, bool>) {
            return value ? "true" : "false";
        } else if (static_cast<std::uint64_t>(value) <= 0xFFFF) {
            return std::to_string(static_cast<std::uint64_t>(value));
        } else {
            return std::format("{:#x}ull", static_cast<std::uint64_t>(value));
        }
    }
};

namespace lowering_detail {

// The decoded fields of `word`, read with the positions of `form` (alias forms such as ASR or
// SXTB share them with their general form).
struct Fields {
    Op form;
    std::uint32_t word;
    [[nodiscard]] std::uint32_t operator()(char letter) const { return Field(form, word, letter); }
};

inline std::uint64_t SignExtend(std::uint64_t value, unsigned bits) {
    const std::uint64_t sign = std::uint64_t{1} << (bits - 1);
    return (value ^ sign) - sign;
}

template <class B>
Lowered PcRelative(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    const Fields f{op, word};
    const std::uint32_t raw = f('i');  // immlo (2 bits) then immhi (19 bits)
    const std::uint64_t imm = SignExtend(((raw & 0x7FFFF) << 2) | (raw >> 19), 21);
    const std::uint64_t value = op == Op::ADR ? pc + imm : (pc & ~std::uint64_t{0xFFF}) + (imm << 12);
    b.Call(BIWA_SEM(sem_set_x), f('d'), value);
    return Lowered::kDone;
}

template <class B>
Lowered AddSubImmediate(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const std::uint32_t shift = f('s');
    if (shift > 1) {
        return Lowered::kUndefined;
    }
    const bool sub = op == Op::SUB_imm || op == Op::SUBS_imm;
    const bool setflags = op == Op::ADDS_imm || op == Op::SUBS_imm;
    b.Call(BIWA_SEM(sem_addsub_imm), f('z') != 0, sub, setflags, f('d'), f('n'), std::uint64_t{f('i')} << (12 * shift));
    return Lowered::kDone;
}

template <class B>
Lowered LogicalImmediate(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    if (!sf && f('N') != 0) {
        return Lowered::kUndefined;
    }
    std::uint64_t wmask = 0;
    std::uint64_t tmask = 0;
    if (!sem_decode_bit_masks(f('N'), f('s'), f('r'), true, sf ? 64 : 32, &wmask, &tmask)) {
        return Lowered::kUndefined;
    }
    const unsigned opc = op == Op::AND_imm ? 0 : op == Op::ORR_imm ? 1 : op == Op::EOR_imm ? 2 : 3;
    b.Call(BIWA_SEM(sem_logical_imm), sf, opc, f('d'), f('n'), wmask);
    return Lowered::kDone;
}

template <class B>
Lowered MoveWide(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const std::uint32_t hw = f('s');
    if (!sf && hw > 1) {
        return Lowered::kUndefined;
    }
    const unsigned opc = op == Op::MOVN ? 0 : op == Op::MOVZ ? 2 : 3;
    b.Call(BIWA_SEM(sem_move_wide), sf, opc, f('d'), hw * 16, f('i'));
    return Lowered::kDone;
}

template <class B>
Lowered Bitfield(B& b, Op op, std::uint32_t word) {
    // The alias forms (ASR, SXTB, ...) are SBFM encodings: read them as SBFM.
    const Op form = op == Op::BFM ? Op::BFM : op == Op::UBFM ? Op::UBFM : Op::SBFM;
    const Fields f{form, word};
    const bool sf = f('z') != 0;
    const std::uint32_t n = f('N');
    const std::uint32_t immr = f('r');
    const std::uint32_t imms = f('s');
    if (n != static_cast<std::uint32_t>(sf) || (!sf && (immr > 31 || imms > 31))) {
        return Lowered::kUndefined;
    }
    std::uint64_t wmask = 0;
    std::uint64_t tmask = 0;
    if (!sem_decode_bit_masks(n, imms, immr, false, sf ? 64 : 32, &wmask, &tmask)) {
        return Lowered::kUndefined;
    }
    const unsigned opc = form == Op::SBFM ? 0 : form == Op::BFM ? 1 : 2;
    b.Call(BIWA_SEM(sem_bitfield), sf, opc, f('d'), f('n'), immr, imms, wmask, tmask);
    return Lowered::kDone;
}

template <class B>
Lowered Extract(B& b, std::uint32_t word) {
    const Fields f{Op::EXTR, word};
    const bool sf = f('z') != 0;
    const std::uint32_t lsb = f('s');
    if (f('N') != static_cast<std::uint32_t>(sf) || (!sf && lsb > 31)) {
        return Lowered::kUndefined;
    }
    b.Call(BIWA_SEM(sem_extr), sf, f('d'), f('n'), f('m'), lsb);
    return Lowered::kDone;
}

template <class B>
Lowered LogicalShifted(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const std::uint32_t amount = f('i');
    if (!sf && amount > 31) {
        return Lowered::kUndefined;
    }
    unsigned opc = 0;
    bool invert = false;
    switch (op) {
        case Op::BIC_shift:
            invert = true;
            break;
        case Op::ORR_shift:
            opc = 1;
            break;
        case Op::ORN_shift:
            opc = 1;
            invert = true;
            break;
        case Op::EOR_shift:
            opc = 2;
            break;
        case Op::EON:
            opc = 2;
            invert = true;
            break;
        case Op::ANDS_shift:
            opc = 3;
            break;
        case Op::BICS:
            opc = 3;
            invert = true;
            break;
        default:
            break;
    }
    b.Call(BIWA_SEM(sem_logical_shift), sf, opc, invert, f('d'), f('n'), f('m'), f('s'), amount);
    return Lowered::kDone;
}

template <class B>
Lowered AddSubShifted(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const std::uint32_t type = f('s');
    const std::uint32_t amount = f('i');
    if (type == 3 || (!sf && amount > 31)) {
        return Lowered::kUndefined;
    }
    const bool sub = op == Op::SUB_shift || op == Op::SUBS_shift;
    const bool setflags = op == Op::ADDS_shift || op == Op::SUBS_shift;
    b.Call(BIWA_SEM(sem_addsub_shift), sf, sub, setflags, f('d'), f('n'), f('m'), type, amount);
    return Lowered::kDone;
}

template <class B>
Lowered AddSubExtended(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const std::uint32_t shift = f('i');
    if (shift > 4) {
        return Lowered::kUndefined;
    }
    const bool sub = op == Op::SUB_ext || op == Op::SUBS_ext;
    const bool setflags = op == Op::ADDS_ext || op == Op::SUBS_ext;
    b.Call(BIWA_SEM(sem_addsub_ext), f('z') != 0, sub, setflags, f('d'), f('n'), f('m'), f('x'), shift);
    return Lowered::kDone;
}

template <class B>
Lowered OneSource(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const std::uint32_t d = f('d');
    const std::uint32_t n = f('n');
    switch (op) {
        case Op::RBIT_int:
            b.Call(BIWA_SEM(sem_rbit), sf, d, n);
            break;
        case Op::REV16_int:
            b.Call(BIWA_SEM(sem_rev), sf, 2, d, n);
            break;
        case Op::REV32_int:
            b.Call(BIWA_SEM(sem_rev), true, 4, d, n);
            break;
        case Op::REV:
            // opc 10 is REV (32-bit) and opc 11 is REV (64-bit); 64-bit opc 10 is REV32, decoded on
            // its own, and 32-bit opc 11 is unallocated.
            if (f('o') != static_cast<std::uint32_t>(sf)) {
                return Lowered::kUndefined;
            }
            b.Call(BIWA_SEM(sem_rev), sf, sf ? 8 : 4, d, n);
            break;
        case Op::CLZ_int:
            b.Call(BIWA_SEM(sem_clz), sf, false, d, n);
            break;
        default:
            b.Call(BIWA_SEM(sem_clz), sf, true, d, n);
            break;
    }
    return Lowered::kDone;
}

template <class B>
Lowered TwoSource(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const std::uint32_t d = f('d');
    const std::uint32_t n = f('n');
    const std::uint32_t m = f('m');
    switch (op) {
        case Op::UDIV:
        case Op::SDIV:
            b.Call(BIWA_SEM(sem_div), sf, op == Op::SDIV, d, n, m);
            break;
        case Op::LSLV:
            b.Call(BIWA_SEM(sem_shiftv), sf, 0, d, n, m);
            break;
        case Op::LSRV:
            b.Call(BIWA_SEM(sem_shiftv), sf, 1, d, n, m);
            break;
        case Op::ASRV:
            b.Call(BIWA_SEM(sem_shiftv), sf, 2, d, n, m);
            break;
        default:
            b.Call(BIWA_SEM(sem_shiftv), sf, 3, d, n, m);
            break;
    }
    return Lowered::kDone;
}

template <class B>
Lowered Crc32(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    // The pattern names sf and sz both 'z': the field reads sf:sz.
    const std::uint32_t sf_sz = f('z');
    const std::uint32_t sz = sf_sz & 3;
    if ((sf_sz >> 2) != static_cast<std::uint32_t>(sz == 3)) {
        return Lowered::kUndefined;  // CRC32X needs a 64-bit Rm; the others a 32-bit one
    }
    b.Call(BIWA_SEM(sem_crc32), op == Op::CRC32C, 1u << sz, f('d'), f('n'), f('m'));
    return Lowered::kDone;
}

template <class B>
Lowered WithCarry(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sub = op == Op::SBC || op == Op::SBCS;
    const bool setflags = op == Op::ADCS || op == Op::SBCS;
    b.Call(BIWA_SEM(sem_adc), f('z') != 0, sub, setflags, f('d'), f('n'), f('m'));
    return Lowered::kDone;
}

template <class B>
Lowered ConditionalCompare(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const bool sub = op == Op::CCMP_reg || op == Op::CCMP_imm;
    if (op == Op::CCMN_imm || op == Op::CCMP_imm) {
        b.Call(BIWA_SEM(sem_ccmp), sf, sub, f('n'), std::uint64_t{f('i')}, f('c'), f('f'));
    } else {
        b.Call(BIWA_SEM(sem_ccmp_reg), sf, sub, f('n'), f('m'), f('c'), f('f'));
    }
    return Lowered::kDone;
}

template <class B>
Lowered ConditionalSelect(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const unsigned kind = op == Op::CSEL ? 0 : op == Op::CSINC ? 1 : op == Op::CSINV ? 2 : 3;
    b.Call(BIWA_SEM(sem_csel), f('z') != 0, kind, f('d'), f('n'), f('m'), f('c'));
    return Lowered::kDone;
}

template <class B>
Lowered ThreeSource(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const std::uint32_t d = f('d');
    const std::uint32_t n = f('n');
    const std::uint32_t m = f('m');
    switch (op) {
        case Op::MADD:
        case Op::MSUB:
            b.Call(BIWA_SEM(sem_madd), f('z') != 0, op == Op::MSUB, d, n, m, f('a'));
            break;
        case Op::SMADDL:
        case Op::SMSUBL:
            b.Call(BIWA_SEM(sem_maddl), true, op == Op::SMSUBL, d, n, m, f('a'));
            break;
        case Op::UMADDL:
        case Op::UMSUBL:
            b.Call(BIWA_SEM(sem_maddl), false, op == Op::UMSUBL, d, n, m, f('a'));
            break;
        default:
            b.Call(BIWA_SEM(sem_mulh), op == Op::SMULH, d, n, m);
            break;
    }
    return Lowered::kDone;
}

}  // namespace lowering_detail

// Lowers `word`, of form `op`, at guest address `pc`.
template <class B>
Lowered Lower(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    using namespace lowering_detail;
    switch (op) {
        case Op::ADR:
        case Op::ADRP:
            return PcRelative(b, op, word, pc);
        case Op::ADD_imm:
        case Op::ADDS_imm:
        case Op::SUB_imm:
        case Op::SUBS_imm:
            return AddSubImmediate(b, op, word);
        case Op::AND_imm:
        case Op::ORR_imm:
        case Op::EOR_imm:
        case Op::ANDS_imm:
            return LogicalImmediate(b, op, word);
        case Op::MOVN:
        case Op::MOVZ:
        case Op::MOVK:
            return MoveWide(b, op, word);
        case Op::SBFM:
        case Op::BFM:
        case Op::UBFM:
        case Op::ASR_1:
        case Op::ASR_2:
        case Op::SXTB_1:
        case Op::SXTB_2:
        case Op::SXTH_1:
        case Op::SXTH_2:
        case Op::SXTW:
            return Bitfield(b, op, word);
        case Op::EXTR:
            return Extract(b, word);
        case Op::AND_shift:
        case Op::BIC_shift:
        case Op::ORR_shift:
        case Op::ORN_shift:
        case Op::EOR_shift:
        case Op::EON:
        case Op::ANDS_shift:
        case Op::BICS:
            return LogicalShifted(b, op, word);
        case Op::ADD_shift:
        case Op::ADDS_shift:
        case Op::SUB_shift:
        case Op::SUBS_shift:
            return AddSubShifted(b, op, word);
        case Op::ADD_ext:
        case Op::ADDS_ext:
        case Op::SUB_ext:
        case Op::SUBS_ext:
            return AddSubExtended(b, op, word);
        case Op::RBIT_int:
        case Op::REV16_int:
        case Op::REV:
        case Op::REV32_int:
        case Op::CLZ_int:
        case Op::CLS_int:
            return OneSource(b, op, word);
        case Op::UDIV:
        case Op::SDIV:
        case Op::LSLV:
        case Op::LSRV:
        case Op::ASRV:
        case Op::RORV:
            return TwoSource(b, op, word);
        case Op::CRC32:
        case Op::CRC32C:
            return Crc32(b, op, word);
        case Op::ADC:
        case Op::ADCS:
        case Op::SBC:
        case Op::SBCS:
            return WithCarry(b, op, word);
        case Op::CCMN_reg:
        case Op::CCMP_reg:
        case Op::CCMN_imm:
        case Op::CCMP_imm:
            return ConditionalCompare(b, op, word);
        case Op::CSEL:
        case Op::CSINC:
        case Op::CSINV:
        case Op::CSNEG:
            return ConditionalSelect(b, op, word);
        case Op::MADD:
        case Op::MSUB:
        case Op::SMADDL:
        case Op::SMSUBL:
        case Op::SMULH:
        case Op::UMADDL:
        case Op::UMSUBL:
        case Op::UMULH:
            return ThreeSource(b, op, word);
        default:
            return Lowered::kOther;
    }
}

}  // namespace biwa::a64
