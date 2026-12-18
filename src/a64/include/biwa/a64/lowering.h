// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <algorithm>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <optional>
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
//     Access(core, args...)         // a value from an access to guest memory, the exclusive
//                                   // monitor or FPSR (FP flags, QC): made once, in order, even
//                                   // when the value goes unused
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
//     void SupervisorCall(unsigned imm);  // SVC: the kernel runs, then the next instruction
//     void Raise(Trap trap);              // BRK
//     Value ReadSystem(SystemRegister r); void WriteSystem(SystemRegister r, Value value);
//     void Commit();                // the end of the instruction
// A call's arguments are values, decode-time constants (register-independent: immediates, field
// values), or kState, the CPU state for cores that keep state beside the registers (the
// exclusive monitor, FPCR and FPSR). Every read comes before the instruction's first write, so a destination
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

// A guest exception an instruction raises.
enum class Trap : std::uint8_t {
    kAlignment,   // an exclusive or ordered access that is not naturally aligned
    kBreakpoint,  // BRK
};

// The system registers EL0 code reads and writes with their own backend operations: the FP control
// registers need the host's FP state kept in step (MSR FPCR is a barrier for FP code around it,
// MRS FPSR folds the flags the host raised, MSR FPSR clears them), the counter comes from the
// runtime, and the thread pointers live beside the registers.
enum class SystemRegister : std::uint8_t {
    kFpcr,
    kFpsr,
    kTpidr,    // TPIDR_EL0 (read and write)
    kTpidrro,  // TPIDRRO_EL0 (read only at EL0)
    kCounter,  // CNTPCT_EL0 and CNTVCT_EL0 (no virtual offset under Horizon)
};

// The host's steady clock in ticks of the console's 19.2 MHz system counter, for the interpreter
// until the runtime supplies its own.
std::uint64_t HostCounter();

enum class Lowered : std::uint8_t {
    kDone,       // the backend got the instruction's operations
    kUndefined,  // reserved field values: an undefined instruction (nothing given to the backend)
    kOther,      // a form with no lowering: none of the decoder's forms (the interpreter reports it)
};

// A backend that carries the operations out on a BiwaCpu.
struct CpuBackend {
    struct Value {
        std::uint64_t bits;
    };
    template <class T>
    struct Typed {
        T bits;
    };
    using Vector = Typed<SemVec>;

    BiwaCpu* cpu;
    bool branched = false;    // a branch set pc
    bool trapped = false;     // `trap` was raised; nothing after it happened
    bool supervisor = false;  // an SVC ended the instruction
    Trap trap = Trap::kAlignment;

    static Value Const(std::uint64_t value) { return Value{value}; }
    [[nodiscard]] Value ReadX(unsigned n) const { return Value{sem_x(cpu, n)}; }
    [[nodiscard]] Value ReadXsp(unsigned n) const { return Value{sem_xsp(cpu, n)}; }
    [[nodiscard]] Value ReadFlags() const { return Value{cpu->nzcv}; }
    [[nodiscard]] Vector ReadV(unsigned n) const { return Vector{sem_v(cpu, n)}; }

