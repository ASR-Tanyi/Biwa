// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/decoder.h"

// Lowering: each instruction form's operand fields read once, reserved values rejected, and its
// semantics described as typed operations (docs/design/04-cpu-recompiler.md, "Lowering"):
// register reads, calls of value-level cores from a64_sem.h, register writes, branches. A backend
// decides what they mean: CpuBackend carries them out on a BiwaCpu (the interpreter); CallWriter
// writes them as C, the way lifted code does them.
//
// A backend provides value types and
//     Value Const(std::uint64_t value);
//     Value ReadX(unsigned n);      // XZR for 31
//     Value ReadXsp(unsigned n);    // SP for 31
//     Value ReadFlags();            // NZCV in bits 31..28
//     Vector ReadV(unsigned n);     // all 16 bytes of Vn
//     Call(core, args...)           // a value, and no other effect
//     Access(core, args...)         // a value from an access to guest memory or the exclusive
//                                   // monitor: made once, in order, even when the value goes unused
//     void Do(core, args...)        // an effect alone (a store)
//     void TrapIf(Value condition, Trap trap);  // a guest exception: nothing after it happens
//     void WriteX(unsigned d, Value value);    // discarded for 31
//     void WriteXsp(unsigned d, Value value);  // SP for 31
//     void WriteFlags(Value value);
//     void WriteV(unsigned d, Vector value);
//     void Jump(std::uint64_t target);                    // B
//     void JumpIf(Value condition, std::uint64_t target); // B.cond, CBZ, CBNZ, TBZ, TBNZ
//     void JumpIndirect(Value target);                    // BR
//     void CallDirect(std::uint64_t target, std::uint64_t next);  // BL (after X30 is written)
//     void CallIndirect(Value target, std::uint64_t next);        // BLR (likewise)
//     void Return(Value target);                          // RET
//     void Commit();                // the end of the instruction
// A call's arguments are values, decode-time constants (register-independent: immediates, field
// values), or kState, the CPU state for cores that keep state beside the registers (the
// exclusive monitor). Every read comes before the instruction's first write, so a destination
// that is also a source is read before it changes in every backend. A branch is an instruction's
// last operation.

namespace biwa::a64 {

// A semantic function of a64_sem.h and its name.
template <class Fn>
struct Semantic {
    Fn fn;
    std::string_view name;
};

#define BIWA_SEM(f) (::biwa::a64::Semantic<decltype(&(f))>{&(f), #f})

// The CPU state as a call argument.
struct State {};
inline constexpr State kState{};

// A guest exception an instruction raises from its operands.
enum class Trap : std::uint8_t {
    kAlignment,  // an exclusive or ordered access that is not naturally aligned
};

enum class Lowered : std::uint8_t {
    kDone,       // the backend got the instruction's operations
    kUndefined,  // reserved field values: an undefined instruction (nothing given to the backend)
    kOther,      // a form this layer does not lower (yet): system, structures, SIMD&FP data processing
};

// A backend that carries the operations out on a BiwaCpu.
struct CpuBackend {
    struct Value {
        std::uint64_t bits;
    };
    struct Vector {
        SemVec bits;
    };

    BiwaCpu* cpu;
    bool branched = false;  // a branch set pc
    bool trapped = false;   // TrapIf raised `trap`; nothing after it happened
    Trap trap = Trap::kAlignment;

    static Value Const(std::uint64_t value) { return Value{value}; }
    [[nodiscard]] Value ReadX(unsigned n) const { return Value{sem_x(cpu, n)}; }
    [[nodiscard]] Value ReadXsp(unsigned n) const { return Value{sem_xsp(cpu, n)}; }
    [[nodiscard]] Value ReadFlags() const { return Value{cpu->nzcv}; }
    [[nodiscard]] Vector ReadV(unsigned n) const { return Vector{sem_v(cpu, n)}; }

    template <class R, class... Params, class... Args>
    auto Call(Semantic<R (*)(Params...)> semantic, Args... args) {
        if constexpr (std::is_same_v<R, SemVec>) {
            return Vector{semantic.fn(static_cast<Params>(Unwrap(args))...)};
        } else {
            return Value{static_cast<std::uint64_t>(semantic.fn(static_cast<Params>(Unwrap(args))...))};
        }
    }

    template <class R, class... Params, class... Args>
    auto Access(Semantic<R (*)(Params...)> semantic, Args... args) {
        using Result = decltype(Call(semantic, args...));
        if (trapped) {
            return Result{};
        }
        return Call(semantic, args...);
    }

    template <class... Params, class... Args>
    void Do(Semantic<void (*)(Params...)> semantic, Args... args) {
        if (!trapped) {
            semantic.fn(static_cast<Params>(Unwrap(args))...);
        }
    }

    void TrapIf(Value condition, Trap raised) {
        if (!trapped && condition.bits != 0) {
            trapped = true;
            trap = raised;
        }
    }

    void WriteX(unsigned d, Value value) const {
        if (!trapped) {
            sem_set_x(cpu, d, value.bits);
        }
    }
    void WriteXsp(unsigned d, Value value) const {
        if (!trapped) {
            sem_set_xsp(cpu, d, value.bits);
        }
    }
    void WriteFlags(Value value) const {
        if (!trapped) {
            cpu->nzcv = static_cast<std::uint32_t>(value.bits);
        }
    }
    void WriteV(unsigned d, Vector value) const {
        if (!trapped) {
            sem_set_v(cpu, d, value.bits);
        }
    }

