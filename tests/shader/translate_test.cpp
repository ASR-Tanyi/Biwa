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
#include "shader/maxwell.h"

namespace {

using biwa::shader::Stage;
using namespace biwa::test::maxwell;  // NOLINT(google-build-using-namespace): the encoders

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
    const std::vector<std::byte> code = StageBytes(
        kFragmentHeader, 0xF,  // render target 0: R, G, B, A from R0-R3
        {Mov32i(0, Bits(1.0F)), Mov32i(1, Bits(0.5F)), Mov32i(2, Bits(0.25F)), Mov32i(3, Bits(1.0F)), kExit});
    const biwa::Result<biwa::shader::Translated> translated =
        biwa::shader::Translate({.stage = Stage::kFragment, .bytes = code});
    ASSERT_TRUE(translated) << translated.error();
    ExpectValid(translated->spirv, "fragment");
}

TEST(TranslateTest, TranslatesAVertexProgramThatOnlyExits) {
    const std::vector<std::byte> code = StageBytes(kVertexHeader, 0, {kExit});
    const biwa::Result<biwa::shader::Translated> translated =
        biwa::shader::Translate({.stage = Stage::kVertex, .bytes = code});
    ASSERT_TRUE(translated) << translated.error();
    ExpectValid(translated->spirv, "vertex");
}

// A fragment program sampling bound textures (a cube, then a 2D one at what the cube gave): each
// named by its handle's offset, at a binding of its own after the constant buffers'; the 2D one is
// assumed 2D (not a rectangle).
TEST(TranslateTest, NamesTheBoundTexturesAProgramSamples) {
    const std::vector<std::byte> fragment =
        StageBytes(kFragmentHeader, 0xF,
                   {Ipa(0, 0x80), Ipa(1, 0x84), Ipa(2, 0x88), Tex(4, 0, 0x20, 6), Tex(8, 4, 0x28), MovCbuf(0, 1, 0),
                    Mov32i(1, 0), Mov32i(2, 0), Mov32i(3, 0), kExit});
    const std::vector<std::byte> sampled = StageBytes(
        kFragmentHeader, 0xF, {Ipa(0, 0x80), Ipa(1, 0x84), Ipa(2, 0x88), Tex(4, 0, 0x20, 6), Tex(0, 4, 0x28), kExit});
    const biwa::Result<biwa::shader::Translated> translated =
        biwa::shader::Translate({.stage = Stage::kFragment, .bytes = sampled});
    ASSERT_TRUE(translated) << translated.error();
    ASSERT_EQ(translated->textures.size(), 2U);
    for (const biwa::shader::Texture& texture : translated->textures) {
        if (texture.offset == 0x20) {
            EXPECT_EQ(texture.type, biwa::shader::TextureType::kCube);
            EXPECT_FALSE(texture.assumed_2d);
        } else {
            EXPECT_EQ(texture.offset, 0x28U);
            EXPECT_EQ(texture.type, biwa::shader::TextureType::k2D);
            EXPECT_TRUE(texture.assumed_2d);
        }
    }
    EXPECT_NE(translated->textures[0].binding, translated->textures[1].binding);
    ExpectValid(translated->spirv, "textured_fragment");

    // With a constant buffer read too, it takes binding 0, and the textures follow.
    const biwa::Result<biwa::shader::Translated> both =
        biwa::shader::Translate({.stage = Stage::kFragment, .bytes = fragment});
    ASSERT_TRUE(both) << both.error();
    ASSERT_EQ(both->constant_buffers.size(), 1U);
    EXPECT_EQ(both->constant_buffers[0].binding, 0U);
    ASSERT_EQ(both->textures.size(), 2U);
    EXPECT_EQ(both->textures[0].binding + both->textures[1].binding, 1U + 2U);
    ExpectValid(both->spirv, "textured_constant_fragment");
}

