// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Synthetic Maxwell programs, encoded here instruction by instruction, translated to SPIR-V and
// checked with spirv-val (where it is installed).
#include "biwa/shader/translate.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "biwa/platform/process.h"

namespace {

using biwa::shader::Stage;

// The program header's first word: its type, version 3, the stage, and what a retail game's carry.
constexpr std::uint32_t kVertexHeader = 0x0206'0461;    // VTG, vertex
constexpr std::uint32_t kFragmentHeader = 0x0006'5462;  // PS, fragment, MRT enabled
constexpr std::size_t kOmapTarget = 0x48;               // in a fragment header: the output components

// Instructions, predicated on PT (always): MOV32I Rd, imm32 (all four bytes), EXIT, NOP, B2R.
constexpr std::uint64_t kPt = std::uint64_t{7} << 16;
constexpr std::uint64_t Mov32i(std::uint32_t reg, std::uint32_t imm) {
    return (std::uint64_t{0x010} << 52) | (std::uint64_t{imm} << 20) | kPt | (std::uint64_t{0xF} << 12) | reg;
}
// MOV Rd, c[index][offset]; AST Rsrc..Rsrc+3 into the position (attribute offset 0x70).
constexpr std::uint64_t MovCbuf(std::uint32_t reg, std::uint32_t index, std::uint32_t offset) {
    return (std::uint64_t{0x4C98} << 48) | (std::uint64_t{0xF} << 39) | (std::uint64_t{index} << 34) |
           (std::uint64_t{offset / 4} << 20) | kPt | reg;
}
constexpr std::uint64_t kRz = 255;
constexpr std::uint64_t Ast(std::uint32_t reg, std::uint32_t offset) {
    return (std::uint64_t{0xEFF0} << 48) | (std::uint64_t{3} << 47) | (kRz << 39) | (std::uint64_t{offset} << 20) |
           (kRz << 8) | kPt | reg;
}
constexpr std::uint64_t AstPosition(std::uint32_t reg) { return Ast(reg, 0x70); }
// AST Rsrc..Rsrc+3 into the attribute at `offset`; IPA Rd, a[offset] (passed through as it is).
constexpr std::uint64_t Ipa(std::uint32_t reg, std::uint32_t offset) {
    return (std::uint64_t{0xE0} << 56) | (std::uint64_t{offset / 4} << 30) | (kRz << 20) | (kRz << 8) | kPt | reg;
}
// ALD Rd..Rd+n-1, a[offset]: n words of an attribute (generic attribute i is at 0x80 + 0x10 * i).
constexpr std::uint64_t Ald(std::uint32_t reg, std::uint32_t offset, std::uint32_t words) {
    return (std::uint64_t{0xEFD8} << 48) | (std::uint64_t{words - 1} << 47) | (kRz << 39) |
           (std::uint64_t{offset} << 20) | (kRz << 8) | kPt | reg;
}
constexpr std::uint64_t kExit = 0xE300'0000'0007'000F;  // flow test T
constexpr std::uint64_t kNop = 0x50B0'0000'0007'0F00;
constexpr std::uint64_t kB2r = (std::uint64_t{0xF0B8} << 48) | kPt;
constexpr std::uint64_t kSchedule = 0x001F'8000'FC00'07E0;  // ignored by the recompiler

std::uint32_t Bits(float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof bits);
    return bits;
}

// NVN's 0x30 bytes, the header, then the instructions in bundles of a scheduling word and three
// instructions.
std::vector<std::byte> Program(std::uint32_t header, std::uint32_t omap_target,
                               const std::vector<std::uint64_t>& code) {
    std::vector<std::byte> bytes(biwa::shader::kCodeOffset);
    std::memcpy(bytes.data() + biwa::shader::kProgramHeaderOffset, &header, sizeof header);
    std::memcpy(bytes.data() + biwa::shader::kProgramHeaderOffset + kOmapTarget, &omap_target, sizeof omap_target);
    const auto put = [&](std::uint64_t word) {
        const std::size_t at = bytes.size();
        bytes.resize(at + sizeof word);
        std::memcpy(bytes.data() + at, &word, sizeof word);
    };
    for (std::size_t i = 0; i < code.size(); ++i) {
        if (i % 3 == 0) {
            put(kSchedule);
        }
        put(code[i]);
    }
    while (bytes.size() % 32 != 0) {
        put(kNop);
    }
    return bytes;
}