    template <class R, class... Params, class... Args>
    auto Call(Semantic<R (*)(Params...)> semantic, Args... args) {
        if constexpr (std::is_integral_v<R>) {
            return Value{static_cast<std::uint64_t>(semantic.fn(static_cast<Params>(Unwrap(args))...))};
        } else {
            return Typed<R>{semantic.fn(static_cast<Params>(Unwrap(args))...)};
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
        if (condition.bits != 0) {
            Raise(raised);
        }
    }
    void Raise(Trap raised) {
        if (!trapped) {
            trapped = true;
            trap = raised;
        }
    }
    void SupervisorCall(unsigned /*imm*/) { supervisor = true; }

    [[nodiscard]] Value ReadSystem(SystemRegister r) const {
        switch (r) {
            case SystemRegister::kFpcr:
                return Value{cpu->fpcr};
            case SystemRegister::kFpsr:
                return Value{sem_get_fpsr(cpu)};
            case SystemRegister::kTpidr:
                return Value{cpu->tpidr_el0};
            case SystemRegister::kTpidrro:
                return Value{cpu->tpidrro_el0};
            default:
                return Value{HostCounter()};
        }
    }
    void WriteSystem(SystemRegister r, Value value) const {
        if (trapped) {
            return;
        }
        switch (r) {
            case SystemRegister::kFpcr:
                sem_set_fpcr(cpu, value.bits);
                break;
            case SystemRegister::kFpsr:
                sem_set_fpsr(cpu, value.bits);
                break;
            default:  // TPIDR_EL0, the only other one EL0 writes
                cpu->tpidr_el0 = value.bits;
                break;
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
    template <class T>
    static T Unwrap(const Typed<T>& value) {
        return value.bits;
    }
    [[nodiscard]] BiwaCpu* Unwrap(State /*state*/) const { return cpu; }
    template <class T>
    static T Unwrap(T constant) {
        return constant;
    }
};

// What CallWriter writes for the operations that leave the straight line: branches, supervisor
// calls and traps. A branch is written around its operand (the condition, or the target), `before`
// and `after` it; one without an operand is all in `before`. The defaults are the BIWA_* macros,
// which a test defines; the emitter (biwa/lift/emit.h) writes gotos, calls and returns.
struct Terminators {
    struct Around {
        std::string before;
        std::string after;
    };

    Terminators() = default;
    Terminators(const Terminators&) = default;
    Terminators& operator=(const Terminators&) = default;
    Terminators(Terminators&&) = default;
    Terminators& operator=(Terminators&&) = default;
    virtual ~Terminators() = default;

    [[nodiscard]] virtual Around Jump(std::uint64_t target) const;                            // B
    [[nodiscard]] virtual Around JumpIf(std::uint64_t target) const;                          // B.cond, CBZ, ...
    [[nodiscard]] virtual Around JumpIndirect() const;                                        // BR
    [[nodiscard]] virtual Around CallDirect(std::uint64_t target, std::uint64_t next) const;  // BL
    [[nodiscard]] virtual Around CallIndirect(std::uint64_t next) const;                      // BLR
    [[nodiscard]] virtual Around Return() const;                                              // RET
    [[nodiscard]] virtual Around SupervisorCall(unsigned imm) const;                          // SVC
    [[nodiscard]] virtual std::string Trap(Trap trap) const;  // the statement that raises it (BRK, ...)
    [[nodiscard]] virtual Around WriteFpcr() const;           // MSR FPCR, around the value
};

// A backend that writes each instruction as C, one instruction at a time. In phase 1 registers are
// `c->x[n]`, `c->sp`, `c->nzcv` and `sem_v(c, n)`, and a write is an assignment (`sem_set_v` for a
// vector register): `c->x[0] = sem_addsub(true, false, c->x[1], 16);`. With `locals` (phase 2)
// they are the function's C locals `x0` ... `x30`, `sp`, `nzcv` and `v0` ... `v31`
// (`x0 = sem_addsub(true, false, x1, 16);`), which whoever writes the function declares, writes
// back to `c` and reads again around what reads or changes `c` (Declarations, WriteBack and
// Reload; biwa/lift/emit.h). FPCR, FPSR and TPIDR_EL0 stay in `c`. Accesses and stores are
// statements in order, an access's value a temporary `tN`. When a later write's value reads a
// register an earlier write of the same instruction changes, the values go to temporaries
// first. Branches and traps are written as macros (BIWA_JUMP, BIWA_CALL, BIWA_RETURN,
// BIWA_ALIGNMENT_FAULT, ...) that the emitter, or a test, defines.
struct CallWriter {
    // Registers: Xn is n, then SP, NZCV, V0..V31, FPCR, FPSR, TPIDR_EL0; kNone for no register.
    static constexpr unsigned kSp = 31;
    static constexpr unsigned kFlags = 32;
    static constexpr unsigned kV0 = 33;
    static constexpr unsigned kFpcr = 65;
    static constexpr unsigned kFpsr = 66;
    static constexpr unsigned kTpidr = 67;
    static constexpr unsigned kRegisters = 68;
    static constexpr unsigned kNone = kRegisters;

    struct Value {
        std::string text;
        std::string_view type;            // its C type
        std::bitset<kRegisters> reads{};  // the registers it reads (see kSp ...)
        bool access = false;              // it holds what an access gave
    };
    using Vector = Value;

    std::string text;
    // What branches, supervisor calls and traps become; the BIWA_* macros when null.
    const Terminators* terminators = nullptr;
    // The FP fast path (a64_fast.h): the exact FP cores written as their sem_fast_ versions, which
    // give the same values; strict_fp and the differential test's exact cases leave it off.
    bool fast_fp = false;
    // Registers as C locals (phase 2), not in `c`.
    bool locals = false;
    // Every register read and written since it was last cleared (kFpcr ... included), for whoever
    // keeps them in locals.
    std::bitset<kRegisters> read_registers;
    std::bitset<kRegisters> written_registers;

    // Whether register `reg` (an index above) is one `locals` keeps as a C local.
    static constexpr bool Promoted(unsigned reg) { return reg < kFpcr; }
    // The C local of register `reg`, and of its type.
    static std::string LocalName(unsigned reg) {
        if (reg < kSp) {
            return std::format("x{}", reg);
        }
        if (reg == kSp) {
            return "sp";
        }
        if (reg == kFlags) {
            return "nzcv";
        }
        return std::format("v{}", reg - kV0);
    }
    // The declarations of the locals of `registers`, each with its value in `c`. The flags may be
    // set and never read (CMP, then RET: calls and returns do not write them back).
    static std::string Declarations(const std::bitset<kRegisters>& registers) {
        std::string text;
        for (unsigned reg = 0; reg < kFpcr; ++reg) {
            if (registers.test(reg)) {
                text += std::format("{} {}{} = {};\n", reg < kV0 ? (reg == kFlags ? "uint32_t" : "uint64_t") : "SemVec",
                                    LocalName(reg), reg == kFlags ? " __attribute__((unused))" : "", InState(reg));
            }
        }
        return text;
    }
    // The locals of `registers` stored to `c`, and read from it again; on one line.
    static std::string WriteBack(const std::bitset<kRegisters>& registers) {
        std::string text;
        for (unsigned reg = 0; reg < kFpcr; ++reg) {
            if (registers.test(reg)) {
                text += reg < kV0 ? std::format("{} = {}; ", InState(reg), LocalName(reg))
                                  : std::format("sem_set_v(c, {}, {}); ", reg - kV0, LocalName(reg));
            }
        }
        return text;
    }
    static std::string Reload(const std::bitset<kRegisters>& registers) {
        std::string text;
        for (unsigned reg = 0; reg < kFpcr; ++reg) {
            if (registers.test(reg)) {
                text += std::format("{} = {}; ", LocalName(reg), InState(reg));
            }
        }
        return text;
    }

    static Value Const(std::uint64_t value) { return Value{Literal(value), "uint64_t"}; }
    Value ReadX(unsigned n) {
        if (n == 31) {
            return Value{"0", "uint64_t"};
        }
        return Read(Register(n), "uint64_t", n);
    }
    Value ReadXsp(unsigned n) { return n == 31 ? Read(Register(kSp), "uint64_t", kSp) : ReadX(n); }
    Value ReadFlags() { return Read(Register(kFlags), "uint32_t", kFlags); }
    Value ReadV(unsigned n) { return Read(Register(kV0 + n), "SemVec", kV0 + n); }

    template <class R, class... Params, class... Args>
    Value Call(Semantic<R (*)(Params...)> semantic, const Args&... args) {
        static_assert(sizeof...(Params) == sizeof...(Args));
        Value call{CoreName(semantic.name) + "(", CType<R>()};
        std::string_view separator;
        ((call.text += separator, call.text += Argument(args, call), separator = ", "), ...);
        call.text += ')';
        return call;
    }

    template <class R, class... Params, class... Args>
    Value Access(Semantic<R (*)(Params...)> semantic, const Args&... args) {
        return Statement(Call(semantic, args...));
    }

    template <class... Params, class... Args>
    void Do(Semantic<void (*)(Params...)> semantic, const Args&... args) {
        static_assert(sizeof...(Params) == sizeof...(Args));
        BeforeAnyWrite(semantic.name);
        Value call{};
        text += semantic.name;
        text += '(';
        std::string_view separator;
        ((text += separator, text += Argument(args, call), separator = ", "), ...);
        text += ");\n";
    }

    void TrapIf(const Value& condition, Trap trap) {
        BeforeAnyWrite("TrapIf");
        text += std::format("if ({}) {}\n", condition.text, Ends().Trap(trap));
    }

    void WriteX(unsigned d, Value value) {
        if (d != 31) {
            Write(Register(d) + " = ", ";", d, std::move(value));
        } else if (value.access) {
            Write("(void)", ";", kNone, std::move(value));  // an access's value, unused
        }
    }
    void WriteXsp(unsigned d, Value value) {
        if (d == 31) {
            Write(Register(kSp) + " = ", ";", kSp, std::move(value));
        } else {
            WriteX(d, std::move(value));
        }
    }
    void WriteFlags(Value value) { Write(Register(kFlags) + " = ", ";", kFlags, std::move(value)); }
    void WriteV(unsigned d, Value value) {
        if (locals) {
            Write(LocalName(kV0 + d) + " = ", ";", kV0 + d, std::move(value));
        } else {
            Write(std::format("sem_set_v(c, {}, ", d), ");", kV0 + d, std::move(value));
        }
    }

    void Jump(std::uint64_t target) { Branch(Ends().Jump(target), Value{}); }
    void JumpIf(Value condition, std::uint64_t target) { Branch(Ends().JumpIf(target), std::move(condition)); }
    void JumpIndirect(Value target) { Branch(Ends().JumpIndirect(), std::move(target)); }
    void CallDirect(std::uint64_t target, std::uint64_t next) { Branch(Ends().CallDirect(target, next), Value{}); }
    void CallIndirect(Value target, std::uint64_t next) { Branch(Ends().CallIndirect(next), std::move(target)); }
    void Return(Value target) { Branch(Ends().Return(), std::move(target)); }
    void SupervisorCall(unsigned imm) { Branch(Ends().SupervisorCall(imm), Value{}); }
    void Raise(Trap trap) {
        BeforeAnyWrite("Raise");
        text += Ends().Trap(trap) + "\n";
    }

    // FPSR and the counter are read once, in order (MRS FPSR folds the host's flags first); FPCR
    // and FPSR are written through the emitter's own operations.
    Value ReadSystem(SystemRegister r) {
        switch (r) {
            case SystemRegister::kFpcr:
                return Read("c->fpcr", "uint64_t", kFpcr);
            case SystemRegister::kFpsr:
                return Statement(Read("BIWA_READ_FPSR()", "uint64_t", kFpsr));
            case SystemRegister::kTpidr:
                return Read("c->tpidr_el0", "uint64_t", kTpidr);
            case SystemRegister::kTpidrro:
                return Value{"c->tpidrro_el0", "uint64_t"};
            default:
                return Statement(Value{"BIWA_READ_CNTPCT()", "uint64_t"});
        }
    }
    void WriteSystem(SystemRegister r, Value value) {
        switch (r) {
            case SystemRegister::kFpcr: {
                Terminators::Around around = Ends().WriteFpcr();
                Write(std::move(around.before), std::move(around.after), kFpcr, std::move(value));
                break;
            }
            case SystemRegister::kFpsr:
                Write("BIWA_WRITE_FPSR(", ");", kFpsr, std::move(value));
                break;
            default:
                Write("c->tpidr_el0 = ", ";", kTpidr, std::move(value));
                break;
        }
    }

    void Commit() {
        // Temporaries first when a value reads a register an earlier write changes.
        bool overlap = false;
        std::bitset<kRegisters> written;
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

    // Whether a64_fast.h has a sem_fast_ version of the core `name`.
    static bool HasFastPath(std::string_view name) {
        static constexpr std::string_view kFast[] = {
            "sem_fp_binary",    "sem_fp_sqrt",    "sem_fp_muladd",  "sem_fp_convert",
            "sem_fp_round_int", "sem_fp_to_int",  "sem_int_to_fp",  "sem_simd_fp3",
            "sem_simd_fp1",     "sem_simd_fcvtl", "sem_simd_fcvtn", "sem_simd_fp_reduce",
        };
        return std::ranges::find(kFast, name) != std::end(kFast);
    }

   private:
    [[nodiscard]] std::string CoreName(std::string_view name) const {
        if (fast_fp && HasFastPath(name)) {
            return "sem_fast_" + std::string(name.substr(4));
        }
        return std::string(name);
    }

    struct Pending {
        std::string before;  // the C around the value
        std::string after;
        unsigned reg;  // the register written, or kNone
        Value value;
    };

    std::vector<Pending> pending_;
    std::bitset<kRegisters> written_;
    unsigned temporaries_ = 0;  // unique in the whole text

    // Register `reg` (a promoted one) as C: its local, or its place in `c`.
    [[nodiscard]] std::string Register(unsigned reg) const { return locals ? LocalName(reg) : InState(reg); }
    static std::string InState(unsigned reg) {
        if (reg < kSp) {
            return std::format("c->x[{}]", reg);
        }
        if (reg == kSp) {
            return "c->sp";
        }
        if (reg == kFlags) {
            return "c->nzcv";
        }
        return std::format("sem_v(c, {})", reg - kV0);
    }

    Value Read(std::string expression, std::string_view type, unsigned reg) {
        if (written_.test(reg)) {
            throw std::logic_error("lowering reads a register after writing it: " + expression);
        }
        read_registers.set(reg);
        Value read{std::move(expression), type};
        read.reads.set(reg);
        return read;
    }
    void Write(std::string before, std::string after, unsigned reg, Value value) {
        if (reg != kNone) {
            written_.set(reg);
            written_registers.set(reg);
        }
        pending_.push_back(Pending{std::move(before), std::move(after), reg, std::move(value)});
    }
    void Branch(Terminators::Around around, Value value) {
        Write(std::move(around.before), std::move(around.after), kNone, std::move(value));
    }
    [[nodiscard]] const Terminators& Ends() const {
        static const Terminators kMacros;
        return terminators != nullptr ? *terminators : kMacros;
    }
    // Statements are written at once and register writes at Commit, so an effect after a write
    // would come out ahead of it: the lowering makes every access, store and trap before its first
    // write, and CallWriter holds it to that.
    void BeforeAnyWrite(std::string_view what) const {
        if (!pending_.empty()) {
            throw std::logic_error("lowering makes an access, store or trap after a write: " + std::string(what));
        }
    }

    // A value computed once, here, into a temporary.
    Value Statement(const Value& value) {
        BeforeAnyWrite(value.text);
        Value temporary{std::format("t{}", temporaries_++), value.type, {}, true};
        text += std::format("const {} {} = {};\n", value.type, temporary.text, value.text);
        return temporary;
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
        } else if constexpr (std::is_same_v<T, SemVec4>) {
            return "SemVec4";
        } else {
            static_assert(std::is_same_v<T, std::uint64_t>);
            return "uint64_t";
        }
    }
};

inline Terminators::Around Terminators::Jump(std::uint64_t target) const {
    return {std::format("BIWA_JUMP({});", CallWriter::Hex(target)), ""};
}
inline Terminators::Around Terminators::JumpIf(std::uint64_t target) const {
    return {"if (", std::format(") BIWA_JUMP({});", CallWriter::Hex(target))};
}
inline Terminators::Around Terminators::JumpIndirect() const { return {"BIWA_JUMP_INDIRECT(", ");"}; }
inline Terminators::Around Terminators::CallDirect(std::uint64_t target, std::uint64_t next) const {
    return {std::format("BIWA_CALL({}, {});", CallWriter::Hex(target), CallWriter::Hex(next)), ""};
}
inline Terminators::Around Terminators::CallIndirect(std::uint64_t next) const {
    return {"BIWA_CALL_INDIRECT(", std::format(", {});", CallWriter::Hex(next))};
}
inline Terminators::Around Terminators::Return() const { return {"BIWA_RETURN(", ");"}; }
inline Terminators::Around Terminators::SupervisorCall(unsigned imm) const {
    return {std::format("BIWA_SVC({});", CallWriter::Literal(imm)), ""};
}
inline Terminators::Around Terminators::WriteFpcr() const { return {"BIWA_WRITE_FPCR(", ");"}; }
inline std::string Terminators::Trap(a64::Trap trap) const {
    return trap == a64::Trap::kBreakpoint ? "BIWA_BREAKPOINT();" : "BIWA_ALIGNMENT_FAULT();";
}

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

// ---- System ----

// The system register an MRS or MSR names: op0 (2 or 3), op1, CRn, CRm, op2, packed as in bits
// 19..5 of the instruction.
constexpr std::uint32_t SystemRegisterId(std::uint32_t op0, std::uint32_t op1, std::uint32_t crn, std::uint32_t crm,
                                         std::uint32_t op2) {
    return ((op0 & 1) << 14) | (op1 << 11) | (crn << 7) | (crm << 3) | op2;
}

// MRS and MSR (register) of the registers EL0 may use; anything else is undefined at EL0.
template <class B>
Lowered SystemRegisterAccess(B& b, std::uint32_t word, bool read) {
    const std::uint32_t reg = (word >> 5) & 0x7FFF;
    const unsigned t = word & 31;
    if (read) {
        switch (reg) {
            case SystemRegisterId(3, 3, 0, 0, 1):  // CTR_EL0
                b.WriteX(t, b.Const(SEM_CTR_EL0));
                break;
            case SystemRegisterId(3, 3, 0, 0, 7):  // DCZID_EL0
                b.WriteX(t, b.Const(SEM_DCZID_EL0));
                break;
            case SystemRegisterId(3, 3, 4, 2, 0):  // NZCV
                b.WriteX(t, b.ReadFlags());
                break;
            case SystemRegisterId(3, 3, 4, 4, 0):  // FPCR
                b.WriteX(t, b.ReadSystem(SystemRegister::kFpcr));
                break;
            case SystemRegisterId(3, 3, 4, 4, 1):  // FPSR
                b.WriteX(t, b.ReadSystem(SystemRegister::kFpsr));
                break;
            case SystemRegisterId(3, 3, 9, 14, 0):  // PMUSERENR_EL0: no performance monitors at EL0
                b.WriteX(t, b.Const(0));
                break;
            case SystemRegisterId(3, 3, 13, 0, 2):  // TPIDR_EL0
                b.WriteX(t, b.ReadSystem(SystemRegister::kTpidr));
                break;
            case SystemRegisterId(3, 3, 13, 0, 3):  // TPIDRRO_EL0
                b.WriteX(t, b.ReadSystem(SystemRegister::kTpidrro));
                break;
            case SystemRegisterId(3, 3, 14, 0, 0):  // CNTFRQ_EL0
                b.WriteX(t, b.Const(SEM_CNTFRQ_EL0));
                break;
            case SystemRegisterId(3, 3, 14, 0, 1):  // CNTPCT_EL0
            case SystemRegisterId(3, 3, 14, 0, 2):  // CNTVCT_EL0
                b.WriteX(t, b.ReadSystem(SystemRegister::kCounter));
                break;
            default:
                return Lowered::kUndefined;
        }
        return Lowered::kDone;
    }
    switch (reg) {
        case SystemRegisterId(3, 3, 4, 2, 0):  // NZCV
            b.WriteFlags(b.Call(BIWA_SEM(sem_nzcv_bits), b.ReadX(t)));
            break;
        case SystemRegisterId(3, 3, 4, 4, 0):  // FPCR
            b.WriteSystem(SystemRegister::kFpcr, b.ReadX(t));
            break;
        case SystemRegisterId(3, 3, 4, 4, 1):  // FPSR
            b.WriteSystem(SystemRegister::kFpsr, b.ReadX(t));
            break;
        case SystemRegisterId(3, 3, 13, 0, 2):  // TPIDR_EL0
            b.WriteSystem(SystemRegister::kTpidr, b.ReadX(t));
            break;
        default:
            return Lowered::kUndefined;
    }
    return Lowered::kDone;
}

// SVC, BRK, hints, barriers, CLREX, MRS / MSR, DC ZVA and the cache maintenance EL0 may do.
template <class B>
Lowered System(B& b, Op op, std::uint32_t word) {
    switch (op) {
        case Op::SVC:
            b.Do(BIWA_SEM(sem_clrex), kState);  // the kernel's return clears the exclusive monitor
            b.SupervisorCall((word >> 5) & 0xFFFF);
            return Lowered::kDone;
        case Op::BRK:
            b.Raise(Trap::kBreakpoint);
            return Lowered::kDone;
        case Op::DSB:
        case Op::DMB:
            b.Do(BIWA_SEM(sem_barrier), (word >> 8) & 15u);
            return Lowered::kDone;
        case Op::CLREX:
            b.Do(BIWA_SEM(sem_clrex), kState);
            return Lowered::kDone;
        case Op::MRS:
            return SystemRegisterAccess(b, word, true);
        case Op::MSR_reg:
            return SystemRegisterAccess(b, word, false);
        case Op::DC_ZVA:
            b.Do(BIWA_SEM(sem_dc_zva), b.ReadX(word & 31));
            return Lowered::kDone;
        case Op::HINT:  // every hint Biwa does not name is a NOP on ARMv8.0 (PAC, BTI, ESB, ...)
        case Op::NOP:
        case Op::YIELD:
        case Op::WFE:
        case Op::WFI:
        case Op::SEV:
        case Op::SEVL:
        case Op::ISB:
        case Op::DC_CVAC:  // cache maintenance by address: nothing to do on the host
        case Op::DC_CVAU:
        case Op::DC_CIVAC:
        case Op::IC_IVAU:
            return Lowered::kDone;
        case Op::LDLAR:  // ARMv8.1 (limited ordering regions)
        case Op::STLLR:
        case Op::DC_IVAC:  // EL1 only
        case Op::DC_ISW:
        case Op::DC_CSW:
        case Op::DC_CISW:
        case Op::IC_IALLU:
        case Op::IC_IALLUIS:
        case Op::DC_CVAP:  // ARMv8.2
        case Op::CFINV:    // ARMv8.4 and later
        case Op::RMIF:
        case Op::XAFlag:
        case Op::AXFlag:
            return Lowered::kUndefined;
        default:
            return Lowered::kOther;
    }
}

// ---- Structure loads and stores ----

// Vt and the registers after it, `count` in all, wrapping from V31 to V0, as one value (the
// slots past `count` zero).
template <class B>
auto ReadStructure(B& b, unsigned t, unsigned count) {
    const auto reg = [&](unsigned i) { return i < count ? b.ReadV((t + i) % 32) : b.Call(BIWA_SEM(sem_vzero)); };
    const auto v0 = reg(0);
    const auto v1 = reg(1);
    const auto v2 = reg(2);
    const auto v3 = reg(3);
    return b.Call(BIWA_SEM(sem_vec4), v0, v1, v2, v3);
}

// Writes the first `count` registers of `regs` to Vt and the registers after it, wrapping.
template <class B, class Regs>
void WriteStructure(B& b, unsigned t, unsigned count, const Regs& regs) {
    for (unsigned i = 0; i < count; ++i) {
        b.WriteV((t + i) % 32, b.Call(BIWA_SEM(sem_vec4_get), regs, i));
    }
}

// The post-index step of a structure form: Xm, read before anything is written (Rm may be Rn),
// or the bytes transferred when Rm is 31.
template <class B>
typename B::Value StructureStep(B& b, std::uint32_t word, std::uint64_t bytes) {
    const unsigned m = (word >> 16) & 31;
    return m == 31 ? b.Const(bytes) : b.ReadX(m);
}

// LD1-LD4 / ST1-ST4 (multiple structures): the registers are overwritten whole (upper halves
// cleared for 64-bit arrangements).
template <class B>
Lowered StructureMultiple(B& b, std::uint32_t word) {
    const bool q = ((word >> 30) & 1) != 0;
    const bool load = ((word >> 22) & 1) != 0;
    const unsigned size = (word >> 10) & 3;
    unsigned rpt = 1;
    unsigned selem = 1;
    switch ((word >> 12) & 15) {
        case 0:  // LD4 / ST4
            selem = 4;
            break;
        case 2:  // LD1 / ST1, four registers
            rpt = 4;
            break;
        case 4:  // LD3 / ST3
            selem = 3;
            break;
        case 6:  // LD1 / ST1, three registers
            rpt = 3;
            break;
        case 7:  // LD1 / ST1, one register
            break;
        case 8:  // LD2 / ST2
            selem = 2;
            break;
        case 10:  // LD1 / ST1, two registers
            rpt = 2;
            break;
        default:
            return Lowered::kUndefined;
    }
    if (size == 3 && !q && selem != 1) {
        return Lowered::kUndefined;  // 1D arrangements only for LD1 / ST1
    }
    const unsigned t = word & 31;
    const unsigned n = (word >> 5) & 31;
    const unsigned count = rpt * selem;
    const bool post = ((word >> 23) & 1) != 0;
    const auto base = b.ReadXsp(n);
    const auto step = post ? StructureStep(b, word, std::uint64_t{count} * (q ? 16 : 8)) : b.Const(0);
    if (load) {
        WriteStructure(b, t, count, b.Access(BIWA_SEM(sem_load_multiple), base, q, size, rpt, selem));
    } else {
        b.Do(BIWA_SEM(sem_store_multiple), base, q, size, rpt, selem, ReadStructure(b, t, count));
    }
    if (post) {
        b.WriteXsp(n, b.Call(BIWA_SEM(sem_address), base, step));
    }
    return Lowered::kDone;
}

// LD1-LD4 / ST1-ST4 (single structure): one element of each register; a load reads the registers
// first and keeps their other elements. LD1R-LD4R overwrite the registers whole.
template <class B>
Lowered StructureSingle(B& b, std::uint32_t word) {
    const unsigned q = (word >> 30) & 1;
    const bool load = ((word >> 22) & 1) != 0;
    const unsigned r = (word >> 21) & 1;
    const unsigned opcode = (word >> 13) & 7;
    const unsigned s = (word >> 12) & 1;
    const unsigned size = (word >> 10) & 3;
    const unsigned selem = (((opcode & 1) << 1) | r) + 1;
    unsigned scale = opcode >> 1;
    unsigned index = 0;
    bool replicate = false;
    switch (scale) {
        case 3:
            if (!load || s != 0) {
                return Lowered::kUndefined;
            }
            replicate = true;
            scale = size;
            break;
        case 0:
            index = (q << 3) | (s << 2) | size;
            break;
        case 1:
            if ((size & 1) != 0) {
                return Lowered::kUndefined;
            }
            index = (q << 2) | (s << 1) | (size >> 1);
            break;
        default:
            if ((size & 2) != 0 || (size == 1 && s != 0)) {
                return Lowered::kUndefined;
            }
            if (size == 0) {
                index = (q << 1) | s;
            } else {
                index = q;
                scale = 3;
            }
            break;
    }
    const unsigned t = word & 31;
    const unsigned n = (word >> 5) & 31;
    const bool post = ((word >> 23) & 1) != 0;
    const auto base = b.ReadXsp(n);
    const auto step = post ? StructureStep(b, word, std::uint64_t{selem} << scale) : b.Const(0);
    if (replicate) {
        WriteStructure(b, t, selem, b.Access(BIWA_SEM(sem_load_replicate), base, q != 0, scale, selem));
    } else {
        const auto regs = ReadStructure(b, t, selem);
        if (load) {
            WriteStructure(b, t, selem, b.Access(BIWA_SEM(sem_load_single), base, scale, selem, index, regs));
        } else {
            b.Do(BIWA_SEM(sem_store_single), base, scale, selem, index, regs);
        }
    }
    if (post) {
        b.WriteXsp(n, b.Call(BIWA_SEM(sem_address), base, step));
    }
    return Lowered::kDone;
}

// ---- Floating point (scalar) ----
//
// The FP cores take the CPU state (kState) for FPCR and FPSR: they read the rounding mode, FZ and
// DN, and raise FPSR's cumulative flags (or the host's, folded in later). Raising flags is an
// effect, so they are Accesses: made once, in order, even when the value goes to XZR.

// The precision in bits 23..22: single (0) and double (1). Half precision (3) is ARMv8.2 and 2 is
// not allocated: both undefined on the A57.
inline std::optional<bool> FpDouble(std::uint32_t word) {
    switch ((word >> 22) & 3) {
        case 0:
            return false;
        case 1:
            return true;
        default:
            return std::nullopt;
    }
}

inline unsigned FpBytes(bool dbl) { return dbl ? 8 : 4; }

// The scalar in the low `bytes` of Vn, and Vd written with one (the rest cleared).
template <class B>
auto ReadScalar(B& b, unsigned n, unsigned bytes) {
    return b.Call(BIWA_SEM(sem_scalar), b.ReadV(n), bytes);
}
template <class B, class Value>
void WriteScalar(B& b, unsigned d, unsigned bytes, const Value& bits) {
    b.WriteV(d, b.Call(BIWA_SEM(sem_from_scalar), bits, bytes));
}

// FMOV (general): between a general register and S, D or the upper half of V (type 2, rmode 1).
template <class B>
Lowered FpMoveGeneral(B& b, std::uint32_t word) {
    const bool sf = (word >> 31) != 0;
    const unsigned type = (word >> 22) & 3;
    const unsigned rmode = (word >> 19) & 3;
    const bool to_vector = ((word >> 16) & 1) != 0;
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;
    const bool single = !sf && type == 0 && rmode == 0;
    const bool dbl = sf && type == 1 && rmode == 0;
    const bool upper = sf && type == 2 && rmode == 1;
    if (!single && !dbl && !upper) {
        return Lowered::kUndefined;  // the half-precision forms are ARMv8.2
    }
    const unsigned bytes = single ? 4 : 8;
    if (!upper) {
        if (to_vector) {
            WriteScalar(b, d, bytes, b.ReadX(n));
        } else {
            b.WriteX(d, ReadScalar(b, n, bytes));
        }
    } else if (to_vector) {
        const auto value = b.ReadX(n);
        b.WriteV(d, b.Call(BIWA_SEM(sem_set_upper), b.ReadV(d), value));
    } else {
        b.WriteX(d, b.Call(BIWA_SEM(sem_upper), b.ReadV(n)));
    }
    return Lowered::kDone;
}

// FCVT between single, double and half precision: the source type in bits 23..22, the destination
// in bits 16..15 (0 single, 1 double, 3 half).
template <class B>
Lowered FpConvertPrecision(B& b, std::uint32_t word) {
    const unsigned from = (word >> 22) & 3;
    const unsigned to = (word >> 15) & 3;
    if (from == to || from == 2 || to == 2) {
        return Lowered::kUndefined;
    }
    const unsigned from_bytes = from == 3 ? 2 : FpBytes(from == 1);
    const unsigned to_bytes = to == 3 ? 2 : FpBytes(to == 1);
    const auto x = ReadScalar(b, (word >> 5) & 31, from_bytes);
    if (from == 3) {
        WriteScalar(b, word & 31, to_bytes, b.Access(BIWA_SEM(sem_fp_from_half), kState, to == 1, x));
    } else if (to == 3) {
        WriteScalar(b, word & 31, to_bytes, b.Access(BIWA_SEM(sem_fp_to_half), kState, from == 1, x));
    } else {
        WriteScalar(b, word & 31, to_bytes, b.Access(BIWA_SEM(sem_fp_convert), kState, from == 1, x));
    }
    return Lowered::kDone;
}

// Conversions between FP and integer or fixed point (sf in bit 31; for the fixed-point forms the
// scale in bits 15..10, fbits = 64 - scale, at most 32 for W).
template <class B>
Lowered FpConvertInteger(B& b, Op op, std::uint32_t word) {
    const std::optional<bool> precision = FpDouble(word);
    if (!precision) {
        return Lowered::kUndefined;  // half precision is ARMv8.2
    }
    const bool dbl = *precision;
    const bool sf = (word >> 31) != 0;
    const unsigned bits = sf ? 64 : 32;
    const bool fixed = op == Op::SCVTF_float_fix || op == Op::UCVTF_float_fix || op == Op::FCVTZS_float_fix ||
                       op == Op::FCVTZU_float_fix;
    const unsigned scale = (word >> 10) & 63;
    if (fixed && !sf && scale < 32) {
        return Lowered::kUndefined;
    }
    const unsigned fbits = fixed ? 64 - scale : 0;
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;
    if (op == Op::SCVTF_float_int || op == Op::UCVTF_float_int || op == Op::SCVTF_float_fix ||
        op == Op::UCVTF_float_fix) {
        const bool is_unsigned = op == Op::UCVTF_float_int || op == Op::UCVTF_float_fix;
        WriteScalar(b, d, FpBytes(dbl), b.Access(BIWA_SEM(sem_int_to_fp), dbl, b.ReadX(n), bits, is_unsigned, fbits));
        return Lowered::kDone;
    }
    unsigned rounding = SEM_ROUND_ZERO;
    bool is_unsigned = false;
    switch (op) {
        case Op::FCVTNS_float:
        case Op::FCVTNU_float:
            rounding = SEM_ROUND_NEAREST;
            is_unsigned = op == Op::FCVTNU_float;
            break;
        case Op::FCVTAS_float:
        case Op::FCVTAU_float:
            rounding = SEM_ROUND_AWAY;
            is_unsigned = op == Op::FCVTAU_float;
            break;
        case Op::FCVTPS_float:
        case Op::FCVTPU_float:
            rounding = SEM_ROUND_UP;
            is_unsigned = op == Op::FCVTPU_float;
            break;
        case Op::FCVTMS_float:
        case Op::FCVTMU_float:
            rounding = SEM_ROUND_DOWN;
            is_unsigned = op == Op::FCVTMU_float;
            break;
        default:  // FCVTZS, FCVTZU (integer and fixed-point)
            is_unsigned = op == Op::FCVTZU_float_int || op == Op::FCVTZU_float_fix;
            break;
    }
    const auto x = ReadScalar(b, n, FpBytes(dbl));
    b.WriteX(d, b.Access(BIWA_SEM(sem_fp_to_int), kState, dbl, x, fbits, rounding, bits, is_unsigned));
    return Lowered::kDone;
}

// The other scalar FP forms: moves, compares, arithmetic, rounding, min / max, fused multiply-add.
template <class B>
Lowered FloatingPoint(B& b, Op op, std::uint32_t word) {
    const std::optional<bool> precision = FpDouble(word);
    if (!precision) {
        return Lowered::kUndefined;
    }
    const bool dbl = *precision;
    const unsigned bytes = FpBytes(dbl);
    const unsigned d = word & 31;
    const unsigned n = (word >> 5) & 31;
    const unsigned m = (word >> 16) & 31;
    switch (op) {
        case Op::FMOV_float:
            WriteScalar(b, d, bytes, ReadScalar(b, n, bytes));
            break;
        case Op::FABS_float:
            WriteScalar(b, d, bytes, b.Call(BIWA_SEM(sem_fabs), dbl, ReadScalar(b, n, bytes)));
            break;
        case Op::FNEG_float:
            WriteScalar(b, d, bytes, b.Call(BIWA_SEM(sem_fneg), dbl, ReadScalar(b, n, bytes)));
            break;
        case Op::FMOV_float_imm:
            WriteScalar(b, d, bytes, b.Const(sem_fp_expand_imm(dbl, (word >> 13) & 0xFF)));
            break;
        case Op::FCSEL_float: {
            const auto a = ReadScalar(b, n, bytes);
            const auto c = ReadScalar(b, m, bytes);
            WriteScalar(b, d, bytes, b.Call(BIWA_SEM(sem_csel), true, 0u, a, c, b.ReadFlags(), (word >> 12) & 15u));
            break;
        }
        case Op::FCMP_float:
        case Op::FCMPE_float: {
            const auto a = ReadScalar(b, n, bytes);
            if (((word >> 3) & 1) != 0) {  // with #0.0
                b.WriteFlags(b.Access(BIWA_SEM(sem_fcmp), kState, dbl, a, std::uint64_t{0}, op == Op::FCMPE_float));
            } else {
                b.WriteFlags(
                    b.Access(BIWA_SEM(sem_fcmp), kState, dbl, a, ReadScalar(b, m, bytes), op == Op::FCMPE_float));
            }
            break;
        }
        case Op::FCCMP_float:
        case Op::FCCMPE_float: {
            const auto a = ReadScalar(b, n, bytes);
            const auto c = ReadScalar(b, m, bytes);
            b.WriteFlags(b.Access(BIWA_SEM(sem_fccmp), kState, dbl, a, c, op == Op::FCCMPE_float, b.ReadFlags(),
                                  (word >> 12) & 15u, word & 15u));
            break;
        }
        case Op::FADD_float:
        case Op::FSUB_float:
        case Op::FMUL_float:
        case Op::FDIV_float:
        case Op::FNMUL_float: {
            const unsigned kind = op == Op::FADD_float   ? SEM_FP_ADD
                                  : op == Op::FSUB_float ? SEM_FP_SUB
                                  : op == Op::FDIV_float ? SEM_FP_DIV
                                                         : SEM_FP_MUL;
            const auto a = ReadScalar(b, n, bytes);
            const auto c = ReadScalar(b, m, bytes);
            const auto result = b.Access(BIWA_SEM(sem_fp_binary), kState, dbl, kind, a, c);
            if (op == Op::FNMUL_float) {
                WriteScalar(b, d, bytes, b.Call(BIWA_SEM(sem_fneg), dbl, result));  // after the multiply
            } else {
                WriteScalar(b, d, bytes, result);
            }
            break;
        }
        case Op::FSQRT_float:
            WriteScalar(b, d, bytes, b.Access(BIWA_SEM(sem_fp_sqrt), kState, dbl, ReadScalar(b, n, bytes)));
            break;
        case Op::FRINTI_float:  // the rounding mode FPCR holds when it runs
            WriteScalar(b, d, bytes,
                        b.Access(BIWA_SEM(sem_fp_round_int), kState, dbl, ReadScalar(b, n, bytes),
                                 b.Call(BIWA_SEM(sem_fp_rounding), kState), false));
            break;
        case Op::FRINTN_float:
        case Op::FRINTP_float:
        case Op::FRINTM_float:
        case Op::FRINTZ_float:
        case Op::FRINTA_float:
        case Op::FRINTX_float: {
            const unsigned rounding = op == Op::FRINTN_float   ? SEM_ROUND_NEAREST
                                      : op == Op::FRINTP_float ? SEM_ROUND_UP
                                      : op == Op::FRINTM_float ? SEM_ROUND_DOWN
                                      : op == Op::FRINTZ_float ? SEM_ROUND_ZERO
                                      : op == Op::FRINTA_float ? SEM_ROUND_AWAY
                                                               : SEM_ROUND_NEAREST;  // FRINTX: FPCR's, below
            const auto x = ReadScalar(b, n, bytes);
            if (op == Op::FRINTX_float) {
                WriteScalar(b, d, bytes,
                            b.Access(BIWA_SEM(sem_fp_round_int), kState, dbl, x,
                                     b.Call(BIWA_SEM(sem_fp_rounding), kState), true));
            } else {
                WriteScalar(b, d, bytes, b.Access(BIWA_SEM(sem_fp_round_int), kState, dbl, x, rounding, false));
            }
            break;
        }
        case Op::FMAX_float:
        case Op::FMIN_float:
        case Op::FMAXNM_float:
        case Op::FMINNM_float: {
            const bool max = op == Op::FMAX_float || op == Op::FMAXNM_float;
            const bool number = op == Op::FMAXNM_float || op == Op::FMINNM_float;
            const auto a = ReadScalar(b, n, bytes);
            const auto c = ReadScalar(b, m, bytes);
            WriteScalar(b, d, bytes, b.Access(BIWA_SEM(sem_fp_max), kState, dbl, a, c, max, number));
            break;
        }
        case Op::FMADD_float:
        case Op::FMSUB_float:
        case Op::FNMADD_float:
        case Op::FNMSUB_float: {
            // FMSUB: a - n * m; FNMADD: -a - n * m; FNMSUB: -a + n * m. The negations come before
            // the operation, so a NaN operand keeps its flipped sign.
            const bool negate_product = op == Op::FMSUB_float || op == Op::FNMADD_float;
            const bool negate_addend = op == Op::FNMADD_float || op == Op::FNMSUB_float;
            auto addend = ReadScalar(b, (word >> 10) & 31, bytes);
            auto a = ReadScalar(b, n, bytes);
            const auto c = ReadScalar(b, m, bytes);
            if (negate_addend) {
                addend = b.Call(BIWA_SEM(sem_fneg), dbl, addend);
            }
            if (negate_product) {
                a = b.Call(BIWA_SEM(sem_fneg), dbl, a);
            }
            WriteScalar(b, d, bytes, b.Access(BIWA_SEM(sem_fp_muladd), kState, dbl, addend, a, c));
            break;
        }
        default:
            return Lowered::kOther;
    }
    return Lowered::kDone;
}

// ---- Advanced SIMD: copies, permutes, immediates and bitwise forms ----

// The element size (log2 of bytes) and index an imm5 field names: its lowest set bit gives the
// size; none in the low four bits is reserved.
struct Imm5 {
    unsigned size;
    unsigned index;
};

inline std::optional<Imm5> DecodeImm5(std::uint32_t imm5) {
    if ((imm5 & 15) == 0) {
        return std::nullopt;
    }
    const auto size = static_cast<unsigned>(__builtin_ctz(imm5));
    return Imm5{size, imm5 >> (size + 1)};
}

// Vd as an operand when the form keeps or combines its old value, a zero vector when it does not
// (so that no form reads a register it only writes).
template <class B>
auto OldV(B& b, bool reads, unsigned d) {
    return reads ? b.ReadV(d) : b.Call(BIWA_SEM(sem_vzero));
}

// DUP, SMOV, UMOV, INS.
template <class B>
Lowered SimdCopy(B& b, Op op, std::uint32_t word) {
    const bool q = ((word >> 30) & 1) != 0;
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;
    const std::optional<Imm5> imm5 = DecodeImm5((word >> 16) & 31);
    if (!imm5) {
        return Lowered::kUndefined;
    }
    const unsigned size = imm5->size;
    const unsigned esize = 1u << size;
    switch (op) {
        case Op::DUP_elt_1:
            b.WriteV(d, b.Call(BIWA_SEM(sem_dup_element), false, true, esize, b.ReadV(n), imm5->index));
            break;
        case Op::DUP_elt_2:
            if (size == 3 && !q) {
                return Lowered::kUndefined;
            }
            b.WriteV(d, b.Call(BIWA_SEM(sem_dup_element), q, false, esize, b.ReadV(n), imm5->index));
            break;
        case Op::DUP_gen:
            if (size == 3 && !q) {
                return Lowered::kUndefined;
            }
            b.WriteV(d, b.Call(BIWA_SEM(sem_dup_general), q, esize, b.ReadX(n)));
            break;
        case Op::SMOV:
            if (size > (q ? 2u : 1u)) {
                return Lowered::kUndefined;
            }
            b.WriteX(d, b.Call(BIWA_SEM(sem_smov), q, esize, b.ReadV(n), imm5->index));
            break;
        case Op::UMOV:
            if (q ? size != 3 : size > 2) {
                return Lowered::kUndefined;
            }
            b.WriteX(d, b.Call(BIWA_SEM(sem_element), b.ReadV(n), esize, imm5->index));
            break;
        case Op::INS_gen:
            b.WriteV(d, b.Call(BIWA_SEM(sem_ins), b.ReadV(d), esize, imm5->index, b.ReadX(n)));
            break;
        default: {  // INS (element): the source index in imm4
            const auto element = b.Call(BIWA_SEM(sem_element), b.ReadV(n), esize, ((word >> 11) & 15) >> size);
            b.WriteV(d, b.Call(BIWA_SEM(sem_ins), b.ReadV(d), esize, imm5->index, element));
            break;
        }
    }
    return Lowered::kDone;
}

// EXT, TBL, TBX, UZP1/2, TRN1/2, ZIP1/2.
template <class B>
Lowered SimdPermute(B& b, Op op, std::uint32_t word) {
    const bool q = ((word >> 30) & 1) != 0;
    const unsigned size = (word >> 22) & 3;
    const unsigned m = (word >> 16) & 31;
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;
    switch (op) {
        case Op::EXT: {
            const unsigned index = (word >> 11) & 15;
            if (!q && index > 7) {
                return Lowered::kUndefined;
            }
            b.WriteV(d, b.Call(BIWA_SEM(sem_ext), q, b.ReadV(n), b.ReadV(m), index));
            return Lowered::kDone;
        }
        case Op::TBL:
        case Op::TBX: {
            const unsigned regs = ((word >> 13) & 3) + 1;  // Vn and the ones after it, wrapping
            const bool tbx = op == Op::TBX;
            const auto table = ReadStructure(b, n, regs);
            b.WriteV(d, b.Call(BIWA_SEM(sem_tbl), q, tbx, table, regs, b.ReadV(m), OldV(b, tbx, d)));
            return Lowered::kDone;
        }
        default:
            break;
    }
    if (size == 3 && !q) {
        return Lowered::kUndefined;
    }
    const unsigned kind = op == Op::UZP1   ? SEM_UZP1
                          : op == Op::UZP2 ? SEM_UZP2
                          : op == Op::TRN1 ? SEM_TRN1
                          : op == Op::TRN2 ? SEM_TRN2
                          : op == Op::ZIP1 ? SEM_ZIP1
                                           : SEM_ZIP2;
    b.WriteV(d, b.Call(BIWA_SEM(sem_permute), kind, q, 1u << size, b.ReadV(n), b.ReadV(m)));
    return Lowered::kDone;
}

// MOVI, MVNI, ORR / BIC (immediate), FMOV (vector, immediate); the bitwise forms; REV, CNT, CLS,
// CLZ, NOT, RBIT.
template <class B>
Lowered SimdBitwise(B& b, Op op, std::uint32_t word) {
    const bool q = ((word >> 30) & 1) != 0;
    const unsigned size = (word >> 22) & 3;
    const unsigned m = (word >> 16) & 31;
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;
    switch (op) {
        case Op::MOVI:
        case Op::FMOV_2: {
            // MOVI's pattern also covers FMOV (vector, immediate): cmode 1111 (the decoder tries
            // MOVI first, as dynarmic does).
            const unsigned o = (word >> 29) & 1;
            const unsigned cmode = (word >> 12) & 15;
            if (cmode == 15 && o != 0 && !q) {
                return Lowered::kUndefined;  // FMOV (vector, double) needs Q
            }
            const unsigned imm8 = (((word >> 16) & 7) << 5) | ((word >> 5) & 31);
            const bool logical = (cmode & 1) != 0 && cmode < 12;  // ORR, BIC: Vd changed
            b.WriteV(d, b.Call(BIWA_SEM(sem_movi), q, o, cmode, imm8, OldV(b, logical, d)));
            return Lowered::kDone;
        }
        case Op::AND_asimd:
        case Op::BIC_asimd_reg:
        case Op::ORR_asimd_reg:
        case Op::ORN_asimd:
        case Op::EOR_asimd:
        case Op::BSL:
        case Op::BIT:
        case Op::BIF: {
            const unsigned kind = op == Op::AND_asimd       ? SEM_VAND
                                  : op == Op::BIC_asimd_reg ? SEM_VBIC
                                  : op == Op::ORR_asimd_reg ? SEM_VORR
                                  : op == Op::ORN_asimd     ? SEM_VORN
                                  : op == Op::EOR_asimd     ? SEM_VEOR
                                  : op == Op::BSL           ? SEM_VBSL
                                  : op == Op::BIT           ? SEM_VBIT
                                                            : SEM_VBIF;
            const bool selects = kind == SEM_VBSL || kind == SEM_VBIT || kind == SEM_VBIF;
            b.WriteV(d, b.Call(BIWA_SEM(sem_vlogic), kind, q, b.ReadV(n), b.ReadV(m), OldV(b, selects, d)));
            return Lowered::kDone;
        }
        case Op::NOT:
        case Op::RBIT_asimd:
            b.WriteV(d, b.Call(BIWA_SEM(sem_vbits), op == Op::NOT ? SEM_VNOT : SEM_VRBIT, q, 1u, b.ReadV(n)));
            return Lowered::kDone;
        case Op::CNT:
            if (size != 0) {
                return Lowered::kUndefined;
            }
            b.WriteV(d, b.Call(BIWA_SEM(sem_vbits), SEM_VCNT, q, 1u, b.ReadV(n)));
            return Lowered::kDone;
        case Op::CLS_asimd:
        case Op::CLZ_asimd:
            if (size == 3) {
                return Lowered::kUndefined;
            }
            b.WriteV(d,
                     b.Call(BIWA_SEM(sem_vbits), op == Op::CLS_asimd ? SEM_VCLS : SEM_VCLZ, q, 1u << size, b.ReadV(n)));
            return Lowered::kDone;
        default: {  // REV16, REV32, REV64: the container must be wider than the lanes
            const unsigned container = op == Op::REV16_asimd ? 2 : op == Op::REV32_asimd ? 4 : 8;
            if ((1u << size) >= container) {
                return Lowered::kUndefined;
            }
            b.WriteV(d, b.Call(BIWA_SEM(sem_vrev), q, 1u << size, container, b.ReadV(n)));
            return Lowered::kDone;
        }
    }
}

// ---- Advanced SIMD: integer arithmetic ----

// The integer three-same forms, vector (scalar false) and scalar: u is bit 29, the opcode bits
// 15..11. The cores that can saturate set FPSR.QC: Accesses, like the FP cores.
template <class B>
Lowered SimdIntThreeSame(B& b, std::uint32_t word, bool scalar) {
    const bool q = ((word >> 30) & 1) != 0;
    const bool u = ((word >> 29) & 1) != 0;
    const unsigned size = (word >> 22) & 3;
    const unsigned opcode = (word >> 11) & 31;
    bool allowed = true;
    if (scalar) {
        switch (opcode) {
            case 0x01:  // SQADD, UQADD
            case 0x05:  // SQSUB, UQSUB
            case 0x09:  // SQSHL, UQSHL
            case 0x0B:  // SQRSHL, UQRSHL
                break;
            case 0x16:  // SQDMULH, SQRDMULH
                allowed = size == 1 || size == 2;
                break;
            default:  // CMGT, CMGE, SSHL, SRSHL, ADD, SUB, CMTST, CMEQ: doublewords only
                allowed = size == 3;
                break;
        }
    } else {
        switch (opcode) {
            case 0x00:  // halving adds and subtracts
            case 0x02:
            case 0x04:
            case 0x0C:  // MAX, MIN, ABD, ABA
            case 0x0D:
            case 0x0E:
            case 0x0F:
            case 0x12:  // MLA, MLS
            case 0x14:  // MAXP, MINP
            case 0x15:
                allowed = size != 3;
                break;
            case 0x13:  // MUL; PMUL on bytes only
                allowed = u ? size == 0 : size != 3;
                break;
            case 0x16:
                allowed = size == 1 || size == 2;
                break;
            default:
                break;
        }
        allowed = allowed && (q || size != 3);
    }
    if (!allowed) {
        return Lowered::kUndefined;
    }
    const unsigned d = word & 31;
    const bool accumulates = opcode == 0x0F || opcode == 0x12;  // ABA, MLA, MLS
    const auto result = b.Access(BIWA_SEM(sem_simd_int3), kState, u, opcode, q, scalar, 1u << size,
                                 b.ReadV((word >> 5) & 31), b.ReadV((word >> 16) & 31), OldV(b, accumulates, d));
    b.WriteV(d, result);
    return Lowered::kDone;
}

// Integer two-register forms, vector and scalar: u is bit 29, the opcode bits 16..12.
template <class B>
Lowered SimdIntTwoReg(B& b, std::uint32_t word, bool scalar) {
    const bool q = ((word >> 30) & 1) != 0;
    const bool u = ((word >> 29) & 1) != 0;
    const unsigned size = (word >> 22) & 3;
    const unsigned opcode = (word >> 12) & 31;
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;
    const unsigned esize = 1u << size;
    switch (opcode) {
        case 0x02:  // SADDLP, UADDLP
        case 0x06:  // SADALP, UADALP
            if (size == 3) {
                return Lowered::kUndefined;
            }
            b.WriteV(d, b.Call(BIWA_SEM(sem_simd_addlp), u, opcode == 0x06, q, esize, b.ReadV(n),
                               OldV(b, opcode == 0x06, d)));
            return Lowered::kDone;
        case 0x12:    // XTN, SQXTUN
        case 0x14: {  // SQXTN, UQXTN
            if (size == 3 || (scalar && opcode == 0x12 && !u)) {
                return Lowered::kUndefined;
            }
            const unsigned kind = opcode == 0x12 ? (u ? SEM_SQXTUN : SEM_XTN) : (u ? SEM_UQXTN : SEM_SQXTN);
            const auto result = b.Access(BIWA_SEM(sem_simd_narrow), kState, kind, q, scalar, esize, b.ReadV(n),
                                         OldV(b, q && !scalar, d));
            b.WriteV(d, result);
            return Lowered::kDone;
        }
        case 0x13:  // SHLL
            if (size == 3) {
                return Lowered::kUndefined;
            }
            b.WriteV(d, b.Call(BIWA_SEM(sem_simd_shll), q, esize, b.ReadV(n)));
            return Lowered::kDone;
        default:
            break;
    }
    // SUQADD / USQADD and SQABS / SQNEG: any size; the compares with zero, ABS and NEG: doublewords
    // only as scalars.
    const bool any_size = opcode == 0x03 || opcode == 0x07;
    if (scalar ? !any_size && size != 3 : size == 3 && !q) {
        return Lowered::kUndefined;
    }
    const auto result =
        b.Access(BIWA_SEM(sem_simd_int2), kState, u, opcode, q, scalar, esize, b.ReadV(n), OldV(b, opcode == 0x03, d));
    b.WriteV(d, result);
    return Lowered::kDone;
}

// ADDV, SMAXV, UMAXV, SMINV, UMINV, SADDLV, UADDLV; ADDP (scalar).
template <class B>
Lowered SimdAcross(B& b, Op op, std::uint32_t word) {
    const bool q = ((word >> 30) & 1) != 0;
    const unsigned size = (word >> 22) & 3;
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;
    if (op == Op::ADDP_pair) {
        if (size != 3) {
            return Lowered::kUndefined;
        }
        b.WriteV(d, b.Call(BIWA_SEM(sem_simd_across), unsigned{SEM_ADDV}, true, 8u, b.ReadV(n)));
        return Lowered::kDone;
    }
    if (size == 3 || (size == 2 && !q)) {
        return Lowered::kUndefined;
    }
    const unsigned kind = op == Op::ADDV     ? SEM_ADDV
                          : op == Op::SMAXV  ? SEM_SMAXV
                          : op == Op::UMAXV  ? SEM_UMAXV
                          : op == Op::SMINV  ? SEM_SMINV
                          : op == Op::UMINV  ? SEM_UMINV
                          : op == Op::SADDLV ? SEM_SADDLV
                                             : SEM_UADDLV;
    b.WriteV(d, b.Call(BIWA_SEM(sem_simd_across), kind, q, 1u << size, b.ReadV(n)));
    return Lowered::kDone;
}

// Shifts by immediate, vector and scalar: the lane size from the highest set bit of immh
// (bits 22..19; none is reserved), the shift from immh:immb (bits 22..16), the opcode bits 15..11.
template <class B>
Lowered SimdShiftImmediate(B& b, std::uint32_t word, bool scalar) {
    const bool q = !scalar && ((word >> 30) & 1) != 0;
    const bool u = ((word >> 29) & 1) != 0;
    const unsigned immh = (word >> 19) & 15;
    const unsigned immhb = (word >> 16) & 127;
    const unsigned opcode = (word >> 11) & 31;
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;
    if (immh == 0) {
        return Lowered::kUndefined;
    }
    const unsigned size = 31u - static_cast<unsigned>(__builtin_clz(immh));
    const unsigned esize = 1u << size;
    const unsigned bits = 8 * esize;
    const unsigned right = 2 * bits - immhb;  // right shifts: 1..bits
    const unsigned left = immhb - bits;       // left shifts: 0..bits - 1
    switch (opcode) {
        case 0x10:    // SHRN / SQSHRUN
        case 0x11:    // RSHRN / SQRSHRUN
        case 0x12:    // SQSHRN / UQSHRN
        case 0x13: {  // SQRSHRN / UQRSHRN
            if (size == 3 || (scalar && opcode <= 0x11 && !u)) {
                return Lowered::kUndefined;
            }
            const auto result = b.Access(BIWA_SEM(sem_simd_shift_narrow), kState, u, opcode, q, scalar, esize, right,
                                         b.ReadV(n), OldV(b, q && !scalar, d));
            b.WriteV(d, result);
            return Lowered::kDone;
        }
        case 0x14:  // SSHLL, USHLL
            if (size == 3 || scalar) {
                return Lowered::kUndefined;
            }
            b.WriteV(d, b.Call(BIWA_SEM(sem_simd_shll_imm), u, q, esize, left, b.ReadV(n)));
            return Lowered::kDone;
        case 0x1C:  // SCVTF, UCVTF (fixed-point): their own forms
        case 0x1F:  // FCVTZS, FCVTZU (fixed-point)
            return Lowered::kOther;
        default:
            break;
    }
    // Same-size shifts: as scalars, only SQSHL / UQSHL / SQSHLU take sizes below 64 bits.
    const bool saturating_left = opcode == 0x0C || opcode == 0x0E;
    if (scalar ? !saturating_left && size != 3 : size == 3 && !q) {
        return Lowered::kUndefined;
    }
    if (opcode == 0x0C && !u) {
        return Lowered::kUndefined;
    }
    const bool left_shift = opcode == 0x0A || saturating_left;
    // SSRA / USRA / SRSRA / URSRA add to Vd; SRI and SLI keep some of its bits.
    const bool reads_d = opcode == 0x02 || opcode == 0x06 || opcode == 0x08 || (opcode == 0x0A && u);
    const auto result = b.Access(BIWA_SEM(sem_simd_shift_imm), kState, u, opcode, q, scalar, esize,
                                 left_shift ? left : right, b.ReadV(n), OldV(b, reads_d, d));
    b.WriteV(d, result);
    return Lowered::kDone;
}

// The element index and Vm of the by-element forms: halfwords take H:L:M and a 4-bit Rm, words
// H:L and M:Rm; other sizes are reserved for the integer forms.
struct ByElement {
    unsigned index;
    unsigned m;
};

inline std::optional<ByElement> DecodeByElement(std::uint32_t word) {
    const unsigned size = (word >> 22) & 3;
    const unsigned h = (word >> 11) & 1;
    const unsigned l = (word >> 21) & 1;
    const unsigned m_bit = (word >> 20) & 1;
    const unsigned rm = (word >> 16) & 15;
    switch (size) {
        case 1:
            return ByElement{(h << 2) | (l << 1) | m_bit, rm};
        case 2:
            return ByElement{(h << 1) | l, (m_bit << 4) | rm};
        default:
            return std::nullopt;
    }
}

inline bool IsScalarSimd(std::uint32_t word) { return (word >> 28) == 5 || (word >> 28) == 7; }  // 01x1 1110 / 1111

// Three-different (long, wide, narrowing) and the integer by-element forms.
template <class B>
Lowered SimdLong(B& b, std::uint32_t word) {
    const bool scalar = IsScalarSimd(word);
    const bool q = !scalar && ((word >> 30) & 1) != 0;
    const bool u = ((word >> 29) & 1) != 0;
    const unsigned size = (word >> 22) & 3;
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;
    const unsigned esize = 1u << size;
    const unsigned opcode = (word >> 12) & 15;
    if (((word >> 24) & 1) != 0) {  // by element
        const std::optional<ByElement> element = DecodeByElement(word);
        if (!element) {
            return Lowered::kUndefined;
        }
        const auto a = b.ReadV(n);
        const auto m = b.Call(BIWA_SEM(sem_broadcast), b.ReadV(element->m), element->index, esize);
        switch (opcode) {
            case 0x0:  // MLA (U = 1)
            case 0x4:  // MLS (U = 1)
                b.WriteV(d, b.Access(BIWA_SEM(sem_simd_int3), kState, opcode == 0x4, 0x12u, q, false, esize, a, m,
                                     b.ReadV(d)));
                return Lowered::kDone;
            case 0x8:  // MUL
                b.WriteV(d, b.Access(BIWA_SEM(sem_simd_int3), kState, false, 0x13u, q, false, esize, a, m,
                                     b.Call(BIWA_SEM(sem_vzero))));
                return Lowered::kDone;
            case 0xC:  // SQDMULH
            case 0xD:  // SQRDMULH
                b.WriteV(d, b.Access(BIWA_SEM(sem_simd_int3), kState, opcode == 0xD, 0x16u, q, scalar, esize, a, m,
                                     b.Call(BIWA_SEM(sem_vzero))));
                return Lowered::kDone;
            default: {  // SMLAL / UMLAL (2), SQDMLAL (3), SMLSL / UMLSL (6), SQDMLSL (7), SMULL / UMULL (A),
                        // SQDMULL (B)
                const unsigned kind = opcode == 0x2   ? 8
                                      : opcode == 0x3 ? 9
                                      : opcode == 0x6 ? 10
                                      : opcode == 0x7 ? 11
                                      : opcode == 0xA ? 12
                                                      : 13;
                b.WriteV(d, b.Access(BIWA_SEM(sem_simd_long), kState, u, kind, q, scalar, esize, a, m,
                                     OldV(b, kind < 12, d)));
                return Lowered::kDone;
            }
        }
    }
    const auto a = b.ReadV(n);
    const auto m = b.ReadV((word >> 16) & 31);
    if (opcode == 0xE) {  // PMULL: bytes, or doublewords with the crypto extension
        if (size == 1 || size == 2) {
            return Lowered::kUndefined;
        }
        b.WriteV(d, b.Call(BIWA_SEM(sem_pmull), q, esize, a, m));
        return Lowered::kDone;
    }
    const bool doubling = opcode == 0x9 || opcode == 0xB || opcode == 0xD;
    if (size == 3 || (doubling && size == 0)) {
        return Lowered::kUndefined;
    }
    // ABAL and the accumulating forms add to Vd; ADDHN2 / SUBHN2 keep its low half.
    const bool reads_d = opcode == 5 || (opcode >= 8 && opcode <= 11) || ((opcode == 4 || opcode == 6) && q);
    b.WriteV(d, b.Access(BIWA_SEM(sem_simd_long), kState, u, opcode, q, scalar, esize, a, m, OldV(b, reads_d, d)));
    return Lowered::kDone;
}

// ---- Advanced SIMD: floating point ----

// The three-same and pairwise FP forms: which operation, and whether it is pairwise.
struct FpThree {
    unsigned op = 0;
    bool pairwise = false;
};

inline std::optional<FpThree> FpThreeOf(Op op) {
    switch (op) {
        case Op::FADD_2:
            return FpThree{SEM_VF_ADD, false};
        case Op::FSUB_2:
            return FpThree{SEM_VF_SUB, false};
        case Op::FMUL_vec_2:
            return FpThree{SEM_VF_MUL, false};
        case Op::FDIV_2:
            return FpThree{SEM_VF_DIV, false};
        case Op::FMAX_2:
            return FpThree{SEM_VF_MAX, false};
        case Op::FMIN_2:
            return FpThree{SEM_VF_MIN, false};
        case Op::FMAXNM_2:
            return FpThree{SEM_VF_MAXNM, false};
        case Op::FMINNM_2:
            return FpThree{SEM_VF_MINNM, false};
        case Op::FMULX_vec_2:
        case Op::FMULX_vec_4:
            return FpThree{SEM_VF_MULX, false};
        case Op::FABD_2:
        case Op::FABD_4:
            return FpThree{SEM_VF_ABD, false};
        case Op::FRECPS_2:
        case Op::FRECPS_4:
            return FpThree{SEM_VF_RECPS, false};
        case Op::FRSQRTS_2:
        case Op::FRSQRTS_4:
            return FpThree{SEM_VF_RSQRTS, false};
        case Op::FCMEQ_reg_2:
        case Op::FCMEQ_reg_4:
            return FpThree{SEM_VF_CMEQ, false};
        case Op::FCMGE_reg_2:
        case Op::FCMGE_reg_4:
            return FpThree{SEM_VF_CMGE, false};
        case Op::FCMGT_reg_2:
        case Op::FCMGT_reg_4:
            return FpThree{SEM_VF_CMGT, false};
        case Op::FACGE_2:
        case Op::FACGE_4:
            return FpThree{SEM_VF_ACGE, false};
        case Op::FACGT_2:
        case Op::FACGT_4:
            return FpThree{SEM_VF_ACGT, false};
        case Op::FMLA_vec_2:
            return FpThree{SEM_VF_MLA, false};
        case Op::FMLS_vec_2:
            return FpThree{SEM_VF_MLS, false};
        case Op::FADDP_vec_2:
        case Op::FADDP_pair_2:
            return FpThree{SEM_VF_ADD, true};
        case Op::FMAXP_vec_2:
        case Op::FMAXP_pair_2:
        case Op::FMAXV_2:
            return FpThree{SEM_VF_MAX, true};
        case Op::FMINP_vec_2:
        case Op::FMINP_pair_2:
        case Op::FMINV_2:
            return FpThree{SEM_VF_MIN, true};
        case Op::FMAXNMP_vec_2:
        case Op::FMAXNMP_pair_2:
        case Op::FMAXNMV_2:
            return FpThree{SEM_VF_MAXNM, true};
        case Op::FMINNMP_vec_2:
        case Op::FMINNMP_pair_2:
        case Op::FMINNMV_2:
            return FpThree{SEM_VF_MINNM, true};
        default:
            return std::nullopt;
    }
}

// The FP two-register forms: operation and its parameters.
struct FpTwo {
    unsigned op;
    unsigned rounding = SEM_ROUND_NEAREST;
    bool is_unsigned = false;
    bool exact = false;
    bool current_rounding = false;
};

inline std::optional<FpTwo> FpTwoOf(Op op) {
    switch (op) {
        case Op::FABS_2:
            return FpTwo{SEM_VF1_ABS};
        case Op::FNEG_2:
            return FpTwo{SEM_VF1_NEG};
        case Op::FSQRT_2:
            return FpTwo{SEM_VF1_SQRT};
        case Op::FRECPE_2:
        case Op::FRECPE_4:
            return FpTwo{SEM_VF1_RECPE};
        case Op::FRSQRTE_2:
        case Op::FRSQRTE_4:
            return FpTwo{SEM_VF1_RSQRTE};
        case Op::FRECPX_2:
            return FpTwo{SEM_VF1_RECPX};
        case Op::FRINTN_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_NEAREST};
        case Op::FRINTM_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_DOWN};
        case Op::FRINTP_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_UP};
        case Op::FRINTZ_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_ZERO};
        case Op::FRINTA_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_AWAY};
        case Op::FRINTX_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_NEAREST, false, true, true};
        case Op::FRINTI_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_NEAREST, false, false, true};
        case Op::FCVTNS_2:
        case Op::FCVTNS_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_NEAREST};
        case Op::FCVTNU_2:
        case Op::FCVTNU_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_NEAREST, true};
        case Op::FCVTMS_2:
        case Op::FCVTMS_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_DOWN};
        case Op::FCVTMU_2:
        case Op::FCVTMU_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_DOWN, true};
        case Op::FCVTAS_2:
        case Op::FCVTAS_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_AWAY};
        case Op::FCVTAU_2:
        case Op::FCVTAU_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_AWAY, true};
        case Op::FCVTPS_2:
        case Op::FCVTPS_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_UP};
        case Op::FCVTPU_2:
        case Op::FCVTPU_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_UP, true};
        case Op::FCVTZS_int_2:
        case Op::FCVTZS_int_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_ZERO};
        case Op::FCVTZU_int_2:
        case Op::FCVTZU_int_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_ZERO, true};
        case Op::SCVTF_int_2:
        case Op::SCVTF_int_4:
            return FpTwo{SEM_VF1_FROM_INT};
        case Op::UCVTF_int_2:
        case Op::UCVTF_int_4:
            return FpTwo{SEM_VF1_FROM_INT, SEM_ROUND_NEAREST, true};
        case Op::FCMGT_zero_2:
        case Op::FCMGT_zero_4:
            return FpTwo{SEM_VF1_CMGT0};
        case Op::FCMGE_zero_2:
        case Op::FCMGE_zero_4:
            return FpTwo{SEM_VF1_CMGE0};
        case Op::FCMEQ_zero_2:
        case Op::FCMEQ_zero_4:
            return FpTwo{SEM_VF1_CMEQ0};
        case Op::FCMLE_2:
        case Op::FCMLE_4:
            return FpTwo{SEM_VF1_CMLE0};
        case Op::FCMLT_2:
        case Op::FCMLT_4:
            return FpTwo{SEM_VF1_CMLT0};
        case Op::URECPE:
            return FpTwo{SEM_VF1_URECPE};
        case Op::URSQRTE:
            return FpTwo{SEM_VF1_URSQRTE};
        default:
            return std::nullopt;
    }
}