    void Jump(std::uint64_t target) {
        cpu->pc = target;
        branched = true;
    }
    void JumpIf(Value condition, std::uint64_t target) {
        if (condition.bits != 0) {
            Jump(target);
        }
    }
    void JumpIndirect(Value target) { Jump(target.bits); }
    void CallDirect(std::uint64_t target, std::uint64_t /*next*/) { Jump(target); }
    void CallIndirect(Value target, std::uint64_t /*next*/) { Jump(target.bits); }
    void Return(Value target) { Jump(target.bits); }
    void Commit() const {}

   private:
    static std::uint64_t Unwrap(Value value) { return value.bits; }
    static SemVec Unwrap(const Vector& value) { return value.bits; }
    [[nodiscard]] BiwaCpu* Unwrap(State /*state*/) const { return cpu; }
    template <class T>
    static T Unwrap(T constant) {
        return constant;
    }
};

// A backend that writes each instruction as phase 1's C, one instruction at a time: registers are
// `c->x[n]`, `c->sp`, `c->nzcv` and `sem_v(c, n)`; a write is an assignment (`sem_set_v` for a
// vector register): `c->x[0] = sem_addsub(true, false, c->x[1], 16);`. Accesses and stores are
// statements in order, an access's value a temporary `tN`. When a later write's value reads a
// register an earlier write of the same instruction changes, the values go to temporaries
// first. Branches and traps are written as macros (BIWA_JUMP, BIWA_CALL, BIWA_RETURN,
// BIWA_ALIGNMENT_FAULT, ...) that the emitter, or a test, defines.
struct CallWriter {
    struct Value {
        std::string text;
        std::string_view type;    // its C type
        std::bitset<65> reads{};  // the registers it reads (see Register)
        bool access = false;      // it holds what an access gave
    };
    using Vector = Value;

    std::string text;

    static Value Const(std::uint64_t value) { return Value{Literal(value), "uint64_t"}; }
    Value ReadX(unsigned n) {
        if (n == 31) {
            return Value{"0", "uint64_t"};
        }
        return Read(std::format("c->x[{}]", n), "uint64_t", n);
    }
    Value ReadXsp(unsigned n) { return n == 31 ? Read("c->sp", "uint64_t", kSp) : ReadX(n); }
    Value ReadFlags() { return Read("c->nzcv", "uint32_t", kFlags); }
    Value ReadV(unsigned n) { return Read(std::format("sem_v(c, {})", n), "SemVec", kV0 + n); }

    template <class R, class... Params, class... Args>
    Value Call(Semantic<R (*)(Params...)> semantic, const Args&... args) {
        static_assert(sizeof...(Params) == sizeof...(Args));
        Value call{std::string(semantic.name) + "(", CType<R>()};
        std::string_view separator;
        ((call.text += separator, call.text += Argument(args, call), separator = ", "), ...);
        call.text += ')';
        return call;
    }

    template <class R, class... Params, class... Args>
    Value Access(Semantic<R (*)(Params...)> semantic, const Args&... args) {
        const Value call = Call(semantic, args...);
        Value temporary{std::format("t{}", temporaries_++), call.type, {}, true};
        text += std::format("const {} {} = {};\n", call.type, temporary.text, call.text);
        return temporary;
    }

    template <class... Params, class... Args>
    void Do(Semantic<void (*)(Params...)> semantic, const Args&... args) {
        static_assert(sizeof...(Params) == sizeof...(Args));
        Value call{};
        text += semantic.name;
        text += '(';
        std::string_view separator;
        ((text += separator, text += Argument(args, call), separator = ", "), ...);
        text += ");\n";
    }

    void TrapIf(const Value& condition, Trap trap) {
        text += std::format("if ({}) {};\n", condition.text, trap == Trap::kAlignment ? "BIWA_ALIGNMENT_FAULT()" : "");
    }

    void WriteX(unsigned d, Value value) {
        if (d != 31) {
            Write(std::format("c->x[{}] = ", d), ";", d, std::move(value));
        } else if (value.access) {
            Write("(void)", ";", kNone, std::move(value));  // an access's value, unused
        }
    }
    void WriteXsp(unsigned d, Value value) {
        if (d == 31) {
            Write("c->sp = ", ";", kSp, std::move(value));
        } else {
            WriteX(d, std::move(value));
        }
    }
    void WriteFlags(Value value) { Write("c->nzcv = ", ";", kFlags, std::move(value)); }
    void WriteV(unsigned d, Value value) {
        Write(std::format("sem_set_v(c, {}, ", d), ");", kV0 + d, std::move(value));
    }

    void Jump(std::uint64_t target) { Branch("BIWA_JUMP(", ");", Value{Hex(target), "uint64_t"}); }
    void JumpIf(Value condition, std::uint64_t target) {
        Branch("if (", std::format(") BIWA_JUMP({});", Hex(target)), std::move(condition));
    }
    void JumpIndirect(Value target) { Branch("BIWA_JUMP_INDIRECT(", ");", std::move(target)); }
    void CallDirect(std::uint64_t target, std::uint64_t next) {
        Branch("BIWA_CALL(", std::format(", {});", Hex(next)), Value{Hex(target), "uint64_t"});
    }
    void CallIndirect(Value target, std::uint64_t next) {
        Branch("BIWA_CALL_INDIRECT(", std::format(", {});", Hex(next)), std::move(target));
    }
    void Return(Value target) { Branch("BIWA_RETURN(", ");", std::move(target)); }