// A shadow sample: TEX.DC compares a reference with a depth texture's depth; the texture is
// reported as compared.
TEST(TranslateTest, NamesTheDepthTexturesAProgramCompares) {
    const std::vector<std::byte> shadow = StageBytes(
        kFragmentHeader, 0xF, {Ipa(0, 0x80), Ipa(1, 0x84), Mov32i(2, Bits(0.5F)), TexDc(0, 0, 0x30, 2), kExit});
    const biwa::Result<biwa::shader::Translated> translated =
        biwa::shader::Translate({.stage = Stage::kFragment, .bytes = shadow});
    ASSERT_TRUE(translated) << translated.error();
    ASSERT_EQ(translated->textures.size(), 1U);
    EXPECT_EQ(translated->textures[0].offset, 0x30U);
    EXPECT_TRUE(translated->textures[0].depth);
    ExpectValid(translated->spirv, "shadow_fragment");
}

// A compute program (no header; code at its offset) copying a word of the storage buffer whose
// address and size NVN's driver keeps at 0x310 of constant buffer 0: it reads that constant buffer,
// and writes the storage buffer.
TEST(TranslateTest, TranslatesComputeProgramsWithStorageBuffers) {
    const std::vector<std::byte> code =
        StageBytes(0, 0, {MovCbuf(0, 0, 0x310), MovCbuf(1, 0, 0x314), Ldg(2, 0, 0), Stg(2, 0, 4), kExit});
    const biwa::Result<biwa::shader::Translated> compute =
        biwa::shader::Translate({.stage = Stage::kCompute, .bytes = code, .code_offset = 0x80, .workgroup = {8, 4, 1}});
    ASSERT_TRUE(compute) << compute.error();
    ASSERT_EQ(compute->storage_buffers.size(), 1U);
    EXPECT_EQ(compute->storage_buffers[0].offset, 0x310U);
    EXPECT_TRUE(compute->storage_buffers[0].written);
    ASSERT_EQ(compute->constant_buffers.size(), 1U);
    EXPECT_EQ(compute->constant_buffers[0].index, 0U);
    EXPECT_NE(compute->storage_buffers[0].binding, compute->constant_buffers[0].binding);
    ExpectValid(compute->spirv, "compute_storage");

    // The dispatch's workgroups' count, which a compute stage reads from 0x200.
    const std::vector<std::byte> count =
        StageBytes(0, 0, {MovCbuf(2, 0, 0x200), MovCbuf(0, 0, 0x310), MovCbuf(1, 0, 0x314), Stg(2, 0, 0), kExit});
    const biwa::Result<biwa::shader::Translated> counted =
        biwa::shader::Translate({.stage = Stage::kCompute, .bytes = count, .code_offset = 0x80});
    ASSERT_TRUE(counted) << counted.error();
    ExpectValid(counted->spirv, "compute_workgroups");
    const std::vector<std::byte> past =
        StageBytes(0, 0, {MovCbuf(2, 0, 0x20C), MovCbuf(0, 0, 0x310), MovCbuf(1, 0, 0x314), Stg(2, 0, 0), kExit});
    const biwa::Result<biwa::shader::Translated> after =
        biwa::shader::Translate({.stage = Stage::kCompute, .bytes = past, .code_offset = 0x80});
    ASSERT_FALSE(after);
    EXPECT_NE(after.error().message().find("the driver's constant buffer read at 0x20c"), std::string::npos)
        << after.error().message();

    // A compute stage's uniform buffer reached as global memory, through its address at
    // 0x210 + 16n of constant buffer 0 (here uniform buffer 11, past the stage's constant buffers).
    const std::vector<std::byte> through =
        StageBytes(0, 0,
                   {MovCbuf(0, 0, 0x2C0), MovCbuf(1, 0, 0x2C4), Ldg(2, 0, 8), MovCbuf(0, 0, 0x310),
                    MovCbuf(1, 0, 0x314), Stg(2, 0, 0), kExit});
    const biwa::Result<biwa::shader::Translated> uniform =
        biwa::shader::Translate({.stage = Stage::kCompute, .bytes = through, .code_offset = 0x80});
    ASSERT_TRUE(uniform) << uniform.error();
    ASSERT_EQ(uniform->storage_buffers.size(), 2U);
    EXPECT_EQ(uniform->storage_buffers[0].offset, 0x2C0U);
    EXPECT_TRUE(uniform->storage_buffers[0].uniform);
    EXPECT_FALSE(uniform->storage_buffers[0].written);
    EXPECT_FALSE(uniform->storage_buffers[1].uniform);
    ExpectValid(uniform->spirv, "compute_uniform_through_global");
    const std::vector<std::byte> stored =
        StageBytes(0, 0, {MovCbuf(0, 0, 0x2C0), MovCbuf(1, 0, 0x2C4), Mov32i(2, 0), Stg(2, 0, 0), kExit});
    const biwa::Result<biwa::shader::Translated> store =
        biwa::shader::Translate({.stage = Stage::kCompute, .bytes = stored, .code_offset = 0x80});
    ASSERT_FALSE(store);
    EXPECT_NE(store.error().message().find("a store to uniform buffer 11"), std::string::npos)
        << store.error().message();

    // Constant buffer 0 elsewhere is the driver's, not filled in; global memory reached through
    // another constant buffer is not a storage buffer of NVN's.
    const std::vector<std::byte> driver =
        StageBytes(0, 0, {MovCbuf(0, 0, 0x20), MovCbuf(1, 0, 0x24), Ldg(2, 0, 0), Stg(2, 0, 4), kExit});
    const biwa::Result<biwa::shader::Translated> refused =
        biwa::shader::Translate({.stage = Stage::kCompute, .bytes = driver, .code_offset = 0x80});
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().message().find("not a storage buffer of NVN's"), std::string::npos)
        << refused.error().message();
}