template <class B>
Lowered SimdFloat(B& b, Op op, std::uint32_t word) {
    const bool scalar = IsScalarSimd(word);
    const bool q = !scalar && ((word >> 30) & 1) != 0;
    const bool dbl = ((word >> 22) & 1) != 0;
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;
    const bool narrowing = op == Op::FCVTL || op == Op::FCVTN || op == Op::FCVTXN_2;
    if (!scalar && !narrowing && dbl && !q) {
        return Lowered::kUndefined;  // 1D is not an FP arrangement
    }
    switch (op) {
        case Op::FMAXV_2:
        case Op::FMINV_2:
        case Op::FMAXNMV_2:
        case Op::FMINNMV_2:
            if (dbl || !q) {
                return Lowered::kUndefined;  // 4S only
            }
            b.WriteV(d, b.Access(BIWA_SEM(sem_simd_fp_reduce), kState, FpThreeOf(op).value_or(FpThree{}).op, false, 4u,
                                 b.ReadV(n)));
            return Lowered::kDone;
        case Op::FADDP_pair_2:
        case Op::FMAXP_pair_2:
        case Op::FMINP_pair_2:
        case Op::FMAXNMP_pair_2:
        case Op::FMINNMP_pair_2:
            b.WriteV(d, b.Access(BIWA_SEM(sem_simd_fp_reduce), kState, FpThreeOf(op).value_or(FpThree{}).op, dbl, 2u,
                                 b.ReadV(n)));
            return Lowered::kDone;
        case Op::FCVTL:
            b.WriteV(d, b.Access(BIWA_SEM(sem_simd_fcvtl), kState, q, dbl, b.ReadV(n)));
            return Lowered::kDone;
        case Op::FCVTN:
            b.WriteV(d, b.Access(BIWA_SEM(sem_simd_fcvtn), kState, q, false, dbl, false, b.ReadV(n), OldV(b, q, d)));
            return Lowered::kDone;
        case Op::FCVTXN_1:
        case Op::FCVTXN_2:
            if (!dbl) {
                return Lowered::kUndefined;
            }
            b.WriteV(d, b.Access(BIWA_SEM(sem_simd_fcvtn), kState, q, scalar, true, true, b.ReadV(n),
                                 OldV(b, q && !scalar, d)));
            return Lowered::kDone;
        case Op::FMLA_elt_2:
        case Op::FMLA_elt_4:
        case Op::FMLS_elt_2:
        case Op::FMLS_elt_4:
        case Op::FMUL_elt_2:
        case Op::FMUL_elt_4:
        case Op::FMULX_elt_2:
        case Op::FMULX_elt_4: {
            const unsigned h = (word >> 11) & 1;
            const unsigned l = (word >> 21) & 1;
            if (dbl && l != 0) {
                return Lowered::kUndefined;
            }
            const unsigned index = dbl ? h : (h << 1) | l;
            const unsigned kind = op == Op::FMLA_elt_2 || op == Op::FMLA_elt_4   ? SEM_VF_MLA
                                  : op == Op::FMLS_elt_2 || op == Op::FMLS_elt_4 ? SEM_VF_MLS
                                  : op == Op::FMUL_elt_2 || op == Op::FMUL_elt_4 ? SEM_VF_MUL
                                                                                 : SEM_VF_MULX;
            const auto a = b.ReadV(n);
            const auto m = b.Call(BIWA_SEM(sem_broadcast), b.ReadV((word >> 16) & 31), index, dbl ? 8u : 4u);
            const bool accumulates = kind == SEM_VF_MLA || kind == SEM_VF_MLS;
            b.WriteV(d, b.Access(BIWA_SEM(sem_simd_fp3), kState, kind, q, scalar, false, dbl, a, m,
                                 OldV(b, accumulates, d)));
            return Lowered::kDone;
        }
        default:
            break;
    }
    if (const std::optional<FpThree> three = FpThreeOf(op)) {
        const bool accumulates = three->op == SEM_VF_MLA || three->op == SEM_VF_MLS;
        b.WriteV(d, b.Access(BIWA_SEM(sem_simd_fp3), kState, three->op, q, scalar, three->pairwise, dbl, b.ReadV(n),
                             b.ReadV((word >> 16) & 31), OldV(b, accumulates, d)));
        return Lowered::kDone;
    }
    if (const std::optional<FpTwo> two = FpTwoOf(op)) {
        if ((two->op == SEM_VF1_URECPE || two->op == SEM_VF1_URSQRTE) && dbl) {
            return Lowered::kUndefined;
        }
        const auto a = b.ReadV(n);
        // FRINTI and FRINTX round as FPCR says when they run.
        const auto rounding =
            two->current_rounding ? b.Call(BIWA_SEM(sem_fp_rounding), kState) : b.Const(two->rounding);
        b.WriteV(d, b.Access(BIWA_SEM(sem_simd_fp1), kState, two->op, q, scalar, dbl, a, rounding, two->is_unsigned, 0u,
                             two->exact));
        return Lowered::kDone;
    }
    return Lowered::kOther;
}

