// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Draws with synthetic Maxwell programs translated to SPIR-V, as a game's first draws are: vertices
// from a vertex buffer through an index buffer, the colour from the program's own constants (its
// constant buffer 1). On the machine's Vulkan device (skipped without one), checked texel by texel.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"
#include "biwa/shader/translate.h"
#include "page_memory.h"
#include "shader/maxwell.h"

namespace {

using biwa::Errc;
using biwa::gpu::BindProgram;
using biwa::gpu::BindVertexBuffer;
using biwa::gpu::ClearColor;
using biwa::gpu::CommandList;
using biwa::gpu::CopyTextureToBuffer;
using biwa::gpu::Device;
using biwa::gpu::Draw;
using biwa::gpu::DrawIndexed;
using biwa::gpu::IndexType;
using biwa::gpu::Pool;
using biwa::gpu::Program;
using biwa::gpu::SetRenderTargets;
using biwa::gpu::SetScissor;
using biwa::gpu::SetVertexAttributes;
using biwa::gpu::SetVertexStreams;
using biwa::gpu::SetViewport;
using biwa::gpu::Texture;
using biwa::gpu::VertexFormat;
using namespace biwa::test::maxwell;  // NOLINT(google-build-using-namespace): the encoders

constexpr std::uint64_t kForever = ~std::uint64_t{0};
constexpr std::uint32_t kSize = 16;
constexpr std::uint32_t kRedTexel = 0xFF00'00FF;
constexpr std::uint32_t kBlueTexel = 0xFFFF'0000;
constexpr std::uint32_t kGreenTexel = 0xFF00'FF00;
constexpr std::uint64_t kConstants = 0x100;  // the colour, red
constexpr std::uint64_t kVertices = 0x200;
constexpr std::uint64_t kIndices = 0x300;
constexpr std::uint64_t kReadback = 0x400;
constexpr std::uint64_t kGreenConstants = 0x800;

class TranslatedDrawTest : public ::testing::Test {
   protected:
    void SetUp() override {
        biwa::Result<std::unique_ptr<Device>> made = Device::Create();
        if (!made) {
            ASSERT_EQ(made.error().code(), Errc::kUnsupported) << made.error();
            GTEST_SKIP() << made.error();
        }
        device_ = std::move(*made);
        device_->ImportAhead(*pool_, memory_.block());
        ASSERT_EQ(kConstants % device_->uniform_alignment(), 0U);

        program_ = MakeProgram(2, kConstants);
        ASSERT_TRUE(program_);
        Put(kConstants, std::array<float, 4>{1.0F, 0.0F, 0.0F, 1.0F});
        // Vertex 0 is never drawn (the base vertex skips it); 1-4 are the left half's corners.
        Put(kVertices, std::array<float, 10>{9.0F, 9.0F, -1.0F, -1.0F, 0.0F, -1.0F, -1.0F, 1.0F, 0.0F, 1.0F});
        Put(kIndices, std::array<std::uint16_t, 6>{0, 1, 2, 2, 1, 3});
    }

    // Vertex: position (x, y, 0, 1), or (x, y, z, 1), from generic attribute 0 (`words` of it).
    // Fragment: the colour in its constants, constant buffer 1, at `constants` of the pool.
    std::shared_ptr<Program> MakeProgram(std::uint32_t words, std::uint64_t constants) {
        std::vector<std::uint64_t> code = {Ald(0, 0x80, words)};
        for (std::uint32_t reg = words; reg < 3; ++reg) {
            code.push_back(Mov32i(reg, 0));
        }
        code.insert(code.end(), {Mov32i(3, Bits(1.0F)), AstPosition(0), kExit});
        const std::vector<std::byte> vertex = StageBytes(kVertexHeader, 0, code);
        const std::vector<std::byte> fragment = StageBytes(
            kFragmentHeader, 0xF, {MovCbuf(0, 1, 0), MovCbuf(1, 1, 4), MovCbuf(2, 1, 8), MovCbuf(3, 1, 12), kExit});
        biwa::shader::StageCode vertex_code{.stage = biwa::shader::Stage::kVertex, .bytes = vertex};
        vertex_code.inputs[0] = biwa::shader::InputType::kFloat;
        const std::array<biwa::shader::StageCode, 2> codes = {
            vertex_code, biwa::shader::StageCode{.stage = biwa::shader::Stage::kFragment, .bytes = fragment}};
        biwa::Result<std::vector<biwa::shader::Translated>> translated = biwa::shader::TranslateProgram(codes);
        EXPECT_TRUE(translated) << translated.error();
        if (!translated) {
            return nullptr;
        }
        const biwa::shader::Translated& vertex_stage = (*translated)[0];
        const biwa::shader::Translated& fragment_stage = (*translated)[1];
        EXPECT_EQ(vertex_stage.inputs, std::vector<std::uint32_t>{0});
        EXPECT_EQ(fragment_stage.constant_buffers.size(), 1U);
        return std::make_shared<Program>(
            biwa::gpu::TranslatedStage{.spirv = vertex_stage.spirv, .inputs = vertex_stage.inputs},
            biwa::gpu::TranslatedStage{.spirv = fragment_stage.spirv,
                                       .constants = {{.binding = fragment_stage.constant_buffers.at(0).binding,
                                                      .pool = pool_,
                                                      .offset = constants,
                                                      .size = fragment_stage.constant_buffers.at(0).size}}});
    }

    template <typename T, std::size_t N>
    void Put(std::uint64_t offset, const std::array<T, N>& values) {
        std::memcpy(storage_.data() + offset, values.data(), sizeof values);
    }

    // The draw's list but the draw: a blue clear, the program, the vertex attribute, stream and buffer.
    std::vector<biwa::gpu::Command> Prepared() const {
        return {SetRenderTargets{.colors = {texture_}},
                ClearColor{.color = {0.0F, 0.0F, 1.0F, 1.0F}, .mask = 0xF},
                BindProgram{.program = program_},
                SetViewport{.width = kSize, .height = kSize},
                biwa::gpu::SetDepthRange{.min_depth = 1.0F, .max_depth = 0.0F},  // no depth target: no effect
                SetScissor{.width = kSize, .height = kSize},
                SetVertexAttributes{
                    .attributes = {{.location = 0, .stream = 0, .offset = 0, .format = VertexFormat::kFloat2}}},
                SetVertexStreams{.streams = {{.stride = 8}}},
                BindVertexBuffer{.stream = 0, .pool = pool_, .offset = kVertices, .size = 40}};
    }
    biwa::Result<std::uint64_t> Submit(std::vector<biwa::gpu::Command> commands) {
        const std::vector<std::shared_ptr<const CommandList>> lists = {
            std::make_shared<const CommandList>(CommandList{.commands = std::move(commands)})};
        return device_->Submit(lists);
    }
    std::uint32_t Texel(std::uint32_t x, std::uint32_t y) const {
        std::uint32_t texel = 0;
        std::memcpy(&texel, storage_.data() + kReadback + (std::uint64_t{4} * ((y * kSize) + x)), sizeof texel);
        return texel;
    }