// A program storing only bytes, or only halves of words, to a storage buffer, which it does as words.
TEST(TranslateTest, TranslatesStoresOfPartsOfWords) {
    for (const std::uint64_t size : {kUnsignedByte, kUnsignedShort}) {
        const std::vector<std::byte> code = StageBytes(
            0, 0, {MovCbuf(0, 0, 0x310), MovCbuf(1, 0, 0x314), Mov32i(2, 0xAB), OfSize(Stg(2, 0, 2), size), kExit});
        const biwa::Result<biwa::shader::Translated> compute =
            biwa::shader::Translate({.stage = Stage::kCompute, .bytes = code, .code_offset = 0x80});
        ASSERT_TRUE(compute) << compute.error();
        ExpectValid(compute->spirv, "compute_store_" + std::to_string(size));
    }
}

// A program working with 64-bit integers (here a float converted to one, both halves stored)
// declares them.
TEST(TranslateTest, TranslatesProgramsWith64BitIntegers) {
    const std::vector<std::byte> code = StageBytes(0, 0,
                                                   {Mov32i(4, Bits(3.0F)), F2iU64(2, 4), MovCbuf(0, 0, 0x310),
                                                    MovCbuf(1, 0, 0x314), Stg(2, 0, 0), Stg(3, 0, 4), kExit});
    const biwa::Result<biwa::shader::Translated> compute =
        biwa::shader::Translate({.stage = Stage::kCompute, .bytes = code, .code_offset = 0x80});
    ASSERT_TRUE(compute) << compute.error();
    ExpectValid(compute->spirv, "compute_int64");
}

// A program reading the warp: its lane masks (S2R SR_EQMASK) and votes.
TEST(TranslateTest, TranslatesProgramsReadingTheWarp) {
    const std::vector<std::byte> mask =
        StageBytes(0, 0, {S2r(2, 56), MovCbuf(0, 0, 0x310), MovCbuf(1, 0, 0x314), Stg(2, 0, 0), kExit});
    const biwa::Result<biwa::shader::Translated> masked =
        biwa::shader::Translate({.stage = Stage::kCompute, .bytes = mask, .code_offset = 0x80});
    ASSERT_TRUE(masked) << masked.error();
    ExpectValid(masked->spirv, "compute_lane_mask");
    const std::vector<std::byte> drawn = StageBytes(kFragmentHeader, 0xF, {S2r(0, 56), kExit});
    const biwa::Result<biwa::shader::Translated> fragment =
        biwa::shader::Translate({.stage = Stage::kFragment, .bytes = drawn});
    ASSERT_TRUE(fragment) << fragment.error();
    ExpectValid(fragment->spirv, "fragment_lane_mask");
    const std::vector<std::byte> vote =
        StageBytes(0, 0, {kVoteAny | 2, MovCbuf(0, 0, 0x310), MovCbuf(1, 0, 0x314), Stg(2, 0, 0), kExit});
    const biwa::Result<biwa::shader::Translated> voted =
        biwa::shader::Translate({.stage = Stage::kCompute, .bytes = vote, .code_offset = 0x80});
    ASSERT_TRUE(voted) << voted.error();
    ExpectValid(voted->spirv, "compute_vote");
}