// SCVTF, UCVTF, FCVTZS, FCVTZU (vector and scalar, fixed-point): immh 01xx for single precision,
// 1xxx for double; the rest is half precision (ARMv8.2) or reserved.
template <class B>
Lowered SimdFloatFixed(B& b, std::uint32_t word, bool scalar) {
    const bool q = !scalar && ((word >> 30) & 1) != 0;
    const bool u = ((word >> 29) & 1) != 0;
    const unsigned immh = (word >> 19) & 15;
    const unsigned immhb = (word >> 16) & 127;
    const bool to_fp = ((word >> 11) & 31) == 0x1C;
    if (immh < 4) {
        return Lowered::kUndefined;
    }
    const bool dbl = immh >= 8;
    if (!scalar && dbl && !q) {
        return Lowered::kUndefined;
    }
    const unsigned fbits = (dbl ? 128 : 64) - immhb;
    b.WriteV(word & 31, b.Access(BIWA_SEM(sem_simd_fp1), kState, to_fp ? SEM_VF1_FROM_INT : SEM_VF1_TO_INT, q, scalar,
                                 dbl, b.ReadV((word >> 5) & 31), unsigned{SEM_ROUND_ZERO}, u, fbits, false));
    return Lowered::kDone;
}

// ---- Crypto extension: AES, SHA-1, SHA-256 (the A57 has it) ----