    std::unique_ptr<Device> device_;
    PageMemory memory_{0x1000};  // the device uses it as its own, where it can
    std::span<std::byte> storage_ = memory_.span();
    std::shared_ptr<Pool> pool_ = std::make_shared<Pool>(std::span(storage_));
    std::shared_ptr<Texture> texture_ =
        std::make_shared<Texture>(biwa::gpu::TextureDesc{.width = kSize, .height = kSize});
    std::shared_ptr<Program> program_;
};

// Two triangles through six 16-bit indices, each plus base vertex 1, cover the left half in the
// program's colour; the right half stays as cleared.
TEST_F(TranslatedDrawTest, DrawsIndexedVerticesInTheProgramsConstantColour) {
    std::vector<biwa::gpu::Command> commands = Prepared();
    commands.emplace_back(
        DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices, .base_vertex = 1});
    commands.emplace_back(
        CopyTextureToBuffer{.texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
    const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            EXPECT_EQ(Texel(x, y), x < kSize / 2 ? kRedTexel : kBlueTexel) << x << ", " << y;
        }
    }
}

// Vertices and indices updated between draws are read where they are, so the update is made before
// the draw that reads them, in a rendering of its own; one of bytes nothing reads waits.
TEST_F(TranslatedDrawTest, ReadsVerticesAndIndicesUpdatedBetweenDraws) {
    const auto update = [&](std::uint64_t offset, const auto& values) {
        const auto bytes = std::as_bytes(std::span(values));
        return biwa::gpu::UpdateBuffer{.pool = pool_, .offset = offset, .data = {bytes.begin(), bytes.end()}};
    };
    const DrawIndexed draw{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices, .base_vertex = 1};
    const auto renderings = [&](const biwa::gpu::UpdateBuffer& changed) {
        // The left half's corners and their indices, as the first draw reads them.
        Put(kVertices, std::array<float, 10>{9.0F, 9.0F, -1.0F, -1.0F, 0.0F, -1.0F, -1.0F, 1.0F, 0.0F, 1.0F});
        Put(kIndices, std::array<std::uint16_t, 6>{0, 0, 0, 0, 0, 0});
        std::vector<biwa::gpu::Command> commands = Prepared();
        commands.insert(
            commands.end(),
            {draw, changed, draw,
             CopyTextureToBuffer{
                 .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback}});
        const std::uint64_t before = device_->stats().renderings;
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        return device_->stats().renderings - before;
    };
    EXPECT_EQ(renderings(update(kIndices, std::array<std::uint16_t, 6>{0, 1, 2, 2, 1, 3})), 2U);
    EXPECT_EQ(Texel(0, 0), kRedTexel);
    EXPECT_EQ(Texel(kSize - 1, 0), kBlueTexel);
    // Vertex 1, which every index names, moves: still nothing to see, but in its place.
    EXPECT_EQ(renderings(update(kVertices + 8, std::array<float, 2>{0.5F, 0.5F})), 2U);
    EXPECT_EQ(Texel(0, 0), kBlueTexel);
    EXPECT_EQ(renderings(update(kGreenConstants, std::array<float, 2>{0.5F, 0.5F})), 1U);
}

// Vertex attributes in each format reaching the shader as floats: a quad's corners, (-1 or 0, -1 or
// 1) where the format can be negative, else (0 or 1, 0 or 1), draw as they do from 32-bit floats.
TEST_F(TranslatedDrawTest, ReadsVertexAttributesInTheirFormats) {
    const auto put16 = [&](std::uint64_t at, std::uint16_t value) { Put(at, std::array<std::uint16_t, 1>{value}); };
    const auto snorm16 = [](float v) { return static_cast<std::uint16_t>(static_cast<std::int16_t>(v * 32767.0F)); };
    const auto half = [](float v) {  // -1, 0 and 1 as 16-bit floats
        return v == 0.0F ? std::uint16_t{0} : static_cast<std::uint16_t>(v < 0.0F ? 0xBC00 : 0x3C00);
    };
    struct Case {
        VertexFormat format;
        std::uint32_t stride;
        bool negative;  // the format reads negative values
        std::function<void(std::uint64_t, float, float)> put;
    };
    const std::vector<Case> cases = {
        {VertexFormat::kRg16Snorm, 4, true,
         [&](std::uint64_t at, float x, float y) {
             put16(at, snorm16(x));
             put16(at + 2, snorm16(y));
         }},
        {VertexFormat::kRg16Float, 4, true,
         [&](std::uint64_t at, float x, float y) {
             put16(at, half(x));
             put16(at + 2, half(y));
         }},
        {VertexFormat::kRgba16Float, 8, true,
         [&](std::uint64_t at, float x, float y) {
             put16(at, half(x));
             put16(at + 2, half(y));
         }},
        {VertexFormat::kRgba8Snorm, 4, true,
         [&](std::uint64_t at, float x, float y) {
             Put(at, std::array<std::int8_t, 2>{static_cast<std::int8_t>(x * 127.0F),
                                                static_cast<std::int8_t>(y * 127.0F)});
         }},
        {VertexFormat::kRg8Snorm, 2, true,
         [&](std::uint64_t at, float x, float y) {
             Put(at, std::array<std::int8_t, 2>{static_cast<std::int8_t>(x * 127.0F),
                                                static_cast<std::int8_t>(y * 127.0F)});
         }},
        {VertexFormat::kRgb10A2Snorm, 4, true,
         [&](std::uint64_t at, float x, float y) {
             const auto ten = [](float v) {
                 return static_cast<std::uint32_t>(static_cast<std::int32_t>(v * 511.0F)) & 0x3FFU;
             };
             Put(at, std::array<std::uint32_t, 1>{ten(x) | (ten(y) << 10)});
         }},
        {VertexFormat::kRg8Unorm, 2, false,
         [&](std::uint64_t at, float x, float y) {
             Put(at, std::array<std::uint8_t, 2>{static_cast<std::uint8_t>(x * 255.0F),
                                                 static_cast<std::uint8_t>(y * 255.0F)});
         }},
        {VertexFormat::kRg16Unorm, 4, false,
         [&](std::uint64_t at, float x, float y) {
             put16(at, static_cast<std::uint16_t>(x * 65535.0F));
             put16(at + 2, static_cast<std::uint16_t>(y * 65535.0F));
         }},
        {VertexFormat::kRgba16Unorm, 8, false,
         [&](std::uint64_t at, float x, float y) {
             put16(at, static_cast<std::uint16_t>(x * 65535.0F));
             put16(at + 2, static_cast<std::uint16_t>(y * 65535.0F));
         }},
    };
    const auto drawn = [&](VertexFormat format, std::uint32_t stride) {
        std::vector<biwa::gpu::Command> commands = Prepared();
        commands.at(6) = SetVertexAttributes{.attributes = {{.location = 0, .format = format}}};
        commands.at(7) = SetVertexStreams{.streams = {{.stride = stride}}};
        commands.at(8) =
            BindVertexBuffer{.stream = 0, .pool = pool_, .offset = kVertices, .size = std::uint64_t{4} * stride};
        commands.emplace_back(DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices});
        commands.emplace_back(CopyTextureToBuffer{
            .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        std::vector<std::uint32_t> texels;
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                texels.push_back(Texel(x, y));
            }
        }
        return texels;
    };
    for (const bool negative : {true, false}) {
        const float low = negative ? -1.0F : 0.0F;
        const std::array<std::array<float, 2>, 4> corners = {
            {{low, low}, {low + 1.0F, low}, {low, 1.0F}, {low + 1.0F, 1.0F}}};
        for (std::uint32_t i = 0; i < 4; ++i) {
            Put(kVertices + (std::uint64_t{8} * i), corners.at(i));
        }
        const std::vector<std::uint32_t> expected = drawn(VertexFormat::kFloat2, 8);
        EXPECT_EQ(std::ranges::count(expected, kRedTexel), negative ? 128 : 64);
        for (const Case& test : cases) {
            if (test.negative != negative) {
                continue;
            }
            for (std::uint32_t i = 0; i < 4; ++i) {
                test.put(kVertices + (std::uint64_t{test.stride} * i), corners.at(i)[0], corners.at(i)[1]);
            }
            EXPECT_EQ(drawn(test.format, test.stride), expected) << static_cast<int>(test.format);
        }
    }
}