    void Commit() {
        // Temporaries first when a value reads a register an earlier write changes.
        bool overlap = false;
        std::bitset<65> written;
        for (const Pending& write : pending_) {
            overlap = overlap || (write.value.reads & written).any();
            if (write.reg != kNone) {
                written.set(write.reg);
            }
        }
        if (overlap) {
            for (Pending& write : pending_) {
                if (write.value.reads.any()) {
                    const std::string name = std::format("t{}", temporaries_++);
                    text += std::format("const {} {} = {};\n", write.value.type, name, write.value.text);
                    write.value.text = name;
                }
            }
        }
        for (const Pending& write : pending_) {
            text += write.before + write.value.text + write.after + '\n';
        }
        pending_.clear();
        written_.reset();
    }

    // A constant as C: true / false, small values in decimal, others in hex; negative offsets
    // with a minus sign.
    template <class T>
    static std::string Literal(T value) {
        if constexpr (std::is_same_v<T, bool>) {
            return value ? "true" : "false";
        } else if (std::is_signed_v<T> && value < 0) {
            return "-" + Literal(std::uint64_t{0} - static_cast<std::uint64_t>(value));
        } else if (static_cast<std::uint64_t>(value) <= 0xFFFF) {
            return std::to_string(static_cast<std::uint64_t>(value));
        } else {
            return Hex(static_cast<std::uint64_t>(value));
        }
    }
    static std::string Hex(std::uint64_t value) { return std::format("{:#x}ull", value); }

   private:
    // Register: Xn is n, then SP, NZCV and V0..V31; kNone for no register.
    static constexpr unsigned kSp = 31;
    static constexpr unsigned kFlags = 32;
    static constexpr unsigned kV0 = 33;
    static constexpr unsigned kNone = 65;

    struct Pending {
        std::string before;  // the C around the value
        std::string after;
        unsigned reg;  // the register written, or kNone
        Value value;
    };

    std::vector<Pending> pending_;
    std::bitset<65> written_;
    unsigned temporaries_ = 0;  // unique in the whole text

    Value Read(std::string expression, std::string_view type, unsigned reg) {
        if (written_.test(reg)) {
            throw std::logic_error("lowering reads a register after writing it: " + expression);
        }
        Value read{std::move(expression), type};
        read.reads.set(reg);
        return read;
    }
    void Write(std::string before, std::string after, unsigned reg, Value value) {
        if (reg != kNone) {
            written_.set(reg);
        }
        pending_.push_back(Pending{std::move(before), std::move(after), reg, std::move(value)});
    }
    void Branch(std::string before, std::string after, Value value) {
        Write(std::move(before), std::move(after), kNone, std::move(value));
    }

    static std::string Argument(const Value& value, Value& call) {
        call.reads |= value.reads;
        call.access = call.access || value.access;
        return value.text;
    }
    static std::string Argument(State /*state*/, Value& /*call*/) { return "c"; }
    template <class T>
    static std::string Argument(const T& constant, Value& /*call*/) {
        return Literal(constant);
    }