template <class B>
Lowered Crypto(B& b, Op op, std::uint32_t word) {
    const unsigned m = (word >> 16) & 31;
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;
    switch (op) {
        case Op::AESE:
        case Op::AESD:
            b.WriteV(d, b.Call(BIWA_SEM(sem_aes_round), op == Op::AESD, b.ReadV(d), b.ReadV(n)));
            break;
        case Op::AESMC:
        case Op::AESIMC:
            b.WriteV(d, b.Call(BIWA_SEM(sem_aes_mix), op == Op::AESIMC, b.ReadV(n)));
            break;
        case Op::SHA1C:
        case Op::SHA1P:
        case Op::SHA1M: {
            const unsigned kind = op == Op::SHA1C ? SEM_SHA1C : op == Op::SHA1P ? SEM_SHA1P : SEM_SHA1M;
            b.WriteV(d, b.Call(BIWA_SEM(sem_sha1_hash), kind, b.ReadV(d), b.ReadV(n), b.ReadV(m)));
            break;
        }
        case Op::SHA1H:
            b.WriteV(d, b.Call(BIWA_SEM(sem_sha1h), b.ReadV(n)));
            break;
        case Op::SHA1SU0:
            b.WriteV(d, b.Call(BIWA_SEM(sem_sha1su0), b.ReadV(d), b.ReadV(n), b.ReadV(m)));
            break;
        case Op::SHA1SU1:
            b.WriteV(d, b.Call(BIWA_SEM(sem_sha1su1), b.ReadV(d), b.ReadV(n)));
            break;
        case Op::SHA256H:
        case Op::SHA256H2:
            b.WriteV(d, b.Call(BIWA_SEM(sem_sha256_hash), op == Op::SHA256H, b.ReadV(d), b.ReadV(n), b.ReadV(m)));
            break;
        case Op::SHA256SU0:
            b.WriteV(d, b.Call(BIWA_SEM(sem_sha256su0), b.ReadV(d), b.ReadV(n)));
            break;
        default:  // SHA256SU1
            b.WriteV(d, b.Call(BIWA_SEM(sem_sha256su1), b.ReadV(d), b.ReadV(n), b.ReadV(m)));
            break;
    }
    return Lowered::kDone;
}