// An integer vertex attribute (RGBA8UI, or 32-bit integers) reaches the vertex shader as integers: the program,
// translated reading every attribute as floats, is translated again for it. Its vertex stage converts the attribute's x
// (255) to a float and scales it by 1/255 into the colour's red, which the fragment stage writes; without a way to
// translate again, such a draw is refused.
TEST_F(TranslatedDrawTest, ReadsIntegerVertexAttributesAsIntegers) {
    const std::vector<std::byte> vertex =
        StageBytes(kVertexHeader, 0,
                   {Ald(0, 0x80, 2), Ald(4, 0x90, 1), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), I2f(4, 4),
                    Fmul32i(4, 4, Bits(1.0F / 255.0F)), Mov32i(5, 0), Mov32i(6, 0), Mov32i(7, Bits(1.0F)),
                    AstPosition(0), Ast(4, 0x80), kExit});
    const std::vector<std::byte> fragment =
        StageBytes(kFragmentHeader, 0xF, {Ipa(0, 0x80), Ipa(1, 0x84), Ipa(2, 0x88), Ipa(3, 0x8C), kExit});
    const auto translate = [&](biwa::shader::InputType second) -> biwa::Result<std::vector<biwa::shader::Translated>> {
        biwa::shader::StageCode vertex_code{.stage = biwa::shader::Stage::kVertex, .bytes = vertex};
        vertex_code.inputs[0] = biwa::shader::InputType::kFloat;
        vertex_code.inputs[1] = second;
        const std::array<biwa::shader::StageCode, 2> codes = {
            vertex_code, biwa::shader::StageCode{.stage = biwa::shader::Stage::kFragment, .bytes = fragment}};
        return biwa::shader::TranslateProgram(codes);
    };
    biwa::Result<std::vector<biwa::shader::Translated>> floats = translate(biwa::shader::InputType::kFloat);
    ASSERT_TRUE(floats) << floats.error();
    int retranslated = 0;
    const Program::Retranslate retranslate =
        [&](const biwa::gpu::ProgramVariant& variant) -> biwa::Result<std::vector<std::vector<std::uint32_t>>> {
        ++retranslated;
        EXPECT_EQ(variant.inputs.at(0), biwa::gpu::InputKind::kFloat);
        EXPECT_EQ(variant.inputs.at(1), biwa::gpu::InputKind::kUnsignedInt);
        biwa::Result<std::vector<biwa::shader::Translated>> integers = translate(biwa::shader::InputType::kUnsignedInt);
        if (!integers) {
            return std::unexpected(std::move(integers).error());
        }
        return std::vector<std::vector<std::uint32_t>>{(*integers)[0].spirv, (*integers)[1].spirv};
    };
    const auto program = [&](const Program::Retranslate& again) {
        return std::make_shared<Program>(
            biwa::gpu::TranslatedStage{.spirv = (*floats)[0].spirv, .inputs = (*floats)[0].inputs},
            biwa::gpu::TranslatedStage{.spirv = (*floats)[1].spirv}, again);
    };
    // (x, y) then RGBA8UI (255, 0, 0, 0): the left half.
    for (std::uint32_t i = 0; i < 4; ++i) {
        const std::array<float, 2> corner = {i % 2 == 0 ? -1.0F : 0.0F, i < 2 ? -1.0F : 1.0F};
        Put(kVertices + (std::uint64_t{12} * i), corner);
        Put(kVertices + (std::uint64_t{12} * i) + 8, std::array<std::uint8_t, 4>{255, 0, 0, 0});
    }
    const auto drawn = [&](const std::shared_ptr<Program>& bound, VertexFormat format) {
        std::vector<biwa::gpu::Command> commands = Prepared();
        commands.at(2) = BindProgram{.program = bound};
        commands.at(6) = SetVertexAttributes{.attributes = {{.location = 0, .format = VertexFormat::kFloat2},
                                                            {.location = 1, .offset = 8, .format = format}}};
        commands.at(7) = SetVertexStreams{.streams = {{.stride = 12}}};
        commands.at(8) = BindVertexBuffer{.stream = 0, .pool = pool_, .offset = kVertices, .size = 60};
        commands.emplace_back(DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices});
        commands.emplace_back(DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices});
        commands.emplace_back(CopyTextureToBuffer{
            .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
        return Submit(std::move(commands));
    };
    // 255 as a byte, then as a 32-bit integer, whose format may read on into the next vertex.
    for (const VertexFormat format : {VertexFormat::kRgba8Uint, VertexFormat::kR32Uint, VertexFormat::kRg32Uint,
                                      VertexFormat::kRgb32Uint, VertexFormat::kRgba32Uint}) {
        retranslated = 0;
        const biwa::Result<std::uint64_t> number = drawn(program(retranslate), format);
        ASSERT_TRUE(number) << number.error();
        ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
        EXPECT_EQ(retranslated, 1);  // once, for both draws
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                EXPECT_EQ(Texel(x, y), x < kSize / 2 ? kRedTexel : kBlueTexel) << x << ", " << y;
            }
        }
    }
    const biwa::Result<std::uint64_t> refused = drawn(program({}), VertexFormat::kRgba8Uint);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().message(), "integer vertex attributes for a vertex stage that reads floats");
}