// spirv-val --target-env vulkan1.3 --uniform-buffer-standard-layout on the words; skips the test where
// spirv-val is not installed.
void ExpectValid(const std::vector<std::uint32_t>& spirv, const std::string& name) {
    ASSERT_FALSE(spirv.empty());
    EXPECT_EQ(spirv.front(), 0x0723'0203U);  // SPIR-V's magic
    const std::filesystem::path path = std::filesystem::temp_directory_path() / ("biwa_translate_" + name + ".spv");
    {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(spirv.data()),
                  static_cast<std::streamsize>(spirv.size() * sizeof(std::uint32_t)));
    }
    // The recompiler reads constant buffers as arrays of 4-byte words: the device enables
    // uniformBufferStandardLayout for them.
    const std::array<std::string, 5> args = {"spirv-val", "--target-env", "vulkan1.3",
                                             "--uniform-buffer-standard-layout", path.string()};
    const biwa::Result<int> result = biwa::platform::RunProgram(args);
    std::filesystem::remove(path);
    if (!result) {
        GTEST_SKIP() << "spirv-val: " << result.error();
    }
    EXPECT_EQ(*result, 0) << name;
}

TEST(TranslateTest, TranslatesAFragmentProgramThatWritesAColour) {
    const std::vector<std::byte> code =
        Program(kFragmentHeader, 0xF,  // render target 0: R, G, B, A from R0-R3
                {Mov32i(0, Bits(1.0F)), Mov32i(1, Bits(0.5F)), Mov32i(2, Bits(0.25F)), Mov32i(3, Bits(1.0F)), kExit});
    const biwa::Result<biwa::shader::Translated> translated =
        biwa::shader::Translate({.stage = Stage::kFragment, .bytes = code});
    ASSERT_TRUE(translated) << translated.error();
    ExpectValid(translated->spirv, "fragment");
}

TEST(TranslateTest, TranslatesAVertexProgramThatOnlyExits) {
    const std::vector<std::byte> code = Program(kVertexHeader, 0, {kExit});
    const biwa::Result<biwa::shader::Translated> translated =
        biwa::shader::Translate({.stage = Stage::kVertex, .bytes = code});
    ASSERT_TRUE(translated) << translated.error();
    ExpectValid(translated->spirv, "vertex");
}

// A vertex program reads generic attribute 0 only when the draw feeds it; else the attribute reads
// as zero.
TEST(TranslateTest, ReadsTheVertexAttributesTheDrawFeeds) {
    const std::vector<std::byte> code =
        Program(kVertexHeader, 0, {Ald(0, 0x80, 2), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), AstPosition(0), kExit});
    biwa::shader::StageCode fed{.stage = Stage::kVertex, .bytes = code};
    fed.inputs[0] = biwa::shader::InputType::kFloat;
    fed.inputs[1] = biwa::shader::InputType::kFloat;  // fed, but not read
    const biwa::Result<biwa::shader::Translated> reads = biwa::shader::Translate(fed);
    ASSERT_TRUE(reads) << reads.error();
    EXPECT_EQ(reads->inputs, std::vector<std::uint32_t>{0});
    ExpectValid(reads->spirv, "vertex_inputs");

    const biwa::Result<biwa::shader::Translated> unfed =
        biwa::shader::Translate({.stage = Stage::kVertex, .bytes = code});
    ASSERT_TRUE(unfed) << unfed.error();
    EXPECT_TRUE(unfed->inputs.empty());
    ExpectValid(unfed->spirv, "vertex_unfed");
}

