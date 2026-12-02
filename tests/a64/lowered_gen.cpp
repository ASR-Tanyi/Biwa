// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// a64_lowered_gen <output.c>: writes every lowered form, as random encodings and as variants with
// registers aliased (Rt = Rn, Rt2 = Rt, Rs = Rt, Rd = Rn, Rm = Rn), as one C function each, the
// way CallWriter writes lifted code; then random sequences of the forms that touch only registers
// (FP and saturating forms, MSR FPCR, MRS / MSR FPSR and the rest), as one function each, the way a
// block is written. The differential test builds the file with the flags of lifted code and runs
// each function against the interpreter.

#include <algorithm>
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
// the instructions depend on each other.
std::uint32_t SequenceWord(const std::vector<std::uint32_t>& state_forms, const std::vector<std::uint32_t>& forms,
                           std::mt19937_64& rng) {
    const std::uint32_t t = static_cast<std::uint32_t>(rng() % 8);
    switch (rng() % 20) {
        case 0:
        case 1:
            return 0xD51B4400 | t;  // msr fpcr, xt
        case 2:
            return 0xD53B4420 | t;  // mrs xt, fpsr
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

int Generate(const char* path) {
    std::mt19937_64 rng(std::hash<std::string_view>{}("a64_lowered_gen"));  // the same cases every build
    std::string functions;
    std::string table;
    unsigned count = 0;
    std::uniform_int_distribution<std::uint32_t> slot(0, 0x3FFF);
    std::vector<std::uint32_t> state_forms;  // register-only words, by whether they take the CPU state
    std::vector<std::uint32_t> forms;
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
            ++count;
            if (RegistersOnly(writer.text)) {
                (TakesTheState(writer.text) ? state_forms : forms).push_back(word);
            }
        }
    }
    // The sequences: each instruction written after the one before, as in a block, one CallWriter
    // for all of them (its temporaries are unique in the whole text).
    std::string sequences;
    for (unsigned k = 0; k < kSequences; ++k) {
        const std::uint64_t pc = BIWA_CASE_MEMORY + BIWA_CASE_MEMORY_SIZE / 2 + 4 * std::uint64_t{slot(rng)};
        biwa::a64::CallWriter writer;
        std::vector<std::uint32_t> words;
        while (words.size() < BIWA_SEQUENCE_LENGTH) {
            const std::uint32_t word = SequenceWord(state_forms, forms, rng);
            const std::optional<Op> op = biwa::a64::Decode(word);
            biwa::a64::CallWriter probe;
            if (!op || biwa::a64::Lower(probe, *op, word, pc + 4 * words.size()) != biwa::a64::Lowered::kDone ||
                !RegistersOnly(probe.text)) {
                continue;
            }
            (void)biwa::a64::Lower(writer, *op, word, pc + 4 * words.size());
            writer.text += "c->pc += 4;\n";
            words.push_back(word);
        }
        functions += std::format("static int sequence{}(BiwaCpu* restrict c) {{\n{}return BIWA_CASE_OK;\n}}\n\n", k,
                                 writer.text);
        std::string list;
        for (const std::uint32_t word : words) {
            list += std::format("{:#010x}u, ", word);
        }
        sequences += std::format("    {{{{{}}}, {:#x}ull, sequence{}}},\n", list, pc, k);
    }
    std::ofstream out(path, std::ios::binary);
    out << "/* Generated by a64_lowered_gen: every lowered form as lifted code writes it. */\n\n"
           "#include \"biwa/a64/a64_sem.h\"\n"
           "#include \"a64/lowered_cases.h\"\n\n"
           "/* The emitter's operations, for one instruction at a time; the FP control registers in the\n"
           "   exact model (strict_fp). */\n"
           "#define BIWA_JUMP(t) do { c->pc = (t); return BIWA_CASE_OK; } while (0)\n"
           "#define BIWA_JUMP_INDIRECT(t) BIWA_JUMP(t)\n"
           "#define BIWA_CALL(t, next) BIWA_JUMP(t)\n"
           "#define BIWA_CALL_INDIRECT(t, next) BIWA_JUMP(t)\n"
           "#define BIWA_RETURN(t) BIWA_JUMP(t)\n"
           "#define BIWA_SVC(imm) do { c->pc += 4; return BIWA_CASE_SUPERVISOR_CALL; } while (0)\n"
           "#define BIWA_BREAKPOINT() return BIWA_CASE_BREAKPOINT\n"
           "#define BIWA_ALIGNMENT_FAULT() return BIWA_CASE_ALIGNMENT_FAULT\n"
           "#define BIWA_READ_FPSR() sem_get_fpsr(c)\n"
           "#define BIWA_WRITE_FPSR(v) sem_set_fpsr(c, (v))\n"
           "#define BIWA_WRITE_FPCR(v) sem_set_fpcr(c, (v))\n\n"
        << functions << "const BiwaLoweredCase biwa_lowered_cases[] = {\n"
        << table << "};\nconst unsigned biwa_lowered_case_count = " << count << ";\n\n"
        << "const BiwaLoweredSequence biwa_lowered_sequences[] = {\n"
        << sequences << "};\nconst unsigned biwa_lowered_sequence_count = " << kSequences << ";\n";
    return out.good() ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fputs("usage: a64_lowered_gen <output.c>\n", stderr);
        return 1;
    }
    try {
        return Generate(argv[1]);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "a64_lowered_gen: %s\n", e.what());
        return 1;
    }
}