// Storage buffers in both stages: the vertex stage passes on the red it reads from its storage buffer 0,
// the fragment stage reads green from its own. A program whose fragment stage discards draws nothing.
TEST_F(TranslatedDrawTest, ReadsStorageBuffersAndDiscardsFragments) {
    constexpr std::uint64_t kDriver = 0x900;  // constant buffer 0: the storage buffers' addresses and sizes
    constexpr std::uint64_t kStorage = 0x880;
    constexpr std::uint64_t kAddress = 0x7'0000'0000;
    ASSERT_EQ(kDriver % device_->uniform_alignment(), 0U);
    Put(kStorage, std::array<float, 2>{1.0F, 1.0F});
    for (const std::uint64_t entry : {0x110U, 0x510U}) {  // the vertex stage's buffer 0, the fragment stage's
        Put(kDriver + entry, std::array<std::uint64_t, 2>{kAddress, 0x10});
    }
    const std::vector<std::byte> vertex =
        StageBytes(kVertexHeader, 0,
                   {Ald(0, 0x80, 2), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), MovCbuf(8, 0, 0x110), MovCbuf(9, 0, 0x114),
                    Ldg(4, 8, 0), Mov32i(5, 0), Mov32i(6, 0), Mov32i(7, 0), AstPosition(0), Ast(4, 0x80), kExit});
    const auto program = [&](bool discards) {
        std::vector<std::uint64_t> code = {Ipa(0, 0x80), MovCbuf(8, 0, 0x510), MovCbuf(9, 0, 0x514),
                                           Ldg(1, 8, 4), Mov32i(2, 0),         Mov32i(3, Bits(1.0F))};
        if (discards) {
            code.push_back(kKil);
        }
        code.push_back(kExit);
        const std::vector<std::byte> fragment = StageBytes(kFragmentHeader, 0xF, code);
        std::array<biwa::shader::StageCode, 2> codes = {
            biwa::shader::StageCode{.stage = biwa::shader::Stage::kVertex, .bytes = vertex},
            biwa::shader::StageCode{.stage = biwa::shader::Stage::kFragment, .bytes = fragment}};
        codes[0].inputs[0] = biwa::shader::InputType::kFloat;
        const biwa::Result<std::vector<biwa::shader::Translated>> translated = biwa::shader::TranslateProgram(codes);
        EXPECT_TRUE(translated) << translated.error();
        const auto stage = [&](const biwa::shader::Translated& from) {
            return biwa::gpu::TranslatedStage{.spirv = from.spirv,
                                              .storage = {{.index = 0, .binding = from.storage_buffers.at(0).binding}},
                                              .constants = {{.binding = from.constant_buffers.at(0).binding,
                                                             .pool = pool_,
                                                             .offset = kDriver,
                                                             .size = 0x600}},
                                              .inputs = from.inputs};
        };
        return translated ? std::make_shared<Program>(stage(translated->at(0)), stage(translated->at(1))) : nullptr;
    };
    for (const bool discards : {false, true}) {
        std::vector<biwa::gpu::Command> commands = Prepared();
        commands.at(2) = BindProgram{.program = program(discards)};
        for (const biwa::gpu::Stage stage : {biwa::gpu::Stage::kVertex, biwa::gpu::Stage::kFragment}) {
            commands.emplace_back(biwa::gpu::BindStorageBuffer{
                .stage = stage, .index = 0, .pool = pool_, .offset = kStorage, .size = 0x10});
        }
        commands.emplace_back(
            DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices, .base_vertex = 1});
        commands.emplace_back(CopyTextureToBuffer{
            .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        ASSERT_TRUE(number) << number.error();
        ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
        EXPECT_EQ(Texel(0, 0), discards ? kBlueTexel : 0xFF00'FFFFU);
        EXPECT_EQ(Texel(kSize - 1, 0), kBlueTexel);
    }
}

// A game's barrier between draws goes on rendering, but where the draws before it or after it write
// storage: then it comes between them. What a draw stored, a copy after it reads.
TEST_F(TranslatedDrawTest, OrdersWhatDrawsStoreAtBarriers) {
    constexpr std::uint64_t kDriver = 0x900;
    constexpr std::uint64_t kStorage = 0x880;
    constexpr std::uint64_t kAddress = 0x7'0000'0000;
    ASSERT_EQ(kDriver % device_->uniform_alignment(), 0U);
    Put(kStorage, std::array<std::uint32_t, 2>{kGreenTexel, 0});
    Put(kDriver + 0x510, std::array<std::uint64_t, 2>{kAddress, 0x10});
    const std::vector<std::byte> vertex =
        StageBytes(kVertexHeader, 0, {Ald(0, 0x80, 2), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), AstPosition(0), kExit});
    // The fragment stage copies its storage buffer's first word to the second.
    const std::vector<std::byte> fragment =
        StageBytes(kFragmentHeader, 0xF,
                   {MovCbuf(8, 0, 0x510), MovCbuf(9, 0, 0x514), Ldg(0, 8, 0), Stg(0, 8, 4), Mov32i(0, Bits(1.0F)),
                    Mov32i(1, 0), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), kExit});
    std::array<biwa::shader::StageCode, 2> codes = {
        biwa::shader::StageCode{.stage = biwa::shader::Stage::kVertex, .bytes = vertex},
        biwa::shader::StageCode{.stage = biwa::shader::Stage::kFragment, .bytes = fragment}};
    codes[0].inputs[0] = biwa::shader::InputType::kFloat;
    const biwa::Result<std::vector<biwa::shader::Translated>> translated = biwa::shader::TranslateProgram(codes);
    ASSERT_TRUE(translated) << translated.error();
    const biwa::shader::Translated& stores = translated->at(1);
    const auto storing = std::make_shared<Program>(
        biwa::gpu::TranslatedStage{.spirv = translated->at(0).spirv, .inputs = translated->at(0).inputs},
        biwa::gpu::TranslatedStage{
            .spirv = stores.spirv,
            .storage = {{.index = 0, .binding = stores.storage_buffers.at(0).binding, .written = true}},
            .constants = {
                {.binding = stores.constant_buffers.at(0).binding, .pool = pool_, .offset = kDriver, .size = 0x600}}});
    const DrawIndexed draw{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices, .base_vertex = 1};
    const BindProgram plain{.program = program_};
    const BindProgram stored{.program = storing};
    const auto renderings = [&](const std::vector<biwa::gpu::Command>& draws) {
        Put(kStorage + 4, std::array<std::uint32_t, 1>{0});
        std::vector<biwa::gpu::Command> commands = Prepared();
        commands.emplace_back(biwa::gpu::BindStorageBuffer{
            .stage = biwa::gpu::Stage::kFragment, .index = 0, .pool = pool_, .offset = kStorage, .size = 0x10});
        commands.insert(commands.end(), draws.begin(), draws.end());
        commands.emplace_back(biwa::gpu::CopyBufferToTexture{
            .pool = pool_, .offset = kStorage + 4, .texture = texture_, .width = 1, .height = 1});
        commands.emplace_back(CopyTextureToBuffer{
            .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
        const std::uint64_t before = device_->stats().renderings;
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        return device_->stats().renderings - before;
    };
    EXPECT_EQ(renderings({plain, draw, biwa::gpu::Barrier{}, draw}), 1U);
    EXPECT_EQ(Texel(0, 0), 0U);
    EXPECT_EQ(renderings({plain, draw, biwa::gpu::Barrier{}, stored, draw}), 2U);
    EXPECT_EQ(Texel(0, 0), kGreenTexel);
    EXPECT_EQ(renderings({stored, draw, biwa::gpu::Barrier{}, draw, biwa::gpu::Barrier{}, plain, draw}), 3U);
    EXPECT_EQ(Texel(0, 0), kGreenTexel);
}

// The alpha test: a fragment is kept where its alpha (here the constants', 0.5) compares with the
// reference as the colour state says. The program is translated again once for each function and
// reference, and drawn as it is where there is no test.
TEST_F(TranslatedDrawTest, KeepsTheFragmentsThatPassTheAlphaTest) {
    using biwa::gpu::CompareOp;
    using biwa::gpu::SetAlphaReference;
    using biwa::gpu::SetColorState;
    Put(kConstants, std::array<float, 4>{1.0F, 0.0F, 0.0F, 0.5F});
    const std::vector<std::byte> vertex =
        StageBytes(kVertexHeader, 0, {Ald(0, 0x80, 2), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), AstPosition(0), kExit});
    const std::vector<std::byte> fragment = StageBytes(
        kFragmentHeader, 0xF, {MovCbuf(0, 1, 0), MovCbuf(1, 1, 4), MovCbuf(2, 1, 8), MovCbuf(3, 1, 12), kExit});
    std::array<biwa::shader::StageCode, 2> codes = {
        biwa::shader::StageCode{.stage = biwa::shader::Stage::kVertex, .bytes = vertex},
        biwa::shader::StageCode{.stage = biwa::shader::Stage::kFragment, .bytes = fragment}};
    codes[0].inputs[0] = biwa::shader::InputType::kFloat;
    biwa::Result<std::vector<biwa::shader::Translated>> plain = biwa::shader::TranslateProgram(codes);
    ASSERT_TRUE(plain) << plain.error();
    int retranslated = 0;
    const auto program = [&](const Program::Retranslate& again) {
        return std::make_shared<Program>(
            biwa::gpu::TranslatedStage{.spirv = (*plain)[0].spirv, .inputs = (*plain)[0].inputs},
            biwa::gpu::TranslatedStage{.spirv = (*plain)[1].spirv,
                                       .constants = {{.binding = (*plain)[1].constant_buffers.at(0).binding,
                                                      .pool = pool_,
                                                      .offset = kConstants,
                                                      .size = (*plain)[1].constant_buffers.at(0).size}}},
            again);
    };
    const std::shared_ptr<Program> tested =
        program([&](const biwa::gpu::ProgramVariant& variant) -> biwa::Result<std::vector<std::vector<std::uint32_t>>> {
            ++retranslated;
            if (!variant.alpha_test) {
                return biwa::Fail(Errc::kInvalidArgument, "no alpha test");
            }
            codes[1].alpha_test = {.function = static_cast<biwa::shader::AlphaFunction>(variant.alpha_test->compare),
                                   .reference = std::bit_cast<float>(variant.alpha_test->reference)};
            biwa::Result<std::vector<biwa::shader::Translated>> again = biwa::shader::TranslateProgram(codes);
            if (!again) {
                return std::unexpected(std::move(again).error());
            }
            return std::vector<std::vector<std::uint32_t>>{(*again)[0].spirv, (*again)[1].spirv};
        });
    const auto list = [&](const std::shared_ptr<Program>& bound, CompareOp compare, float reference) {
        std::vector<biwa::gpu::Command> commands = Prepared();
        commands.at(2) = BindProgram{.program = bound};
        commands.emplace_back(SetAlphaReference{.reference = reference});
        commands.emplace_back(SetColorState{.alpha_test = compare});
        commands.emplace_back(
            DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices, .base_vertex = 1});
        commands.emplace_back(CopyTextureToBuffer{
            .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
        return commands;
    };
    const auto kept = [&](CompareOp compare, float reference) {
        const biwa::Result<std::uint64_t> number = Submit(list(tested, compare, reference));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        EXPECT_EQ(Texel(kSize - 1, 0), kBlueTexel);
        return Texel(0, 0) != kBlueTexel;
    };
    EXPECT_TRUE(kept(CompareOp::kAlways, 0.0F));
    EXPECT_EQ(retranslated, 0);
    const std::array<std::array<bool, 3>, 7> expected = {{{false, false, false},  // never
                                                          {false, false, true},   // less
                                                          {false, true, false},   // equal
                                                          {false, true, true},    // less or equal
                                                          {true, false, false},   // greater
                                                          {true, false, true},    // not equal
                                                          {true, true, false}}};  // greater or equal
    const std::array<float, 3> references = {0.25F, 0.5F, 0.75F};
    for (int time = 0; time < 2; ++time) {
        for (std::size_t op = 0; op < expected.size(); ++op) {
            for (std::size_t i = 0; i < references.size(); ++i) {
                EXPECT_EQ(kept(static_cast<CompareOp>(op), references.at(i)), expected.at(op).at(i))
                    << op << " with " << references.at(i);
            }
        }
        EXPECT_EQ(retranslated, 21);  // once each
    }
    EXPECT_TRUE(kept(CompareOp::kAlways, 0.0F));
    const biwa::Result<std::uint64_t> refused = Submit(list(program({}), CompareOp::kGreater, 0.5F));
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().message(), "the alpha test for a program that is not translated again for it");
}

