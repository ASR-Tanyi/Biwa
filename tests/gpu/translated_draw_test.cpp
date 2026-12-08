// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Draws with synthetic Maxwell programs translated to SPIR-V, as a game's first draws are: vertices
// from a vertex buffer through an index buffer, the colour from the program's own constants (its
// constant buffer 1). On the machine's Vulkan device (skipped without one), checked texel by texel.

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"
#include "biwa/shader/translate.h"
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
    std::vector<std::byte> storage_ = std::vector<std::byte>(0x1000);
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
