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

// spirv-val --target-env vulkan1.3 on the words; skips the test where spirv-val is not installed.
void ExpectValid(const std::vector<std::uint32_t>& spirv, const std::string& name) {
    ASSERT_FALSE(spirv.empty());
    EXPECT_EQ(spirv.front(), 0x0723'0203U);  // SPIR-V's magic
    const std::filesystem::path path = std::filesystem::temp_directory_path() / ("biwa_translate_" + name + ".spv");
    {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(spirv.data()),
                  static_cast<std::streamsize>(spirv.size() * sizeof(std::uint32_t)));
    }
    const std::array<std::string, 4> args = {"spirv-val", "--target-env", "vulkan1.3", path.string()};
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