// A depth-stencil target, cleared to 1, and the depth test: a red quad over the whole target at
// depth 0.5, then green halves at 0.75 (left: behind it, so not drawn) and 0.25 (right: drawn);
// then, with the test off, nothing is tested: the left half at 0.75 in green again is drawn.
TEST_F(TranslatedDrawTest, TestsDepthAgainstADepthStencilTarget) {
    const std::shared_ptr<Program> green = MakeProgram(3, kGreenConstants);
    ASSERT_TRUE(green);
    Put(kGreenConstants, std::array<float, 4>{0.0F, 1.0F, 0.0F, 1.0F});
    // (x, y, z): the whole target, its left half and its right half, at their depths.
    Put(kVertices,
        std::array<float, 36>{-1.0F, -1.0F, 0.5F,  1.0F, -1.0F, 0.5F,  -1.0F, 1.0F, 0.5F,  1.0F, 1.0F, 0.5F,
                              -1.0F, -1.0F, 0.75F, 0.0F, -1.0F, 0.75F, -1.0F, 1.0F, 0.75F, 0.0F, 1.0F, 0.75F,
                              0.0F,  -1.0F, 0.25F, 1.0F, -1.0F, 0.25F, 0.0F,  1.0F, 0.25F, 1.0F, 1.0F, 0.25F});
    const auto depth = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    const auto quad = [&](std::int32_t base_vertex) {
        return DrawIndexed{
            .type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices, .base_vertex = base_vertex};
    };
    const std::vector<biwa::gpu::Command> commands = {
        SetRenderTargets{.colors = {texture_}, .depth_stencil = depth},
        ClearColor{.color = {0.0F, 0.0F, 1.0F, 1.0F}, .mask = 0xF},
        biwa::gpu::ClearDepthStencil{.depth = 1.0F},
        SetViewport{.width = kSize, .height = kSize},
        SetScissor{.width = kSize, .height = kSize},
        SetVertexAttributes{.attributes = {{.location = 0, .format = VertexFormat::kFloat3}}},
        SetVertexStreams{.streams = {{.stride = 12}}},
        BindVertexBuffer{.stream = 0, .pool = pool_, .offset = kVertices, .size = 144},
        biwa::gpu::SetDepthState{.test = true, .write = true, .compare = biwa::gpu::CompareOp::kLess},
        BindProgram{.program = MakeProgram(3, kConstants)},
        quad(0),
        BindProgram{.program = green},
        quad(4),
        quad(8),
        CopyTextureToBuffer{.texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback}};
    biwa::Result<std::uint64_t> number = Submit(commands);
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            EXPECT_EQ(Texel(x, y), x < kSize / 2 ? kRedTexel : kGreenTexel) << x << ", " << y;
        }
    }

    number = Submit({biwa::gpu::SetDepthState{.test = false}, quad(4),
                     CopyTextureToBuffer{
                         .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback}});
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Texel(0, 0), kGreenTexel);
    EXPECT_EQ(Texel(kSize - 1, 0), kGreenTexel);

    EXPECT_FALSE(Submit({biwa::gpu::ClearDepthStencil{.stencil_mask = 0xF}}));
    EXPECT_FALSE(Submit({SetRenderTargets{.colors = {depth}}}));
}

