// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// a64_lowered_gen <directory>: writes every lowered form, as random encodings and as variants with
// registers aliased (Rt = Rn, Rt2 = Rt, Rs = Rt, Rd = Rn, Rm = Rn), as one C function each, the
// way CallWriter writes lifted code; then random sequences of the forms that touch only registers
// (FP and saturating forms, MSR FPCR, MRS / MSR FPSR and the rest), as one function each, the way a
// block is written. Both again with the FP fast path (a64_fast.h), for the forms it changes, and
// with the registers in C locals (phase 2: CallWriter's `locals`), declared from the CPU state
// first and written back at every way out, around MSR FPCR too, as the emitter does. The
// differential test builds the files with the flags of lifted code and runs each function against
// the interpreter.

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <format>
#include <fstream>
#include <functional>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "a64/lowered_cases.h"
#include "biwa/a64/decoder.h"
#include "biwa/a64/lowering.h"

namespace {

using biwa::a64::Op;

constexpr int kRandomPerForm = 8;
constexpr unsigned kSequences = 400;
constexpr unsigned kFastSequences = 300;

// `word` with the field `letter` of its form set to `value`.
std::uint32_t WithField(Op op, std::uint32_t word, char letter, std::uint32_t value) {
    const std::string_view pattern = biwa::a64::Info(op).pattern;
    std::vector<unsigned> bits;  // the field's bit positions, most significant first
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] == letter) {
            bits.push_back(static_cast<unsigned>(31 - i));
        }
    }
    for (std::size_t i = 0; i < bits.size(); ++i) {
        const std::uint32_t bit = (value >> (bits.size() - 1 - i)) & 1;
        word = (word & ~(1u << bits[i])) | (bit << bits[i]);
    }
    return word;
}

bool HasField(Op op, char letter) { return biwa::a64::Info(op).pattern.contains(letter); }

// The counter reads the host's clock: the two runs could never agree.
bool ReadsTheCounter(Op op, std::uint32_t word) {
    const std::uint32_t reg = (word >> 5) & 0x7FFF;
    return op == Op::MRS && (reg == biwa::a64::lowering_detail::SystemRegisterId(3, 3, 14, 0, 1) ||
                             reg == biwa::a64::lowering_detail::SystemRegisterId(3, 3, 14, 0, 2));
}

// Whether lifted code for `text` touches only registers and the FP control registers: no memory,
// no branch, trap or counter.
bool RegistersOnly(std::string_view text) {
    static constexpr std::string_view kOthers[] = {
        "sem_load",  "sem_store",   "sem_dc_zva", "sem_misaligned",  "sem_exclusive",  "BIWA_JUMP",
        "BIWA_CALL", "BIWA_RETURN", "BIWA_SVC",   "BIWA_BREAKPOINT", "BIWA_ALIGNMENT", "BIWA_READ_CNTPCT"};
    return std::ranges::none_of(kOthers, [&](std::string_view other) { return text.contains(other); });
}

// Whether a core in `text` takes the CPU state (`c`) besides the register accessors.
bool TakesTheState(std::string_view text) {
    const auto count = [&](std::string_view what) {
        std::size_t n = 0;
        for (std::size_t at = text.find(what); at != std::string_view::npos; at = text.find(what, at + 1)) {
            ++n;
        }
        return n;
    };
    return count("(c, ") > count("sem_v(c, ") + count("sem_set_v(c, ") || text.contains("(c)");
}