// A vertex program reads generic attribute 0 only when the draw feeds it; else the attribute reads
// as zero.
// A compute stage storing to a bound image, named by its handle's offset in constant buffer 2
// (NVN's bound handles), whether the instruction names the offset or a register read from there.
TEST(TranslateTest, NamesTheImagesAComputeProgramStoresTo) {
    for (const bool bindless : {false, true}) {
        const std::uint64_t store = bindless ? SustBindless(4, 0, 8) : Sust(4, 0, 0x128);
        const std::vector<std::byte> code =
            StageBytes(0, 0,
                       {MovCbuf(8, 2, 0x128), Mov32i(0, 1), Mov32i(1, 2), Mov32i(4, 0), Mov32i(5, 0), Mov32i(6, 0),
                        Mov32i(7, 0x3F80'0000), store, kExit});
        const biwa::Result<biwa::shader::Translated> compute =
            biwa::shader::Translate({.stage = Stage::kCompute, .bytes = code, .code_offset = 0x80});
        ASSERT_TRUE(compute) << compute.error();
        ASSERT_EQ(compute->images.size(), 1U);
        EXPECT_EQ(compute->images[0],
                  (biwa::shader::Image{
                      .offset = 0x128, .binding = 0, .type = biwa::shader::TextureType::k2D, .written = true}));
        EXPECT_TRUE(compute->constant_buffers.empty());  // the handle is not read as data
        ExpectValid(compute->spirv, bindless ? "compute_image_bindless" : "compute_image");
    }
    // Querying an image's size through its handle reads it as a texture (assumed 2D).
    const std::vector<std::byte> query =
        StageBytes(0, 0, {MovCbuf(0, 0, 0x310), MovCbuf(1, 0, 0x314), Txq(8, 0x120), Stg(8, 0, 0), kExit});
    const biwa::Result<biwa::shader::Translated> queried =
        biwa::shader::Translate({.stage = Stage::kCompute, .bytes = query, .code_offset = 0x80});
    ASSERT_TRUE(queried) << queried.error();
    ASSERT_EQ(queried->textures.size(), 1U);
    EXPECT_EQ(queried->textures[0].offset, 0x120U);
    EXPECT_TRUE(queried->textures[0].assumed_2d);
    ExpectValid(queried->spirv, "compute_image_query");
    // An image in a format of the shader's own, and loads (without a format), are not handled yet.
    const auto fails = [](std::uint64_t instruction, std::string_view message) {
        const std::vector<std::byte> code = StageBytes(0, 0, {Mov32i(0, 1), Mov32i(1, 2), instruction, kExit});
        const biwa::Result<biwa::shader::Translated> compute =
            biwa::shader::Translate({.stage = Stage::kCompute, .bytes = code, .code_offset = 0x80});
        ASSERT_FALSE(compute);
        EXPECT_NE(compute.error().message().find(message), std::string::npos) << compute.error().message();
    };
    fails(SustTyped(4, 0, 0x120), "an image accessed in a format of the shader's own (at 0x120)");
    fails(Suld(4, 0, 0x120), "reading an image (at 0x120)");
}

// Float controls only as the device has them: none by default, so a stage whose arithmetic keeps
// denormals asks the device for that only where it may (DenormPreserve, capability 4464).
TEST(TranslateTest, AsksForTheFloatControlsTheDeviceHas) {
    const std::vector<std::byte> code = StageBytes(0, 0,
                                                   {S2r(0, 0x25), I2f(4, 0), Fmul32i(4, 4, Bits(0.5F)),
                                                    MovCbuf(0, 0, 0x310), MovCbuf(1, 0, 0x314), Stg(4, 0, 0), kExit});
    const auto preserves = [&](const biwa::shader::FloatControls& floats) {
        const biwa::Result<biwa::shader::Translated> translated =
            biwa::shader::Translate({.stage = Stage::kCompute, .bytes = code, .code_offset = 0x80}, floats);
        EXPECT_TRUE(translated) << translated.error();
        if (!translated) {
            return false;
        }
        constexpr std::uint32_t kOpCapability = (2U << 16) | 17U;
        constexpr std::uint32_t kDenormPreserve = 4464;
        const std::vector<std::uint32_t>& words = translated->spirv;
        for (std::size_t i = 5; i + 1 < words.size(); ++i) {
            if (words[i] == kOpCapability && words[i + 1] == kDenormPreserve) {
                return true;
            }
        }
        return false;
    };
    EXPECT_FALSE(preserves({}));
    EXPECT_TRUE(preserves({.denorm_preserve_32 = true}));
}

TEST(TranslateTest, ReadsTheVertexAttributesTheDrawFeeds) {
    const std::vector<std::byte> code =
        StageBytes(kVertexHeader, 0, {Ald(0, 0x80, 2), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), AstPosition(0), kExit});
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

// With OpenGL's depth range, the vertex stage converts the depth it writes to Vulkan's.
TEST(TranslateTest, ConvertsTheDepthOfOpenGlsDepthRange) {
    const std::vector<std::byte> code =
        StageBytes(kVertexHeader, 0,
                   {Mov32i(0, 0), Mov32i(1, 0), Mov32i(2, Bits(0.5F)), Mov32i(3, Bits(1.0F)), AstPosition(0), kExit});
    const std::array<biwa::shader::StageCode, 1> stages = {
        biwa::shader::StageCode{.stage = Stage::kVertex, .bytes = code}};
    const auto zero = biwa::shader::TranslateProgram(stages);
    const auto minus_w = biwa::shader::TranslateProgram(stages, biwa::shader::DepthMode::kNearIsMinusW);
    ASSERT_TRUE(zero) << zero.error();
    ASSERT_TRUE(minus_w) << minus_w.error();
    EXPECT_GT(minus_w->front().spirv.size(), zero->front().spirv.size());  // the conversion's instructions
    ExpectValid(minus_w->front().spirv, "vertex_minus_w");
}

// A fragment program reads what the vertex program writes: generic attribute 0 here, which it
// does not read when the vertex program leaves it out.
TEST(TranslateTest, PassesWhatTheVertexStageWritesToTheFragmentStage) {
    const std::vector<std::byte> writes = StageBytes(
        kVertexHeader, 0,
        {Mov32i(0, 0), Mov32i(1, 0), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), AstPosition(0), Ast(0, 0x80), kExit});
    const std::vector<std::byte> silent = StageBytes(
        kVertexHeader, 0, {Mov32i(0, 0), Mov32i(1, 0), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), AstPosition(0), kExit});
    const std::vector<std::byte> fragment =
        StageBytes(kFragmentHeader, 0xF, {Ipa(0, 0x80), Mov32i(1, 0), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), kExit});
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
        StageBytes(kVertexHeader, 0,
                   {MovCbuf(0, 3, 0x10), Mov32i(1, 0), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), AstPosition(0), kExit});
    const std::vector<std::byte> fragment = StageBytes(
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
    const std::vector<std::byte> code = StageBytes(kFragmentHeader, 0xF, {Mov32i(0, 0), kB2r, kExit});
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

    std::vector<std::byte> unended = StageBytes(kFragmentHeader, 0xF, {Mov32i(0, 0), Mov32i(1, 0)});
    const biwa::Result<biwa::shader::Translated> past =
        biwa::shader::Translate({.stage = Stage::kFragment, .bytes = unended});
    ASSERT_FALSE(past);
    EXPECT_EQ(past.error().message(),
              "fragment, at 0x98: 0x50b0000000070f00 (NOP): an instruction at 0xa8, past the "
              "code's 0xa0 bytes");
}

}  // namespace