// A location the vertex shader reads where the draw has no attribute reads (0, 0, 0, 1): the program
// is translated again without it. Here attribute 1 is the colour, and the left half is drawn black.
TEST_F(TranslatedDrawTest, ReadsLocationsWithNoAttributeAsZeroZeroZeroOne) {
    const std::vector<std::byte> vertex = StageBytes(
        kVertexHeader, 0,
        {Ald(0, 0x80, 2), Ald(4, 0x90, 4), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), AstPosition(0), Ast(4, 0x80), kExit});
    const std::vector<std::byte> fragment =
        StageBytes(kFragmentHeader, 0xF, {Ipa(0, 0x80), Ipa(1, 0x84), Ipa(2, 0x88), Ipa(3, 0x8C), kExit});
    const auto translate = [&](biwa::shader::InputType second) -> biwa::Result<std::vector<biwa::shader::Translated>> {
        biwa::shader::StageCode vertex_code{.stage = biwa::shader::Stage::kVertex, .bytes = vertex};
        vertex_code.inputs[0] = biwa::shader::InputType::kFloat;
        vertex_code.inputs[1] = second;
        const std::array<biwa::shader::StageCode, 2> codes = {
            vertex_code, biwa::shader::StageCode{.stage = biwa::shader::Stage::kFragment, .bytes = fragment}};
        return biwa::shader::TranslateProgram(codes);
    };
    biwa::Result<std::vector<biwa::shader::Translated>> floats = translate(biwa::shader::InputType::kFloat);
    ASSERT_TRUE(floats) << floats.error();
    EXPECT_EQ((*floats)[0].inputs, (std::vector<std::uint32_t>{0, 1}));
    const auto program = std::make_shared<Program>(
        biwa::gpu::TranslatedStage{.spirv = (*floats)[0].spirv, .inputs = (*floats)[0].inputs},
        biwa::gpu::TranslatedStage{.spirv = (*floats)[1].spirv},
        [&](const biwa::gpu::ProgramVariant& variant) -> biwa::Result<std::vector<std::vector<std::uint32_t>>> {
            EXPECT_EQ(variant.inputs.at(1), biwa::gpu::InputKind::kNone);
            biwa::Result<std::vector<biwa::shader::Translated>> without = translate(biwa::shader::InputType::kNone);
            if (!without) {
                return std::unexpected(std::move(without).error());
            }
            return std::vector<std::vector<std::uint32_t>>{(*without)[0].spirv, (*without)[1].spirv};
        });
    std::vector<biwa::gpu::Command> commands = Prepared();
    commands.at(2) = BindProgram{.program = program};
    commands.emplace_back(
        DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices, .base_vertex = 1});
    commands.emplace_back(
        CopyTextureToBuffer{.texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
    const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Texel(0, 0), 0xFF00'0000U);
    EXPECT_EQ(Texel(kSize - 1, 0), kBlueTexel);
}

// Instanced draws: the left half's quad, its x moved right by the instance ID (as the shader sees it,
// from 0, whatever the first instance) or by an attribute read once each instance (from the first
// instance on). Two instances from 0 cover the whole target; one from 1 covers the left half by its
// ID, the right half by its attribute.
TEST_F(TranslatedDrawTest, DrawsInstances) {
    const auto make = [&](std::uint32_t offset) -> std::shared_ptr<Program> {
        const std::vector<std::byte> vertex =
            StageBytes(kVertexHeader, 0,
                       {Ald(0, 0x80, 2), Ald(4, offset, 1), Mov32i(2, 0), Mov32i(3, Bits(1.0F)),
                        offset == 0x2F8 ? I2f(4, 4) : kNop, Fadd(0, 0, 4), AstPosition(0), kExit});
        const std::vector<std::byte> fragment = StageBytes(
            kFragmentHeader, 0xF, {MovCbuf(0, 1, 0), MovCbuf(1, 1, 4), MovCbuf(2, 1, 8), MovCbuf(3, 1, 12), kExit});
        biwa::shader::StageCode vertex_code{.stage = biwa::shader::Stage::kVertex, .bytes = vertex};
        vertex_code.inputs[0] = biwa::shader::InputType::kFloat;
        vertex_code.inputs[1] = biwa::shader::InputType::kFloat;
        const std::array<biwa::shader::StageCode, 2> codes = {
            vertex_code, biwa::shader::StageCode{.stage = biwa::shader::Stage::kFragment, .bytes = fragment}};
        biwa::Result<std::vector<biwa::shader::Translated>> translated = biwa::shader::TranslateProgram(codes);
        EXPECT_TRUE(translated) << translated.error();
        if (!translated) {
            return nullptr;
        }
        const biwa::shader::Translated& fragment_stage = (*translated)[1];
        return std::make_shared<Program>(
            biwa::gpu::TranslatedStage{.spirv = (*translated)[0].spirv, .inputs = (*translated)[0].inputs},
            biwa::gpu::TranslatedStage{.spirv = fragment_stage.spirv,
                                       .constants = {{.binding = fragment_stage.constant_buffers.at(0).binding,
                                                      .pool = pool_,
                                                      .offset = kConstants,
                                                      .size = fragment_stage.constant_buffers.at(0).size}}});
    };
    const std::shared_ptr<Program> by_id = make(0x2F8);        // InstanceId
    const std::shared_ptr<Program> by_attribute = make(0x90);  // generic attribute 1
    ASSERT_TRUE(by_id && by_attribute);
    const auto& stages = by_attribute->translated();
    if (!stages) {
        FAIL() << "the program is not translated";
    }
    EXPECT_EQ(stages->at(0).inputs, (std::vector<std::uint32_t>{0, 1}));
    Put(kVertices, std::array<float, 8>{-1.0F, -1.0F, 0.0F, -1.0F, -1.0F, 1.0F, 0.0F, 1.0F});
    Put(kGreenConstants, std::array<float, 3>{9.0F, 0.0F, 1.0F});  // per instance from 0: unused, 0, 1
    const auto drawn = [&](const std::shared_ptr<Program>& program, std::uint32_t instances,
                           std::uint32_t first_instance) {
        std::vector<biwa::gpu::Command> commands = Prepared();
        commands.at(2) = BindProgram{.program = program};
        commands.at(6) =
            SetVertexAttributes{.attributes = {{.location = 0, .format = VertexFormat::kFloat2},
                                               {.location = 1, .stream = 1, .format = VertexFormat::kFloat1}}};
        commands.at(7) = SetVertexStreams{.streams = {{.stride = 8}, {.stride = 4, .divisor = 1}}};
        commands.at(8) = BindVertexBuffer{.stream = 0, .pool = pool_, .offset = kVertices, .size = 32};
        commands.emplace_back(BindVertexBuffer{.stream = 1, .pool = pool_, .offset = kGreenConstants + 4, .size = 8});
        commands.emplace_back(DrawIndexed{.type = IndexType::kU16,
                                          .count = 6,
                                          .pool = pool_,
                                          .offset = kIndices,
                                          .instances = instances,
                                          .first_instance = first_instance});
        commands.emplace_back(CopyTextureToBuffer{
            .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        return std::pair{Texel(0, 0), Texel(kSize - 1, kSize - 1)};
    };
    EXPECT_EQ(drawn(by_id, 2, 0), std::pair(kRedTexel, kRedTexel));
    EXPECT_EQ(drawn(by_id, 1, 1), std::pair(kRedTexel, kBlueTexel));
    EXPECT_EQ(drawn(by_attribute, 2, 0), std::pair(kRedTexel, kRedTexel));
    EXPECT_EQ(drawn(by_attribute, 1, 1), std::pair(kBlueTexel, kRedTexel));
    std::vector<biwa::gpu::Command> refused = Prepared();
    refused.at(7) = SetVertexStreams{.streams = {{.stride = 8, .divisor = 2}}};
    const biwa::Result<std::uint64_t> number = Submit(std::move(refused));
    ASSERT_FALSE(number);
    EXPECT_EQ(number.error().message(), "a vertex stream read once each 2 instances");
}

// Polygon offsets: a red quad over the whole target at depth 0.5, then a green one at the same depth
// with the depth test LESS, drawn only where its depths are offset toward the viewer: by 1000 of the
// depth target's smallest steps, not when offsets are off, not when the offset is clamped to almost
// nothing, and not by a slope factor alone (the quad is flat).
TEST_F(TranslatedDrawTest, OffsetsPolygonDepths) {
    const std::shared_ptr<Program> green = MakeProgram(3, kGreenConstants);
    ASSERT_TRUE(green);
    Put(kGreenConstants, std::array<float, 4>{0.0F, 1.0F, 0.0F, 1.0F});
    Put(kVertices, std::array<float, 12>{-1.0F, -1.0F, 0.5F, 1.0F, -1.0F, 0.5F, -1.0F, 1.0F, 0.5F, 1.0F, 1.0F, 0.5F});
    const auto depth = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    const DrawIndexed quad{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices};
    const auto drawn = [&](bool offset, biwa::gpu::SetDepthBias bias) {
        const biwa::Result<std::uint64_t> number = Submit({
            SetRenderTargets{.colors = {texture_}, .depth_stencil = depth},
            ClearColor{.color = {0.0F, 0.0F, 1.0F, 1.0F}, .mask = 0xF},
            biwa::gpu::ClearDepthStencil{.depth = 1.0F},
            SetViewport{.width = kSize, .height = kSize},
            SetScissor{.width = kSize, .height = kSize},
            SetVertexAttributes{.attributes = {{.location = 0, .format = VertexFormat::kFloat3}}},
            SetVertexStreams{.streams = {{.stride = 12}}},
            BindVertexBuffer{.stream = 0, .pool = pool_, .offset = kVertices, .size = 48},
            biwa::gpu::SetDepthState{.test = true, .write = true, .compare = biwa::gpu::CompareOp::kLess},
            biwa::gpu::SetCullState{},
            biwa::gpu::SetDepthBias{},
            BindProgram{.program = MakeProgram(3, kConstants)},
            quad,
            biwa::gpu::SetCullState{.offset = offset},
            bias,
            BindProgram{.program = green},
            quad,
            CopyTextureToBuffer{
                .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback},
        });
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        EXPECT_EQ(Texel(0, 0), Texel(kSize - 1, kSize - 1));
        return Texel(0, 0);
    };
    EXPECT_EQ(drawn(false, {}), kRedTexel);
    EXPECT_EQ(drawn(true, {.constant = -1000.0F}), kGreenTexel);
    EXPECT_EQ(drawn(false, {.constant = -1000.0F}), kRedTexel);
    EXPECT_EQ(drawn(true, {.constant = -1000.0F, .clamp = -1e-12F}), kRedTexel);
    EXPECT_EQ(drawn(true, {.slope = -1000.0F}), kRedTexel);
}

// Primitives: the left half as a triangle strip and as a fan of four vertices each, and a line
// across the target's middle, one row of pixels.
TEST_F(TranslatedDrawTest, DrawsStripsFansAndLines) {
    const auto drawn = [&](biwa::gpu::Primitive primitive, std::array<float, 8> vertices) {
        Put(kVertices, vertices);
        std::vector<biwa::gpu::Command> commands = Prepared();
        commands.at(8) = BindVertexBuffer{.stream = 0, .pool = pool_, .offset = kVertices, .size = 32};
        commands.emplace_back(
            Draw{.primitive = primitive, .count = primitive == biwa::gpu::Primitive::kLines ? 2U : 4U});
        commands.emplace_back(CopyTextureToBuffer{
            .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        std::vector<std::uint32_t> red_rows(kSize);
        std::uint32_t red = 0;
        std::uint32_t left = 0;
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                if (Texel(x, y) == kRedTexel) {
                    ++red;
                    ++red_rows.at(y);
                    left += x < kSize / 2 ? 1 : 0;
                }
            }
        }
        return std::tuple{red, left, std::ranges::count(red_rows, 0U)};
    };
    constexpr std::uint32_t kHalf = kSize * kSize / 2;
    EXPECT_EQ(drawn(biwa::gpu::Primitive::kTriangleStrip, {-1.0F, -1.0F, 0.0F, -1.0F, -1.0F, 1.0F, 0.0F, 1.0F}),
              std::tuple(kHalf, kHalf, 0));
    EXPECT_EQ(drawn(biwa::gpu::Primitive::kTriangleFan, {-1.0F, -1.0F, 0.0F, -1.0F, 0.0F, 1.0F, -1.0F, 1.0F}),
              std::tuple(kHalf, kHalf, 0));
    // A line through the middle of row 8 from the bottom (y = 1/16), from x -1 to 1: 16 pixels of one row.
    EXPECT_EQ(drawn(biwa::gpu::Primitive::kLines, {-1.0F, 0.0625F, 1.0F, 0.0625F, 0.0F, 0.0F, 0.0F, 0.0F}),
              std::tuple(kSize, kSize / 2, static_cast<std::ptrdiff_t>(kSize - 1)));
}

// Depth clamping: a quad past the far plane (z 1.5, as GL's) is clipped away, unless depths are
// clamped, when it is drawn.
TEST_F(TranslatedDrawTest, ClampsDepthsInsteadOfClipping) {
    Put(kVertices, std::array<float, 12>{-1.0F, -1.0F, 1.5F, 1.0F, -1.0F, 1.5F, -1.0F, 1.0F, 1.5F, 1.0F, 1.0F, 1.5F});
    const auto drawn = [&](bool clamp) {
        std::vector<biwa::gpu::Command> commands = Prepared();
        commands.at(2) = BindProgram{.program = MakeProgram(3, kConstants)};
        commands.at(6) = SetVertexAttributes{.attributes = {{.location = 0, .format = VertexFormat::kFloat3}}};
        commands.at(7) = SetVertexStreams{.streams = {{.stride = 12}}};
        commands.at(8) = BindVertexBuffer{.stream = 0, .pool = pool_, .offset = kVertices, .size = 48};
        commands.emplace_back(biwa::gpu::SetDepthClamp{.clamp = clamp});
        commands.emplace_back(DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices});
        commands.emplace_back(CopyTextureToBuffer{
            .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        return Texel(kSize / 2, kSize / 2);
    };
    EXPECT_EQ(drawn(false), kBlueTexel);
    EXPECT_EQ(drawn(true), kRedTexel);
}

TEST_F(TranslatedDrawTest, RefusesDrawsWithoutTheVerticesTheProgramReads) {
    const auto refused = [&](std::vector<biwa::gpu::Command> commands) {
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        return number ? std::string("submitted") : number.error().message();
    };
    const SetViewport viewport{.width = kSize, .height = kSize};
    const SetScissor scissor{.width = kSize, .height = kSize};
    const SetRenderTargets targets{.colors = {texture_}};
    EXPECT_EQ(refused({targets, BindProgram{.program = program_}, viewport, scissor, Draw{.count = 3}}),
              "a draw whose vertex shader reads location 0, where no vertex attribute is");
    EXPECT_EQ(refused({targets, BindProgram{.program = program_}, viewport, scissor,
                       SetVertexAttributes{.attributes = {{.location = 0}}}, Draw{.count = 3}}),
              "a draw reading vertex stream 0 of 0");
    EXPECT_EQ(refused({targets, BindProgram{.program = program_}, viewport, scissor,
                       SetVertexAttributes{.attributes = {{.location = 0}}},
                       SetVertexStreams{.streams = {{.stride = 16}}}, Draw{.count = 3}}),
              "a draw with no vertex buffer for stream 0");
    EXPECT_EQ(refused({SetVertexAttributes{.attributes = {{.location = 0, .stream = 16}}}}),
              "a vertex attribute at location 0, 0 bytes into stream 16");
    EXPECT_EQ(refused({BindVertexBuffer{.stream = 0, .pool = pool_, .offset = 0xFF0, .size = 0x20}}),
              "vertex buffer 0: 0x20 bytes at 0xff0 of a pool of 0x1000");
    std::vector<biwa::gpu::Command> commands = Prepared();
    commands.emplace_back(DrawIndexed{.type = IndexType::kU32, .count = 6, .pool = pool_, .offset = 0xFF0});
    EXPECT_EQ(refused(std::move(commands)), "6 indices of 4 bytes at 0xff0 of a pool of 0x1000");
    commands = Prepared();
    commands.emplace_back(DrawIndexed{.type = IndexType::kU8, .count = 6, .pool = pool_, .offset = kIndices});
    EXPECT_EQ(refused(std::move(commands)), "a draw with 8-bit indices");
    EXPECT_EQ(device_->submitted(), 0U);
}

}  // namespace