// An instruction for a sequence: one of `forms` (FP and saturating forms, which take the CPU state,
// half the time), or an access to FPCR or FPSR, with its registers among the first eight so that
// the instructions depend on each other. Without `read_fpsr` no MRS FPSR (the fast path keeps
// FPSR's flags best effort).
std::uint32_t SequenceWord(const std::vector<std::uint32_t>& state_forms, const std::vector<std::uint32_t>& forms,
                           bool read_fpsr, std::mt19937_64& rng) {
    const std::uint32_t t = static_cast<std::uint32_t>(rng() % 8);
    switch (rng() % 20) {
        case 0:
        case 1:
            return 0xD51B4400 | t;  // msr fpcr, xt
        case 2:
            return read_fpsr ? 0xD53B4420 | t : 0xD51B4400 | t;  // mrs xt, fpsr
        case 3:
            return 0xD51B4420 | t;  // msr fpsr, xt
        default:
            break;
    }
    const std::vector<std::uint32_t>& pool = rng() % 2 == 0 ? state_forms : forms;
    std::uint32_t word = pool[rng() % pool.size()];
    const Op op = biwa::a64::Decode(word).value_or(Op::NOP);
    for (const char letter : {'d', 'n', 'm', 'a', 't'}) {
        if (HasField(op, letter)) {
            word = WithField(op, word, letter, static_cast<std::uint32_t>(rng() % 8));
        }
    }
    return word;
}

// A function of `writer`'s text with its registers in locals: declared from the CPU state, written
// back at its end and by the macros of the files with locals (BIWA_WRITE_BACK, BIWA_RELOAD), which
// it defines around itself. `after` comes after the text, before the write-back.
std::string LocalFunction(std::string_view comment, std::string_view name, const biwa::a64::CallWriter& writer,
                          std::string_view after) {
    using biwa::a64::CallWriter;
    const std::bitset<CallWriter::kRegisters> registers = writer.read_registers | writer.written_registers;
    return std::format(
        "/* {} */\n#define BIWA_WRITE_BACK() {}\n#define BIWA_RELOAD() {}\n"
        "static int {}(BiwaCpu* restrict c) {{\n{}{}{}BIWA_WRITE_BACK();\nreturn BIWA_CASE_OK;\n}}\n"
        "#undef BIWA_WRITE_BACK\n#undef BIWA_RELOAD\n\n",
        comment, CallWriter::WriteBack(registers), CallWriter::Reload(registers), name,
        CallWriter::Declarations(registers), writer.text, after);
}