    template <class T>
    static constexpr std::string_view CType() {
        if constexpr (std::is_same_v<T, bool>) {
            return "bool";
        } else if constexpr (std::is_same_v<T, std::uint32_t>) {
            return "uint32_t";
        } else if constexpr (std::is_same_v<T, SemVec>) {
            return "SemVec";
        } else {
            static_assert(std::is_same_v<T, std::uint64_t>);
            return "uint64_t";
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

// ADR, ADRP: a constant, from the instruction's address.
template <class B>
Lowered PcRelative(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    const Fields f{op, word};
    const std::uint32_t raw = f('i');  // immlo (2 bits) then immhi (19 bits)
    const std::uint64_t imm = SignExtend(((raw & 0x7FFFF) << 2) | (raw >> 19), 21);
    const std::uint64_t value = op == Op::ADR ? pc + imm : (pc & ~std::uint64_t{0xFFF}) + (imm << 12);
    b.WriteX(f('d'), b.Const(value));
    return Lowered::kDone;
}

// ADD, ADDS, SUB, SUBS (immediate). Rn is SP for 31; Rd too unless flags are set.
template <class B>
Lowered AddSubImmediate(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const std::uint32_t shift = f('s');
    if (shift > 1) {
        return Lowered::kUndefined;
    }
    const bool sf = f('z') != 0;
    const bool sub = op == Op::SUB_imm || op == Op::SUBS_imm;
    const std::uint64_t imm = std::uint64_t{f('i')} << (12 * shift);
    const auto a = b.ReadXsp(f('n'));
    const auto result = b.Call(BIWA_SEM(sem_addsub), sf, sub, a, imm);
    if (op == Op::ADDS_imm || op == Op::SUBS_imm) {
        b.WriteX(f('d'), result);
        b.WriteFlags(b.Call(BIWA_SEM(sem_addsub_flags), sf, sub, a, imm));
    } else {
        b.WriteXsp(f('d'), result);
    }
    return Lowered::kDone;
}

// AND, ORR, EOR, ANDS (immediate). Rd is SP for 31 except for ANDS.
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
    const auto result = b.Call(BIWA_SEM(sem_logical), sf, opc, false, b.ReadX(f('n')), wmask);
    if (opc == 3) {
        b.WriteX(f('d'), result);
        b.WriteFlags(b.Call(BIWA_SEM(sem_nz), sf, result));
    } else {
        b.WriteXsp(f('d'), result);
    }
    return Lowered::kDone;
}

// MOVN, MOVZ (constants) and MOVK.
template <class B>
Lowered MoveWide(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const std::uint32_t hw = f('s');
    if (!sf && hw > 1) {
        return Lowered::kUndefined;
    }
    const unsigned shift = hw * 16;
    const std::uint64_t imm = std::uint64_t{f('i')} << shift;
    switch (op) {
        case Op::MOVN:
            b.WriteX(f('d'), b.Const(sem_width(sf, ~imm)));
            break;
        case Op::MOVZ:
            b.WriteX(f('d'), b.Const(imm));
            break;
        default:
            b.WriteX(f('d'), b.Call(BIWA_SEM(sem_movk), sf, b.ReadX(f('d')), shift, std::uint64_t{f('i')}));
            break;
    }
    return Lowered::kDone;
}

// SBFM, BFM, UBFM and the aliases decoded on their own (ASR, SXTB, ...).
template <class B>
Lowered Bitfield(B& b, Op op, std::uint32_t word) {
    // The alias forms are SBFM encodings: read them as SBFM.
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
    const std::uint32_t d = f('d');
    switch (form) {
        case Op::SBFM:
            b.WriteX(d, b.Call(BIWA_SEM(sem_sbfm), sf, b.ReadX(f('n')), immr, imms, wmask, tmask));
            break;
        case Op::BFM: {
            const auto dst = b.ReadX(d);
            b.WriteX(d, b.Call(BIWA_SEM(sem_bfm), sf, dst, b.ReadX(f('n')), immr, wmask, tmask));
            break;
        }
        default:
            b.WriteX(d, b.Call(BIWA_SEM(sem_ubfm), sf, b.ReadX(f('n')), immr, wmask, tmask));
            break;
    }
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
    b.WriteX(f('d'), b.Call(BIWA_SEM(sem_extr), sf, b.ReadX(f('n')), b.ReadX(f('m')), lsb));
    return Lowered::kDone;
}

// Rm shifted by an immediate. With no shift it is Rm itself: the operations that take it work on
// the low 32 bits alone at 32 bits, and their results are cut to the width.
template <class B>
auto ShiftedRegister(B& b, bool sf, unsigned m, unsigned type, unsigned amount) {
    if (amount == 0) {
        return b.ReadX(m);
    }
    return b.Call(BIWA_SEM(sem_shift), sf, b.ReadX(m), type, amount);
}

// AND, BIC, ORR, ORN, EOR, EON, ANDS, BICS (shifted register).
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
    const auto a = b.ReadX(f('n'));
    const auto operand = ShiftedRegister(b, sf, f('m'), f('s'), amount);
    const auto result = b.Call(BIWA_SEM(sem_logical), sf, opc, invert, a, operand);
    b.WriteX(f('d'), result);
    if (opc == 3) {
        b.WriteFlags(b.Call(BIWA_SEM(sem_nz), sf, result));
    }
    return Lowered::kDone;
}

// ADD, ADDS, SUB, SUBS (shifted register: LSL, LSR or ASR).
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
    const auto a = b.ReadX(f('n'));
    const auto operand = ShiftedRegister(b, sf, f('m'), type, amount);
    b.WriteX(f('d'), b.Call(BIWA_SEM(sem_addsub), sf, sub, a, operand));
    if (op == Op::ADDS_shift || op == Op::SUBS_shift) {
        b.WriteFlags(b.Call(BIWA_SEM(sem_addsub_flags), sf, sub, a, operand));
    }
    return Lowered::kDone;
}

// ADD, ADDS, SUB, SUBS (extended register). Rn is SP for 31; Rd too unless flags are set.
template <class B>
Lowered AddSubExtended(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const std::uint32_t shift = f('i');
    if (shift > 4) {
        return Lowered::kUndefined;
    }
    const bool sf = f('z') != 0;
    const bool sub = op == Op::SUB_ext || op == Op::SUBS_ext;
    const auto a = b.ReadXsp(f('n'));
    const auto operand = b.Call(BIWA_SEM(sem_extend), b.ReadX(f('m')), f('x'), shift);
    const auto result = b.Call(BIWA_SEM(sem_addsub), sf, sub, a, operand);
    if (op == Op::ADDS_ext || op == Op::SUBS_ext) {
        b.WriteX(f('d'), result);
        b.WriteFlags(b.Call(BIWA_SEM(sem_addsub_flags), sf, sub, a, operand));
    } else {
        b.WriteXsp(f('d'), result);
    }
    return Lowered::kDone;
}

template <class B>
Lowered OneSource(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    // opc 10 is REV (32-bit) and opc 11 is REV (64-bit); 64-bit opc 10 is REV32, decoded on its
    // own, and 32-bit opc 11 is unallocated.
    if (op == Op::REV && f('o') != static_cast<std::uint32_t>(sf)) {
        return Lowered::kUndefined;
    }
    const auto value = b.ReadX(f('n'));
    const std::uint32_t d = f('d');
    switch (op) {
        case Op::RBIT_int:
            b.WriteX(d, b.Call(BIWA_SEM(sem_rbit), sf, value));
            break;
        case Op::REV16_int:
            b.WriteX(d, b.Call(BIWA_SEM(sem_rev), sf, 2u, value));
            break;
        case Op::REV32_int:
            b.WriteX(d, b.Call(BIWA_SEM(sem_rev), true, 4u, value));
            break;
        case Op::REV:
            b.WriteX(d, b.Call(BIWA_SEM(sem_rev), sf, sf ? 8u : 4u, value));
            break;
        default:
            b.WriteX(d, b.Call(BIWA_SEM(sem_clz), sf, op == Op::CLS_int, value));
            break;
    }
    return Lowered::kDone;
}

// UDIV, SDIV, LSLV, LSRV, ASRV, RORV.
template <class B>
Lowered TwoSource(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const auto n = b.ReadX(f('n'));
    const auto m = b.ReadX(f('m'));
    const std::uint32_t d = f('d');
    if (op == Op::UDIV || op == Op::SDIV) {
        b.WriteX(d, b.Call(BIWA_SEM(sem_div), sf, op == Op::SDIV, n, m));
        return Lowered::kDone;
    }
    const unsigned type = op == Op::LSLV ? 0 : op == Op::LSRV ? 1 : op == Op::ASRV ? 2 : 3;
    b.WriteX(d, b.Call(BIWA_SEM(sem_shiftv), sf, type, n, m));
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
    b.WriteX(f('d'), b.Call(BIWA_SEM(sem_crc32), op == Op::CRC32C, 1u << sz, b.ReadX(f('n')), b.ReadX(f('m'))));
    return Lowered::kDone;
}

// ADC, ADCS, SBC, SBCS.
template <class B>
Lowered WithCarry(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const bool sub = op == Op::SBC || op == Op::SBCS;
    const auto n = b.ReadX(f('n'));
    const auto m = b.ReadX(f('m'));
    const auto flags = b.ReadFlags();
    b.WriteX(f('d'), b.Call(BIWA_SEM(sem_adc), sf, sub, n, m, flags));
    if (op == Op::ADCS || op == Op::SBCS) {
        b.WriteFlags(b.Call(BIWA_SEM(sem_adc_flags), sf, sub, n, m, flags));
    }
    return Lowered::kDone;
}

// CCMN, CCMP (register and immediate).
template <class B>
Lowered ConditionalCompare(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const bool sub = op == Op::CCMP_reg || op == Op::CCMP_imm;
    const auto n = b.ReadX(f('n'));
    const auto flags = b.ReadFlags();
    if (op == Op::CCMN_imm || op == Op::CCMP_imm) {
        b.WriteFlags(b.Call(BIWA_SEM(sem_ccmp), sf, sub, n, std::uint64_t{f('i')}, flags, f('c'), f('f')));
    } else {
        b.WriteFlags(b.Call(BIWA_SEM(sem_ccmp), sf, sub, n, b.ReadX(f('m')), flags, f('c'), f('f')));
    }
    return Lowered::kDone;
}

// CSEL, CSINC, CSINV, CSNEG.
template <class B>
Lowered ConditionalSelect(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const unsigned kind = op == Op::CSEL ? 0 : op == Op::CSINC ? 1 : op == Op::CSINV ? 2 : 3;
    const auto n = b.ReadX(f('n'));
    const auto m = b.ReadX(f('m'));
    b.WriteX(f('d'), b.Call(BIWA_SEM(sem_csel), f('z') != 0, kind, n, m, b.ReadFlags(), f('c')));
    return Lowered::kDone;
}

// MADD, MSUB, SMADDL, SMSUBL, UMADDL, UMSUBL, SMULH, UMULH.
template <class B>
Lowered ThreeSource(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const auto n = b.ReadX(f('n'));
    const auto m = b.ReadX(f('m'));
    const std::uint32_t d = f('d');
    switch (op) {
        case Op::MADD:
        case Op::MSUB:
            b.WriteX(d, b.Call(BIWA_SEM(sem_madd), f('z') != 0, op == Op::MSUB, n, m, b.ReadX(f('a'))));
            break;
        case Op::SMADDL:
        case Op::SMSUBL:
        case Op::UMADDL:
        case Op::UMSUBL: {
            const bool is_signed = op == Op::SMADDL || op == Op::SMSUBL;
            const bool sub = op == Op::SMSUBL || op == Op::UMSUBL;
            b.WriteX(d, b.Call(BIWA_SEM(sem_maddl), is_signed, sub, n, m, b.ReadX(f('a'))));
            break;
        }
        default:
            b.WriteX(d, b.Call(BIWA_SEM(sem_mulh), op == Op::SMULH, n, m));
            break;
    }
    return Lowered::kDone;
}

// ---- Loads and stores on general registers ----

// base + offset, or base itself when the offset is 0.
template <class B>
typename B::Value Offset(B& b, const typename B::Value& base, std::int64_t offset) {
    if (offset == 0) {
        return base;
    }
    return b.Call(BIWA_SEM(sem_address), base, offset);
}

// A load or store of Rt at `address`: `size` is log2 of its bytes, `opc` as encoded (0 store, 1
// load, 2 and 3 loads sign-extended to 64 and 32 bits).
template <class B>
void GeneralAccess(B& b, unsigned size, unsigned opc, unsigned t, const typename B::Value& address) {
    if (opc == 0) {
        b.Do(BIWA_SEM(sem_store), address, size, b.ReadX(t));
    } else {
        b.WriteX(t, b.Access(BIWA_SEM(sem_load), address, size, opc));
    }
}

// The size and opc combinations a general-register class leaves unallocated: none for X and W
// with opc 3, and the prefetch slot (size 3, opc 2) outside the classes that have PRFM.
inline bool GeneralUnallocated(unsigned size, unsigned opc, bool has_prefetch) {
    return (size >= 2 && opc == 3) || (size == 3 && opc == 2 && !has_prefetch);
}

// LDR, LDRSW and PRFM (literal), from the instruction's address.
template <class B>
Lowered LoadLiteral(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    const Fields f{op, word};
    const std::uint64_t address = pc + (SignExtend(f('i'), 19) << 2);
    if (op == Op::LDR_lit_gen) {
        b.WriteX(f('t'), b.Access(BIWA_SEM(sem_load), address, (word >> 30) == 0 ? 2u : 3u, 1u));
    } else if (op == Op::LDRSW_lit) {
        b.WriteX(f('t'), b.Access(BIWA_SEM(sem_load), address, 2u, 2u));
    }
    return Lowered::kDone;  // PRFM: a hint, nothing to do
}

// STR / LDR (immediate) on a general register: the unsigned offset (`scaled`), unscaled,
// unprivileged (ordinary accesses at EL0), and pre- or post-indexed (`writeback`). The access
// comes first and the writeback last: with Rt == Rn the result is CONSTRAINED UNPREDICTABLE, and
// this matches Unicorn.
template <class B>
Lowered GeneralImmediate(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const unsigned size = word >> 30;
    const unsigned opc = (word >> 22) & 3;
    const bool scaled = op == Op::STRx_LDRx_imm_2;
    const bool writeback = op == Op::STRx_LDRx_imm_1;
    if (GeneralUnallocated(size, opc, scaled || op == Op::STURx_LDURx)) {
        return Lowered::kUndefined;
    }
    if (size == 3 && opc == 2) {
        return Lowered::kDone;  // PRFM / PRFUM: a hint, nothing to do
    }
    const std::int64_t offset = scaled ? static_cast<std::int64_t>(std::uint64_t{f('i')} << size)
                                       : static_cast<std::int64_t>(SignExtend(f('i'), 9));
    const bool postindex = writeback && ((word >> 11) & 1) == 0;
    const auto base = b.ReadXsp(f('n'));
    GeneralAccess(b, size, opc, f('t'), Offset(b, base, postindex ? 0 : offset));
    if (writeback) {
        b.WriteXsp(f('n'), Offset(b, base, offset));
    }
    return Lowered::kDone;
}

// STR / LDR (register offset) on a general register: Rm extended by option (UXTW, LSL, SXTW,
// SXTX), scaled when S is set.
template <class B>
Lowered GeneralRegisterOffset(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const unsigned size = word >> 30;
    const unsigned opc = (word >> 22) & 3;
    const std::uint32_t option = f('x');
    if ((option & 2) == 0 || GeneralUnallocated(size, opc, true)) {
        return Lowered::kUndefined;
    }
    if (size == 3 && opc == 2) {
        return Lowered::kDone;  // PRFM (register): a hint, nothing to do
    }
    const auto base = b.ReadXsp(f('n'));
    const auto index = b.Call(BIWA_SEM(sem_extend), b.ReadX(f('m')), option, f('S') != 0 ? size : 0u);
    GeneralAccess(b, size, opc, f('t'), b.Call(BIWA_SEM(sem_address), base, index));
    return Lowered::kDone;
}

// STP, LDP, LDPSW, STNP, LDNP on general registers.
template <class B>
Lowered GeneralPair(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool no_allocate = op == Op::STNP_LDNP_gen;
    const unsigned opc = word >> 30;
    const bool load = ((word >> 22) & 1) != 0;
    if (opc == 3 || (opc == 1 && (!load || no_allocate))) {
        return Lowered::kUndefined;  // STGP and the 64-bit LDPSW slots are not ARMv8.0
    }
    // Index mode in bits 24..23: 1 post-index, 2 signed offset, 3 pre-index (0 is no-allocate).
    const unsigned mode = (word >> 23) & 3;
    const bool writeback = !no_allocate && mode != 2;
    const bool postindex = !no_allocate && mode == 1;
    const unsigned size = opc == 2 ? 3 : 2;
    const auto offset = static_cast<std::int64_t>(SignExtend(f('i'), 7) << size);
    const std::int64_t first = postindex ? 0 : offset;
    const std::int64_t second = first + (std::int64_t{1} << size);
    const auto base = b.ReadXsp(f('n'));
    if (load) {
        const unsigned extend = opc == 1 ? 2 : 1;  // LDPSW sign-extends
        const auto low = b.Access(BIWA_SEM(sem_load), Offset(b, base, first), size, extend);
        const auto high = b.Access(BIWA_SEM(sem_load), Offset(b, base, second), size, extend);
        // Rt is written last: LDP with Rt == Rt2 is CONSTRAINED UNPREDICTABLE, and this matches Unicorn.
        b.WriteX(f('u'), high);
        b.WriteX(f('t'), low);
    } else {
        const auto low = b.ReadX(f('t'));
        const auto high = b.ReadX(f('u'));
        b.Do(BIWA_SEM(sem_store), Offset(b, base, first), size, low);
        b.Do(BIWA_SEM(sem_store), Offset(b, base, second), size, high);
    }
    if (writeback) {
        b.WriteXsp(f('n'), Offset(b, base, offset));
    }
    return Lowered::kDone;
}

// ---- Branches ----

// B, BL, B.cond, CBZ, CBNZ, TBZ, TBNZ, BR, BLR, RET. BL and BLR write X30 first; BLR reads Rn
// before that.
template <class B>
Lowered Branch(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    const Fields f{op, word};
    const std::uint64_t next = pc + 4;
    switch (op) {
        case Op::B_uncond:
            b.Jump(pc + (SignExtend(f('i'), 26) << 2));
            break;
        case Op::BL:
            b.WriteX(30, b.Const(next));
            b.CallDirect(pc + (SignExtend(f('i'), 26) << 2), next);
            break;
        case Op::B_cond: {
            const std::uint64_t target = pc + (SignExtend(f('i'), 19) << 2);
            const std::uint32_t cond = f('c');
            if (cond >= 14) {
                b.Jump(target);  // AL and NV
            } else {
                b.JumpIf(b.Call(BIWA_SEM(sem_condition_holds), b.ReadFlags(), cond), target);
            }
            break;
        }
        case Op::CBZ:
        case Op::CBNZ:
            b.JumpIf(b.Call(BIWA_SEM(sem_cbz), f('z') != 0, op == Op::CBNZ, b.ReadX(f('t'))),
                     pc + (SignExtend(f('i'), 19) << 2));
            break;
        case Op::TBZ:
        case Op::TBNZ:
            b.JumpIf(b.Call(BIWA_SEM(sem_tbz), op == Op::TBNZ, b.ReadX(f('t')), f('b')),
                     pc + (SignExtend(f('i'), 14) << 2));
            break;
        case Op::BR:
            b.JumpIndirect(b.ReadX(f('n')));
            break;
        case Op::BLR: {
            const auto target = b.ReadX(f('n'));
            b.WriteX(30, b.Const(next));
            b.CallIndirect(target, next);
            break;
        }
        default:  // RET
            b.Return(b.ReadX(f('n')));
            break;
    }
    return Lowered::kDone;
}

// ---- Exclusives, load-acquire and store-release ----

// LDXR, LDAXR, LDXP, LDAXP, STXR, STLXR, STXP, STLXP, LDAR, STLR: an alignment fault, before
// anything happens, unless the address is naturally aligned (for the whole pair).
template <class B>
Lowered Exclusive(B& b, Op op, std::uint32_t word) {
    const unsigned size = word >> 30;  // pairs: 2 + sz
    const unsigned s = (word >> 16) & 31;
    const unsigned t2 = (word >> 10) & 31;
    const unsigned t = word & 31;
    const bool pair = op == Op::LDXP || op == Op::LDAXP || op == Op::STXP || op == Op::STLXP;
    const unsigned bytes = pair ? 2u << size : 1u << size;
    const auto address = b.ReadXsp((word >> 5) & 31);
    b.TrapIf(b.Call(BIWA_SEM(sem_misaligned), address, bytes), Trap::kAlignment);
    switch (op) {
        case Op::LDXR:
        case Op::LDAXR:
            b.WriteX(t, b.Access(BIWA_SEM(sem_load_exclusive), kState, address, bytes));
            break;
        case Op::LDXP:
        case Op::LDAXP:
            if (size == 2) {  // two W registers: one 8-byte access
                const auto both = b.Access(BIWA_SEM(sem_load_exclusive), kState, address, 8u);
                b.WriteX(t, b.Call(BIWA_SEM(sem_extend), both, 2u, 0u));
                b.WriteX(t2, b.Call(BIWA_SEM(sem_shift), true, both, 1u, 32u));
            } else {
                const auto lo = b.Access(BIWA_SEM(sem_load_exclusive_pair), kState, address);
                const auto hi = b.Access(BIWA_SEM(sem_exclusive_high), kState);
                b.WriteX(t, lo);
                b.WriteX(t2, hi);
            }
            break;
        case Op::STXR:
        case Op::STLXR: {
            const auto value = b.ReadX(t);
            b.WriteX(s, b.Access(BIWA_SEM(sem_store_exclusive), kState, address, bytes, value));
            break;
        }
        case Op::STXP:
        case Op::STLXP: {
            const auto lo = b.ReadX(t);
            const auto hi = b.ReadX(t2);
            if (size == 2) {
                const auto both = b.Call(BIWA_SEM(sem_join32), lo, hi);
                b.WriteX(s, b.Access(BIWA_SEM(sem_store_exclusive), kState, address, 8u, both));
            } else {
                b.WriteX(s, b.Access(BIWA_SEM(sem_store_exclusive_pair), kState, address, lo, hi));
            }
            break;
        }
        case Op::LDAR:
            b.WriteX(t, b.Access(BIWA_SEM(sem_read_acquire), address, bytes));
            break;
        default:  // STLR
            b.Do(BIWA_SEM(sem_write_release), address, bytes, b.ReadX(t));
            break;
    }
    return Lowered::kDone;
}

// ---- Loads and stores on SIMD&FP registers ----

// The SIMD&FP register size: opc bit 1 joined to size, 0 (B) to 4 (Q).
inline unsigned VectorScale(std::uint32_t word) { return (((word >> 23) & 1) << 2) | (word >> 30); }

// A load or store of Bt..Qt (`scale` 0..4) at `address`; loads clear the rest of the register.
template <class B>
void VectorAccess(B& b, bool load, unsigned scale, unsigned t, const typename B::Value& address) {
    if (load) {
        b.WriteV(t, b.Access(BIWA_SEM(sem_load_vector), address, scale));
    } else {
        b.Do(BIWA_SEM(sem_store_vector), address, scale, b.ReadV(t));
    }
}

// LDR (literal, SIMD&FP) of St, Dt or Qt.
template <class B>
Lowered VectorLiteral(B& b, std::uint32_t word, std::uint64_t pc) {
    const Fields f{Op::LDR_lit_fpsimd, word};
    const unsigned opc = word >> 30;
    if (opc == 3) {
        return Lowered::kUndefined;
    }
    b.WriteV(f('t'), b.Access(BIWA_SEM(sem_load_vector), pc + (SignExtend(f('i'), 19) << 2), opc + 2));
    return Lowered::kDone;
}

// STR / LDR (immediate, SIMD&FP): the unsigned offset (`scaled`), unscaled, or pre- / post-indexed
// (`writeback`, written after the access).
template <class B>
Lowered VectorImmediate(B& b, Op op, std::uint32_t word, bool scaled, bool writeback) {
    const Fields f{op, word};
    const unsigned scale = VectorScale(word);
    if (scale > 4) {
        return Lowered::kUndefined;
    }
    const std::int64_t offset = scaled ? static_cast<std::int64_t>(std::uint64_t{f('i')} << scale)
                                       : static_cast<std::int64_t>(SignExtend(f('i'), 9));
    const bool postindex = writeback && ((word >> 11) & 1) == 0;
    const auto base = b.ReadXsp(f('n'));
    VectorAccess(b, ((word >> 22) & 1) != 0, scale, f('t'), Offset(b, base, postindex ? 0 : offset));
    if (writeback) {
        b.WriteXsp(f('n'), Offset(b, base, offset));
    }
    return Lowered::kDone;
}

// STR / LDR (register offset, SIMD&FP): Rm extended by option (UXTW, LSL, SXTW, SXTX), scaled when
// S is set.
template <class B>
Lowered VectorRegisterOffset(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const unsigned scale = VectorScale(word);
    const std::uint32_t option = f('x');
    if ((option & 2) == 0 || scale > 4) {
        return Lowered::kUndefined;
    }
    const auto base = b.ReadXsp(f('n'));
    const auto index = b.Call(BIWA_SEM(sem_extend), b.ReadX(f('m')), option, f('S') != 0 ? scale : 0u);
    VectorAccess(b, ((word >> 22) & 1) != 0, scale, f('t'), b.Call(BIWA_SEM(sem_address), base, index));
    return Lowered::kDone;
}

// STP, LDP, STNP, LDNP (SIMD&FP) of St, Dt or Qt. Rt2 is written last: LDP with Rt == Rt2 is
// CONSTRAINED UNPREDICTABLE, and this matches Unicorn.
template <class B>
Lowered VectorPair(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const unsigned opc = word >> 30;
    if (opc == 3) {
        return Lowered::kUndefined;
    }
    const bool no_allocate = op == Op::STNP_LDNP_fpsimd;
    const unsigned mode = (word >> 23) & 3;  // 1 post-index, 2 signed offset, 3 pre-index
    const bool writeback = !no_allocate && mode != 2;
    const bool postindex = !no_allocate && mode == 1;
    const unsigned scale = opc + 2;
    const auto offset = static_cast<std::int64_t>(SignExtend(f('i'), 7) << scale);
    const std::int64_t first = postindex ? 0 : offset;
    const std::int64_t second = first + (std::int64_t{1} << scale);
    const auto base = b.ReadXsp(f('n'));
    if (((word >> 22) & 1) != 0) {
        const auto low = b.Access(BIWA_SEM(sem_load_vector), Offset(b, base, first), scale);
        const auto high = b.Access(BIWA_SEM(sem_load_vector), Offset(b, base, second), scale);
        b.WriteV(f('t'), low);
        b.WriteV(f('u'), high);
    } else {
        const auto low = b.ReadV(f('t'));
        const auto high = b.ReadV(f('u'));
        b.Do(BIWA_SEM(sem_store_vector), Offset(b, base, first), scale, low);
        b.Do(BIWA_SEM(sem_store_vector), Offset(b, base, second), scale, high);
    }
    if (writeback) {
        b.WriteXsp(f('n'), Offset(b, base, offset));
    }
    return Lowered::kDone;
}

template <class B>
Lowered LowerForm(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    switch (op) {
        case Op::B_uncond:
        case Op::BL:
        case Op::B_cond:
        case Op::CBZ:
        case Op::CBNZ:
        case Op::TBZ:
        case Op::TBNZ:
        case Op::BR:
        case Op::BLR:
        case Op::RET:
            return Branch(b, op, word, pc);
        case Op::LDXR:
        case Op::LDAXR:
        case Op::LDXP:
        case Op::LDAXP:
        case Op::STXR:
        case Op::STLXR:
        case Op::STXP:
        case Op::STLXP:
        case Op::LDAR:
        case Op::STLR:
            return Exclusive(b, op, word);
        case Op::LDR_lit_fpsimd:
            return VectorLiteral(b, word, pc);
        case Op::STUR_fpsimd:
        case Op::LDUR_fpsimd:
            return VectorImmediate(b, op, word, false, false);
        case Op::STR_imm_fpsimd_1:
        case Op::LDR_imm_fpsimd_1:
            return VectorImmediate(b, op, word, false, true);
        case Op::STR_imm_fpsimd_2:
        case Op::LDR_imm_fpsimd_2:
            return VectorImmediate(b, op, word, true, false);
        case Op::STR_reg_fpsimd:
        case Op::LDR_reg_fpsimd:
            return VectorRegisterOffset(b, op, word);
        case Op::STNP_LDNP_fpsimd:
        case Op::STP_LDP_fpsimd:
            return VectorPair(b, op, word);
        case Op::LDR_lit_gen:
        case Op::LDRSW_lit:
        case Op::PRFM_lit:
            return LoadLiteral(b, op, word, pc);
        case Op::PRFM_imm:
        case Op::PRFM_unscaled_imm:
            return Lowered::kDone;  // hints
        case Op::STURx_LDURx:
        case Op::STTRB:
        case Op::LDTRB:
        case Op::LDTRSB:
        case Op::STTRH:
        case Op::LDTRH:
        case Op::LDTRSH:
        case Op::STTR:
        case Op::LDTR:
        case Op::LDTRSW:
        case Op::STRx_LDRx_imm_1:
        case Op::STRx_LDRx_imm_2:
            return GeneralImmediate(b, op, word);
        case Op::STRx_reg:
        case Op::LDRx_reg:
            return GeneralRegisterOffset(b, op, word);
        case Op::STNP_LDNP_gen:
        case Op::STP_LDP_gen:
            return GeneralPair(b, op, word);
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

}  // namespace lowering_detail

// Lowers `word`, of form `op`, at guest address `pc`.
template <class B>
Lowered Lower(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    const Lowered lowered = lowering_detail::LowerForm(b, op, word, pc);
    if (lowered == Lowered::kDone) {
        b.Commit();
    }
    return lowered;
}

}  // namespace biwa::a64