// The AdvSIMD and crypto forms, by group; the later extensions' forms are undefined on the A57.
template <class B>
Lowered Simd(B& b, Op op, std::uint32_t word) {
    switch (op) {
        case Op::DUP_elt_1:
        case Op::DUP_elt_2:
        case Op::DUP_gen:
        case Op::SMOV:
        case Op::UMOV:
        case Op::INS_gen:
        case Op::INS_elt:
            return SimdCopy(b, op, word);
        case Op::EXT:
        case Op::TBL:
        case Op::TBX:
        case Op::UZP1:
        case Op::UZP2:
        case Op::TRN1:
        case Op::TRN2:
        case Op::ZIP1:
        case Op::ZIP2:
            return SimdPermute(b, op, word);
        case Op::MOVI:
        case Op::FMOV_2:
        case Op::AND_asimd:
        case Op::BIC_asimd_reg:
        case Op::ORR_asimd_reg:
        case Op::ORN_asimd:
        case Op::EOR_asimd:
        case Op::BSL:
        case Op::BIT:
        case Op::BIF:
        case Op::NOT:
        case Op::RBIT_asimd:
        case Op::CNT:
        case Op::CLS_asimd:
        case Op::CLZ_asimd:
        case Op::REV16_asimd:
        case Op::REV32_asimd:
        case Op::REV64_asimd:
            return SimdBitwise(b, op, word);
        case Op::SHADD:
        case Op::UHADD:
        case Op::SQADD_2:
        case Op::UQADD_2:
        case Op::SRHADD:
        case Op::URHADD:
        case Op::SHSUB:
        case Op::UHSUB:
        case Op::SQSUB_2:
        case Op::UQSUB_2:
        case Op::CMGT_reg_2:
        case Op::CMHI_2:
        case Op::CMGE_reg_2:
        case Op::CMHS_2:
        case Op::SSHL_2:
        case Op::USHL_2:
        case Op::SQSHL_reg_2:
        case Op::UQSHL_reg_2:
        case Op::SRSHL_2:
        case Op::URSHL_2:
        case Op::SQRSHL_2:
        case Op::UQRSHL_2:
        case Op::SMAX:
        case Op::UMAX:
        case Op::SMIN:
        case Op::UMIN:
        case Op::SABD:
        case Op::UABD:
        case Op::SABA:
        case Op::UABA:
        case Op::ADD_vector:
        case Op::SUB_2:
        case Op::CMTST_2:
        case Op::CMEQ_reg_2:
        case Op::MLA_vec:
        case Op::MLS_vec:
        case Op::MUL_vec:
        case Op::PMUL:
        case Op::SMAXP:
        case Op::UMAXP:
        case Op::SMINP:
        case Op::UMINP:
        case Op::SQDMULH_vec_2:
        case Op::SQRDMULH_vec_2:
        case Op::ADDP_vec:
            return SimdIntThreeSame(b, word, false);
        case Op::SQADD_1:
        case Op::UQADD_1:
        case Op::SQSUB_1:
        case Op::UQSUB_1:
        case Op::CMGT_reg_1:
        case Op::CMHI_1:
        case Op::CMGE_reg_1:
        case Op::CMHS_1:
        case Op::SSHL_1:
        case Op::USHL_1:
        case Op::SQSHL_reg_1:
        case Op::UQSHL_reg_1:
        case Op::SRSHL_1:
        case Op::URSHL_1:
        case Op::SQRSHL_1:
        case Op::UQRSHL_1:
        case Op::ADD_1:
        case Op::SUB_1:
        case Op::CMTST_1:
        case Op::CMEQ_reg_1:
        case Op::SQDMULH_vec_1:
        case Op::SQRDMULH_vec_1:
            return SimdIntThreeSame(b, word, true);
        case Op::SADDLP:
        case Op::UADDLP:
        case Op::SADALP:
        case Op::UADALP:
        case Op::SUQADD_2:
        case Op::USQADD_2:
        case Op::SQABS_2:
        case Op::SQNEG_2:
        case Op::CMGT_zero_2:
        case Op::CMGE_zero_2:
        case Op::CMEQ_zero_2:
        case Op::CMLE_2:
        case Op::CMLT_2:
        case Op::ABS_2:
        case Op::NEG_2:
        case Op::XTN:
        case Op::SQXTUN_2:
        case Op::SQXTN_2:
        case Op::UQXTN_2:
        case Op::SHLL:
            return SimdIntTwoReg(b, word, false);
        case Op::SUQADD_1:
        case Op::USQADD_1:
        case Op::SQABS_1:
        case Op::SQNEG_1:
        case Op::CMGT_zero_1:
        case Op::CMGE_zero_1:
        case Op::CMEQ_zero_1:
        case Op::CMLE_1:
        case Op::CMLT_1:
        case Op::ABS_1:
        case Op::NEG_1:
        case Op::SQXTUN_1:
        case Op::SQXTN_1:
        case Op::UQXTN_1:
            return SimdIntTwoReg(b, word, true);
        case Op::ADDV:
        case Op::SMAXV:
        case Op::UMAXV:
        case Op::SMINV:
        case Op::UMINV:
        case Op::SADDLV:
        case Op::UADDLV:
        case Op::ADDP_pair:
            return SimdAcross(b, op, word);
        case Op::SSHR_2:
        case Op::SSRA_2:
        case Op::SRSHR_2:
        case Op::SRSRA_2:
        case Op::SHL_2:
        case Op::SQSHL_imm_2:
        case Op::SHRN:
        case Op::RSHRN:
        case Op::SQSHRN_2:
        case Op::SQRSHRN_2:
        case Op::SSHLL:
        case Op::USHR_2:
        case Op::USRA_2:
        case Op::URSHR_2:
        case Op::URSRA_2:
        case Op::SRI_2:
        case Op::SLI_2:
        case Op::SQSHLU_2:
        case Op::UQSHL_imm_2:
        case Op::SQSHRUN_2:
        case Op::SQRSHRUN_2:
        case Op::UQSHRN_2:
        case Op::UQRSHRN_2:
        case Op::USHLL:
            return SimdShiftImmediate(b, word, false);
        case Op::SSHR_1:
        case Op::SSRA_1:
        case Op::SRSHR_1:
        case Op::SRSRA_1:
        case Op::SHL_1:
        case Op::SQSHL_imm_1:
        case Op::SQSHRN_1:
        case Op::SQRSHRN_1:
        case Op::USHR_1:
        case Op::USRA_1:
        case Op::URSHR_1:
        case Op::URSRA_1:
        case Op::SRI_1:
        case Op::SLI_1:
        case Op::SQSHLU_1:
        case Op::UQSHL_imm_1:
        case Op::SQSHRUN_1:
        case Op::SQRSHRUN_1:
        case Op::UQSHRN_1:
        case Op::UQRSHRN_1:
            return SimdShiftImmediate(b, word, true);
        case Op::SADDL:
        case Op::SADDW:
        case Op::SSUBL:
        case Op::SSUBW:
        case Op::ADDHN:
        case Op::SABAL:
        case Op::SUBHN:
        case Op::SABDL:
        case Op::SMLAL_vec:
        case Op::SMLSL_vec:
        case Op::SMULL_vec:
        case Op::PMULL:
        case Op::UADDL:
        case Op::UADDW:
        case Op::USUBL:
        case Op::USUBW:
        case Op::RADDHN:
        case Op::UABAL:
        case Op::RSUBHN:
        case Op::UABDL:
        case Op::UMLAL_vec:
        case Op::UMLSL_vec:
        case Op::UMULL_vec:
        case Op::SQDMULL_vec_2:
        case Op::SQDMLAL_vec_2:
        case Op::SQDMLSL_vec_2:
        case Op::SQDMULL_vec_1:
        case Op::SQDMLAL_vec_1:
        case Op::SQDMLSL_vec_1:
        case Op::SMLAL_elt:
        case Op::SMLSL_elt:
        case Op::MUL_elt:
        case Op::SMULL_elt:
        case Op::SQDMULL_elt_2:
        case Op::SQDMULH_elt_2:
        case Op::SQRDMULH_elt_2:
        case Op::MLA_elt:
        case Op::UMLAL_elt:
        case Op::MLS_elt:
        case Op::UMLSL_elt:
        case Op::UMULL_elt:
        case Op::SQDMLAL_elt_2:
        case Op::SQDMLSL_elt_2:
        case Op::SQDMLAL_elt_1:
        case Op::SQDMLSL_elt_1:
        case Op::SQDMULL_elt_1:
        case Op::SQDMULH_elt_1:
        case Op::SQRDMULH_elt_1:
            return SimdLong(b, word);
        case Op::FADD_2:
        case Op::FSUB_2:
        case Op::FMUL_vec_2:
        case Op::FDIV_2:
        case Op::FMAX_2:
        case Op::FMIN_2:
        case Op::FMAXNM_2:
        case Op::FMINNM_2:
        case Op::FMULX_vec_2:
        case Op::FMULX_vec_4:
        case Op::FABD_2:
        case Op::FABD_4:
        case Op::FRECPS_2:
        case Op::FRECPS_4:
        case Op::FRSQRTS_2:
        case Op::FRSQRTS_4:
        case Op::FCMEQ_reg_2:
        case Op::FCMEQ_reg_4:
        case Op::FCMGE_reg_2:
        case Op::FCMGE_reg_4:
        case Op::FCMGT_reg_2:
        case Op::FCMGT_reg_4:
        case Op::FACGE_2:
        case Op::FACGE_4:
        case Op::FACGT_2:
        case Op::FACGT_4:
        case Op::FMLA_vec_2:
        case Op::FMLS_vec_2:
        case Op::FADDP_vec_2:
        case Op::FADDP_pair_2:
        case Op::FMAXP_vec_2:
        case Op::FMAXP_pair_2:
        case Op::FMAXV_2:
        case Op::FMINP_vec_2:
        case Op::FMINP_pair_2:
        case Op::FMINV_2:
        case Op::FMAXNMP_vec_2:
        case Op::FMAXNMP_pair_2:
        case Op::FMAXNMV_2:
        case Op::FMINNMP_vec_2:
        case Op::FMINNMP_pair_2:
        case Op::FMINNMV_2:
        case Op::FABS_2:
        case Op::FNEG_2:
        case Op::FSQRT_2:
        case Op::FRECPE_2:
        case Op::FRECPE_4:
        case Op::FRSQRTE_2:
        case Op::FRSQRTE_4:
        case Op::FRECPX_2:
        case Op::FRINTN_2:
        case Op::FRINTM_2:
        case Op::FRINTP_2:
        case Op::FRINTZ_2:
        case Op::FRINTA_2:
        case Op::FRINTX_2:
        case Op::FRINTI_2:
        case Op::FCVTNS_2:
        case Op::FCVTNS_4:
        case Op::FCVTNU_2:
        case Op::FCVTNU_4:
        case Op::FCVTMS_2:
        case Op::FCVTMS_4:
        case Op::FCVTMU_2:
        case Op::FCVTMU_4:
        case Op::FCVTAS_2:
        case Op::FCVTAS_4:
        case Op::FCVTAU_2:
        case Op::FCVTAU_4:
        case Op::FCVTPS_2:
        case Op::FCVTPS_4:
        case Op::FCVTPU_2:
        case Op::FCVTPU_4:
        case Op::FCVTZS_int_2:
        case Op::FCVTZS_int_4:
        case Op::FCVTZU_int_2:
        case Op::FCVTZU_int_4:
        case Op::SCVTF_int_2:
        case Op::SCVTF_int_4:
        case Op::UCVTF_int_2:
        case Op::UCVTF_int_4:
        case Op::FCMGT_zero_2:
        case Op::FCMGT_zero_4:
        case Op::FCMGE_zero_2:
        case Op::FCMGE_zero_4:
        case Op::FCMEQ_zero_2:
        case Op::FCMEQ_zero_4:
        case Op::FCMLE_2:
        case Op::FCMLE_4:
        case Op::FCMLT_2:
        case Op::FCMLT_4:
        case Op::URECPE:
        case Op::URSQRTE:
        case Op::FCVTL:
        case Op::FCVTN:
        case Op::FCVTXN_1:
        case Op::FCVTXN_2:
        case Op::FMLA_elt_2:
        case Op::FMLA_elt_4:
        case Op::FMLS_elt_2:
        case Op::FMLS_elt_4:
        case Op::FMUL_elt_2:
        case Op::FMUL_elt_4:
        case Op::FMULX_elt_2:
        case Op::FMULX_elt_4:
            return SimdFloat(b, op, word);
        case Op::SCVTF_fix_2:
        case Op::UCVTF_fix_2:
        case Op::FCVTZS_fix_2:
        case Op::FCVTZU_fix_2:
            return SimdFloatFixed(b, word, false);
        case Op::SCVTF_fix_1:
        case Op::UCVTF_fix_1:
        case Op::FCVTZS_fix_1:
        case Op::FCVTZU_fix_1:
            return SimdFloatFixed(b, word, true);
        case Op::AESE:
        case Op::AESD:
        case Op::AESMC:
        case Op::AESIMC:
        case Op::SHA1C:
        case Op::SHA1P:
        case Op::SHA1M:
        case Op::SHA1H:
        case Op::SHA1SU0:
        case Op::SHA1SU1:
        case Op::SHA256H:
        case Op::SHA256H2:
        case Op::SHA256SU0:
        case Op::SHA256SU1:
            return Crypto(b, op, word);
        case Op::FCMEQ_reg_1:
        case Op::FRECPS_1:
        case Op::FRSQRTS_1:
        case Op::FCMEQ_zero_1:
        case Op::FRECPE_1:
        case Op::FRECPX_1:
        case Op::FRSQRTE_1:
        case Op::FMLA_elt_1:
        case Op::FMLS_elt_1:
        case Op::FCMEQ_reg_3:
        case Op::FRECPS_3:
        case Op::FRSQRTS_3:
        case Op::FMLA_vec_1:
        case Op::FMLS_vec_1:
        case Op::FRINTN_1:
        case Op::FRINTM_1:
        case Op::FCMEQ_zero_3:
        case Op::FABS_1:
        case Op::FRINTP_1:
        case Op::FRINTZ_1:
        case Op::FRECPE_3:
        case Op::FRINTA_1:
        case Op::FRINTX_1:
        case Op::FNEG_1:
        case Op::FRINTI_1:
        case Op::FRSQRTE_3:
        case Op::FMLA_elt_3:
        case Op::FMLS_elt_3:
        case Op::FMOV_3:    // half precision (ARMv8.2), as the FP16 forms above
        case Op::SDOT_vec:  // ARMv8.2 and later: dot products, complex numbers, SHA-3, SHA-512, SM3, SM4
        case Op::UDOT_vec:
        case Op::SDOT_elt:
        case Op::UDOT_elt:
        case Op::FCMLA_vec:
        case Op::FCADD_vec:
        case Op::FCMLA_elt:
        case Op::EOR3:
        case Op::BCAX:
        case Op::RAX1:
        case Op::XAR:
        case Op::SHA512H:
        case Op::SHA512H2:
        case Op::SHA512SU0:
        case Op::SHA512SU1:
        case Op::SM3SS1:
        case Op::SM3TT1A:
        case Op::SM3TT1B:
        case Op::SM3TT2A:
        case Op::SM3TT2B:
        case Op::SM3PARTW1:
        case Op::SM3PARTW2:
        case Op::SM4E:
        case Op::SM4EKEY:
            return Lowered::kUndefined;
        default:
            return Lowered::kOther;
    }
}