int Generate(std::string_view directory) {
    std::mt19937_64 rng(std::hash<std::string_view>{}("a64_lowered_gen"));  // the same cases every build
    std::string functions;
    std::string table;
    unsigned count = 0;
    std::uniform_int_distribution<std::uint32_t> slot(0, 0x3FFF);
    std::vector<std::uint32_t> state_forms;  // register-only words, by whether they take the CPU state
    std::vector<std::uint32_t> forms;
    std::string fast_functions;
    std::string fast_table;
    unsigned fast_count = 0;
    // The cases with locals in two files: one would need about 4 GB to build with AddressSanitizer.
    std::array<std::string, 2> local_functions;
    std::array<std::string, 2> local_table;
    std::array<unsigned, 2> local_count{};
    for (std::size_t i = 0; i < biwa::a64::kOpCount; ++i) {
        const Op op = static_cast<Op>(i);
        const biwa::a64::OpInfo& info = biwa::a64::Info(op);
        std::set<std::uint32_t> words;
        for (int tries = 0; tries < 4000 && words.size() < kRandomPerForm; ++tries) {
            const std::uint32_t word = info.value | (static_cast<std::uint32_t>(rng()) & ~info.mask);
            if (biwa::a64::Decode(word) != op || ReadsTheCounter(op, word)) {
                continue;
            }
            biwa::a64::CallWriter probe;
            const biwa::a64::Lowered lowered = biwa::a64::Lower(probe, op, word, 0);
            if (lowered == biwa::a64::Lowered::kOther) {
                break;  // a form the layer does not lower: none of its encodings will be
            }
            if (lowered != biwa::a64::Lowered::kDone) {
                continue;
            }
            words.insert(word);
            const auto alias = [&](char to, char from) {
                if (HasField(op, to) && HasField(op, from)) {
                    words.insert(WithField(op, word, to, biwa::a64::Field(op, word, from)));
                }
            };
            if (words.size() <= 2) {  // aliased variants of the first two encodings
                alias('t', 'n');
                alias('u', 't');
                alias('s', 't');
                alias('d', 'n');
                alias('m', 'n');
            }
        }
        for (const std::uint32_t word : words) {
            if (biwa::a64::Decode(word) != op || ReadsTheCounter(op, word)) {
                continue;
            }
            // pc in the middle of the memory, so literal loads (within 1 MiB) stay inside it.
            const std::uint64_t pc = BIWA_CASE_MEMORY + BIWA_CASE_MEMORY_SIZE / 2 + 4 * std::uint64_t{slot(rng)};
            biwa::a64::CallWriter writer;
            if (biwa::a64::Lower(writer, op, word, pc) != biwa::a64::Lowered::kDone) {
                continue;
            }
            functions += std::format(
                "/* {} {:08x} */\nstatic int case{}(BiwaCpu* restrict c) {{\n{}c->pc += 4;\nreturn "
                "BIWA_CASE_OK;\n}}\n\n",
                info.id, word, count, writer.text);
            table += std::format("    {{{:#010x}u, {:#x}ull, case{}}},\n", word, pc, count);
            biwa::a64::CallWriter local;
            local.locals = true;
            (void)biwa::a64::Lower(local, op, word, pc);
            const unsigned half = count % 2;
            local_functions[half] += LocalFunction(std::format("{} {:08x}", info.id, word),
                                                   std::format("local_case{}", count), local, "c->pc += 4;\n");
            local_table[half] += std::format("    {{{:#010x}u, {:#x}ull, local_case{}}},\n", word, pc, count);
            ++local_count[half];
            ++count;
            biwa::a64::CallWriter fast;
            fast.fast_fp = true;
            (void)biwa::a64::Lower(fast, op, word, pc);
            if (fast.text != writer.text) {
                fast_functions += std::format(
                    "/* {} {:08x} */\nstatic int fast_case{}(BiwaCpu* restrict c) {{\n{}c->pc += 4;\nreturn "
                    "BIWA_CASE_OK;\n}}\n\n",
                    info.id, word, fast_count, fast.text);
                fast_table += std::format("    {{{:#010x}u, {:#x}ull, fast_case{}}},\n", word, pc, fast_count);
                ++fast_count;
            }
            if (RegistersOnly(writer.text)) {
                (TakesTheState(writer.text) ? state_forms : forms).push_back(word);
            }
        }
    }
    // The sequences: each instruction written after the one before, as in a block, one CallWriter
    // for all of them (its temporaries are unique in the whole text).
    // Each again with its registers in locals, into `local_out`.
    const auto write_sequences = [&](unsigned how_many, bool fast_fp, std::string& out, std::string& list_out,
                                     std::string& local_out, std::string& local_list_out) {
        const std::string_view prefix = fast_fp ? "fast_sequence" : "sequence";
        for (unsigned k = 0; k < how_many; ++k) {
            const std::uint64_t pc = BIWA_CASE_MEMORY + BIWA_CASE_MEMORY_SIZE / 2 + 4 * std::uint64_t{slot(rng)};
            biwa::a64::CallWriter writer;
            writer.fast_fp = fast_fp;
            biwa::a64::CallWriter local;
            local.fast_fp = fast_fp;
            local.locals = true;
            std::vector<std::uint32_t> words;
            while (words.size() < BIWA_SEQUENCE_LENGTH) {
                const std::uint32_t word = SequenceWord(state_forms, forms, !fast_fp, rng);
                const std::optional<Op> op = biwa::a64::Decode(word);
                biwa::a64::CallWriter probe;
                if (!op || biwa::a64::Lower(probe, *op, word, pc + 4 * words.size()) != biwa::a64::Lowered::kDone ||
                    !RegistersOnly(probe.text)) {
                    continue;
                }
                (void)biwa::a64::Lower(writer, *op, word, pc + 4 * words.size());
                writer.text += "c->pc += 4;\n";
                (void)biwa::a64::Lower(local, *op, word, pc + 4 * words.size());
                local.text += "c->pc += 4;\n";
                words.push_back(word);
            }
            out += std::format("static int {}{}(BiwaCpu* restrict c) {{\n{}return BIWA_CASE_OK;\n}}\n\n", prefix, k,
                               writer.text);
            std::string list;
            for (const std::uint32_t word : words) {
                list += std::format("{:#010x}u, ", word);
            }
            list_out += std::format("    {{{{{}}}, {:#x}ull, {}{}}},\n", list, pc, prefix, k);
            local_out +=
                LocalFunction(std::format("{} {}", prefix, k), std::format("local_{}{}", prefix, k), local, "");
            local_list_out += std::format("    {{{{{}}}, {:#x}ull, local_{}{}}},\n", list, pc, prefix, k);
        }
    };
    std::string sequence_functions;
    std::string sequences;
    std::string local_sequence_functions;
    std::string local_sequences;
    write_sequences(kSequences, false, sequence_functions, sequences, local_sequence_functions, local_sequences);
    std::string fast_sequence_functions;
    std::string fast_sequences;
    std::string local_fast_sequence_functions;
    std::string local_fast_sequences;
    write_sequences(kFastSequences, true, fast_sequence_functions, fast_sequences, local_fast_sequence_functions,
                    local_fast_sequences);
    // Eight files, so that each builds in reasonable time and memory (with sanitizers too).
    const auto write = [&](const char* name, bool fast_fp, const std::string& body, bool locals = false) {
        std::ofstream out(std::string(directory) + "/" + name, std::ios::binary);
        // With locals, the emitter's out-of-line call (biwa/a64/lifted.h), which Clang cannot see
        // through: the write-back before it and the reload after it then hold FP operations on
        // their side, which an inline FPCR write would not (the reload would be forwarded from
        // the store).
        const std::string_view set_fpcr = locals ? (fast_fp ? "biwa_write_fpcr_fast" : "biwa_write_fpcr")
                                                 : (fast_fp ? "sem_fast_set_fpcr" : "sem_set_fpcr");
        out << "/* Generated by a64_lowered_gen: lowered forms as lifted code writes them. */\n\n"
               "#include \"biwa/a64/a64_fast.h\"\n"
            << (locals ? "#include \"biwa/a64/lifted.h\"\n" : "") << "#include \"a64/lowered_cases.h\"\n\n";
        if (!locals) {
            out << "/* The emitter's operations, for one instruction at a time. */\n"
                   "#define BIWA_JUMP(t) do { c->pc = (t); return BIWA_CASE_OK; } while (0)\n"
                   "#define BIWA_JUMP_INDIRECT(t) BIWA_JUMP(t)\n"
                   "#define BIWA_CALL(t, next) BIWA_JUMP(t)\n"
                   "#define BIWA_CALL_INDIRECT(t, next) BIWA_JUMP(t)\n"
                   "#define BIWA_RETURN(t) BIWA_JUMP(t)\n"
                   "#define BIWA_SVC(imm) do { c->pc += 4; return BIWA_CASE_SUPERVISOR_CALL; } while (0)\n"
                   "#define BIWA_BREAKPOINT() return BIWA_CASE_BREAKPOINT\n"
                   "#define BIWA_ALIGNMENT_FAULT() return BIWA_CASE_ALIGNMENT_FAULT\n"
                << std::format("#define BIWA_WRITE_FPCR(v) {}(c, (v))\n", set_fpcr);
        } else {
            out << "/* The emitter's operations with the registers in locals: written back at every way out\n"
                   "   (each function defines BIWA_WRITE_BACK and BIWA_RELOAD), and around MSR FPCR, so no FP\n"
                   "   operation moves across it. */\n"
                   "#define BIWA_JUMP(t) do { c->pc = (t); BIWA_WRITE_BACK(); return BIWA_CASE_OK; } while (0)\n"
                   "#define BIWA_JUMP_INDIRECT(t) BIWA_JUMP(t)\n"
                   "#define BIWA_CALL(t, next) BIWA_JUMP(t)\n"
                   "#define BIWA_CALL_INDIRECT(t, next) BIWA_JUMP(t)\n"
                   "#define BIWA_RETURN(t) BIWA_JUMP(t)\n"
                   "#define BIWA_SVC(imm) \\\n"
                   "    do { c->pc += 4; BIWA_WRITE_BACK(); return BIWA_CASE_SUPERVISOR_CALL; } while (0)\n"
                   "#define BIWA_BREAKPOINT() do { BIWA_WRITE_BACK(); return BIWA_CASE_BREAKPOINT; } while (0)\n"
                   "#define BIWA_ALIGNMENT_FAULT() do { BIWA_WRITE_BACK(); return BIWA_CASE_ALIGNMENT_FAULT; } while "
                   "(0)\n"
                << std::format(
                       "#define BIWA_WRITE_FPCR(v) \\\n"
                       "    do {{ const uint64_t fpcr = (v); BIWA_WRITE_BACK(); {}(c, fpcr); BIWA_RELOAD(); }} while "
                       "(0)\n",
                       set_fpcr);
        }
        out << "#define BIWA_READ_FPSR() sem_get_fpsr(c)\n"
               "#define BIWA_WRITE_FPSR(v) sem_set_fpsr(c, (v))\n"
            << (fast_fp ? "/* The FP fast path: an FPCR write sets MXCSR's DAZ and FTZ too. */\n\n"
                        : "/* The FP control registers in the exact model (strict_fp). */\n\n")
            << body;
        return out.good();
    };
    const bool written =
        write("lowered_cases.c", false,
              functions + "const BiwaLoweredCase biwa_lowered_cases[] = {\n" + table +
                  std::format("}};\nconst unsigned biwa_lowered_case_count = {};\n", count)) &&
        write("lowered_sequences.c", false,
              sequence_functions + "const BiwaLoweredSequence biwa_lowered_sequences[] = {\n" + sequences +
                  std::format("}};\nconst unsigned biwa_lowered_sequence_count = {};\n", kSequences)) &&
        write("lowered_fast_cases.c", true,
              fast_functions + "const BiwaLoweredCase biwa_lowered_fast_cases[] = {\n" + fast_table +
                  std::format("}};\nconst unsigned biwa_lowered_fast_case_count = {};\n", fast_count)) &&
        write("lowered_fast_sequences.c", true,
              fast_sequence_functions + "const BiwaLoweredSequence biwa_lowered_fast_sequences[] = {\n" +
                  fast_sequences +
                  std::format("}};\nconst unsigned biwa_lowered_fast_sequence_count = {};\n", kFastSequences)) &&
        write("lowered_local_cases.c", false,
              local_functions[0] + "const BiwaLoweredCase biwa_lowered_local_cases[] = {\n" + local_table[0] +
                  std::format("}};\nconst unsigned biwa_lowered_local_case_count = {};\n", local_count[0]),
              true) &&
        write("lowered_local_cases_2.c", false,
              local_functions[1] + "const BiwaLoweredCase biwa_lowered_local_cases_2[] = {\n" + local_table[1] +
                  std::format("}};\nconst unsigned biwa_lowered_local_case_count_2 = {};\n", local_count[1]),
              true) &&
        write("lowered_local_sequences.c", false,
              local_sequence_functions + "const BiwaLoweredSequence biwa_lowered_local_sequences[] = {\n" +
                  local_sequences +
                  std::format("}};\nconst unsigned biwa_lowered_local_sequence_count = {};\n", kSequences),
              true) &&
        write("lowered_local_fast_sequences.c", true,
              local_fast_sequence_functions + "const BiwaLoweredSequence biwa_lowered_local_fast_sequences[] = {\n" +
                  local_fast_sequences +
                  std::format("}};\nconst unsigned biwa_lowered_local_fast_sequence_count = {};\n", kFastSequences),
              true);
    return written ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fputs("usage: a64_lowered_gen <output directory>\n", stderr);
        return 1;
    }
    try {
        return Generate(argv[1]);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "a64_lowered_gen: %s\n", e.what());
        return 1;
    }
}