// A fragment program reads what the vertex program writes: generic attribute 0 here, which it
// does not read when the vertex program leaves it out.
TEST(TranslateTest, PassesWhatTheVertexStageWritesToTheFragmentStage) {
    const std::vector<std::byte> writes =
        Program(kVertexHeader, 0,
                {Mov32i(0, 0), Mov32i(1, 0), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), AstPosition(0), Ast(0, 0x80), kExit});
    const std::vector<std::byte> silent = Program(
        kVertexHeader, 0, {Mov32i(0, 0), Mov32i(1, 0), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), AstPosition(0), kExit});
    const std::vector<std::byte> fragment =
        Program(kFragmentHeader, 0xF, {Ipa(0, 0x80), Mov32i(1, 0), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), kExit});
    for (const bool written : {true, false}) {
        const std::array<biwa::shader::StageCode, 2> stages = {
            biwa::shader::StageCode{.stage = Stage::kVertex, .bytes = written ? writes : silent},
            biwa::shader::StageCode{.stage = Stage::kFragment, .bytes = fragment}};
        const biwa::Result<std::vector<biwa::shader::Translated>> program = biwa::shader::TranslateProgram(stages);
        ASSERT_TRUE(program) << program.error();
        EXPECT_EQ((*program)[1].inputs, written ? std::vector<std::uint32_t>{0} : std::vector<std::uint32_t>{});
        ExpectValid((*program)[0].spirv, written ? "varying_vertex" : "silent_vertex");
        ExpectValid((*program)[1].spirv, written ? "varying_fragment" : "silent_fragment");
    }
}

// A program's stages read constant buffers at bindings that follow on from stage to stage. The sizes
// read are in whole 16-byte rows: a word at 0x10 is 0x20 bytes.
TEST(TranslateTest, GivesAProgramsConstantBuffersBindingsOfTheirOwn) {
    const std::vector<std::byte> vertex =
        Program(kVertexHeader, 0,
                {MovCbuf(0, 3, 0x10), Mov32i(1, 0), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), AstPosition(0), kExit});
    const std::vector<std::byte> fragment = Program(
        kFragmentHeader, 0xF, {MovCbuf(0, 1, 0), MovCbuf(1, 3, 0x24), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), kExit});
    const std::array<biwa::shader::StageCode, 2> stages = {
        biwa::shader::StageCode{.stage = Stage::kVertex, .bytes = vertex},
        biwa::shader::StageCode{.stage = Stage::kFragment, .bytes = fragment}};
    const biwa::Result<std::vector<biwa::shader::Translated>> program = biwa::shader::TranslateProgram(stages);
    ASSERT_TRUE(program) << program.error();
    ASSERT_EQ(program->size(), 2U);
    using biwa::shader::ConstantBuffer;
    EXPECT_EQ((*program)[0].constant_buffers, (std::vector<ConstantBuffer>{{.index = 3, .binding = 0, .size = 0x20}}));
    EXPECT_EQ((*program)[1].constant_buffers, (std::vector<ConstantBuffer>{{.index = 1, .binding = 1, .size = 0x10},
                                                                           {.index = 3, .binding = 2, .size = 0x30}}));
    ExpectValid((*program)[0].spirv, "program_vertex");
    ExpectValid((*program)[1].spirv, "program_fragment");
}

// What the recompiler does not handle stops at the instruction: the stage, its offset from the
// header, its word and its opcode.
TEST(TranslateTest, NamesTheInstructionItCannotTranslate) {
    const std::vector<std::byte> code = Program(kFragmentHeader, 0xF, {Mov32i(0, 0), kB2r, kExit});
    const biwa::Result<biwa::shader::Translated> translated =
        biwa::shader::Translate({.stage = Stage::kFragment, .bytes = code});
    ASSERT_FALSE(translated);
    EXPECT_EQ(translated.error().code(), biwa::Errc::kUnsupported);
    EXPECT_EQ(translated.error().message(),
              "fragment, at 0x90: 0xf0b8000000070000 (B2R): Translate B2R: Instruction B2R is not "
              "implemented is not implemented");  // the recompiler's own words
}

TEST(TranslateTest, RefusesCodeShorterThanAHeaderOrRunningPastItsBytes) {
    const std::vector<std::byte> short_code(0x7F);
    const biwa::Result<biwa::shader::Translated> header =
        biwa::shader::Translate({.stage = Stage::kFragment, .bytes = short_code});
    ASSERT_FALSE(header);
    EXPECT_EQ(header.error().message(), "fragment: 127 bytes end before the code starts");

    std::vector<std::byte> unended = Program(kFragmentHeader, 0xF, {Mov32i(0, 0), Mov32i(1, 0)});
    const biwa::Result<biwa::shader::Translated> past =
        biwa::shader::Translate({.stage = Stage::kFragment, .bytes = unended});
    ASSERT_FALSE(past);
    EXPECT_EQ(past.error().message(),
              "fragment, at 0x98: 0x50b0000000070f00 (NOP): an instruction at 0xa8, past the "
              "code's 0xa0 bytes");
}

}  // namespace