template <class B>
Lowered LowerForm(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    switch (op) {
        case Op::FMOV_float_gen:
            return FpMoveGeneral(b, word);
        case Op::FCVT_float:
            return FpConvertPrecision(b, word);
        case Op::SCVTF_float_fix:
        case Op::UCVTF_float_fix:
        case Op::FCVTZS_float_fix:
        case Op::FCVTZU_float_fix:
        case Op::FCVTNS_float:
        case Op::FCVTNU_float:
        case Op::SCVTF_float_int:
        case Op::UCVTF_float_int:
        case Op::FCVTAS_float:
        case Op::FCVTAU_float:
        case Op::FCVTPS_float:
        case Op::FCVTPU_float:
        case Op::FCVTMS_float:
        case Op::FCVTMU_float:
        case Op::FCVTZS_float_int:
        case Op::FCVTZU_float_int:
            return FpConvertInteger(b, op, word);
        case Op::FMOV_float:
        case Op::FABS_float:
        case Op::FNEG_float:
        case Op::FMOV_float_imm:
        case Op::FCSEL_float:
        case Op::FCMP_float:
        case Op::FCMPE_float:
        case Op::FCCMP_float:
        case Op::FCCMPE_float:
        case Op::FADD_float:
        case Op::FSUB_float:
        case Op::FMUL_float:
        case Op::FDIV_float:
        case Op::FNMUL_float:
        case Op::FSQRT_float:
        case Op::FMAX_float:
        case Op::FMIN_float:
        case Op::FMAXNM_float:
        case Op::FMINNM_float:
        case Op::FMADD_float:
        case Op::FMSUB_float:
        case Op::FNMADD_float:
        case Op::FNMSUB_float:
        case Op::FRINTN_float:
        case Op::FRINTP_float:
        case Op::FRINTM_float:
        case Op::FRINTZ_float:
        case Op::FRINTA_float:
        case Op::FRINTX_float:
        case Op::FRINTI_float:
            return FloatingPoint(b, op, word);
        case Op::STx_mult_1:
        case Op::STx_mult_2:
        case Op::LDx_mult_1:
        case Op::LDx_mult_2:
            return StructureMultiple(b, word);
        case Op::ST1_sngl_1:
        case Op::ST1_sngl_2:
        case Op::ST2_sngl_1:
        case Op::ST2_sngl_2:
        case Op::ST3_sngl_1:
        case Op::ST3_sngl_2:
        case Op::ST4_sngl_1:
        case Op::ST4_sngl_2:
        case Op::LD1_sngl_1:
        case Op::LD1_sngl_2:
        case Op::LD2_sngl_1:
        case Op::LD2_sngl_2:
        case Op::LD3_sngl_1:
        case Op::LD3_sngl_2:
        case Op::LD4_sngl_1:
        case Op::LD4_sngl_2:
        case Op::LD1R_1:
        case Op::LD1R_2:
        case Op::LD2R_1:
        case Op::LD2R_2:
        case Op::LD3R_1:
        case Op::LD3R_2:
        case Op::LD4R_1:
        case Op::LD4R_2:
            return StructureSingle(b, word);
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
        default: {
            const Lowered simd = Simd(b, op, word);
            return simd == Lowered::kOther ? System(b, op, word) : simd;
        }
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
