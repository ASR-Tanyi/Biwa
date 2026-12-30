// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Draws with Biwa's own shaders on the machine's Vulkan device (skipped without one), checked texel
// by texel, and the shaders themselves: compiled from their sources as they are now, and valid
// SPIR-V (where spirv-val is installed).

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/core/hex.h"
#include "biwa/core/sha256.h"
#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"
#include "biwa/platform/process.h"
#include "page_memory.h"
#include "shaders.h"

namespace {

using biwa::Errc;
using biwa::gpu::BindProgram;
using biwa::gpu::BindUniformBuffer;
using biwa::gpu::ClearColor;
using biwa::gpu::CommandList;
using biwa::gpu::CopyTextureToBuffer;
using biwa::gpu::Device;
using biwa::gpu::Draw;
using biwa::gpu::Pool;
using biwa::gpu::Program;
using biwa::gpu::SetRenderTargets;
using biwa::gpu::SetScissor;
using biwa::gpu::SetViewport;
using biwa::gpu::Shader;
using biwa::gpu::Stage;
using biwa::gpu::Texture;
using biwa::gpu::UpdateBuffer;

constexpr std::uint64_t kForever = ~std::uint64_t{0};
constexpr std::uint32_t kSize = 16;
constexpr std::uint32_t kRedTexel = 0xFF00'00FF;
constexpr std::uint32_t kBlueTexel = 0xFFFF'0000;
constexpr std::uint64_t kUniforms = 0x100;
constexpr std::uint64_t kReadback = 0x400;

std::vector<std::byte> Floats(std::array<float, 4> values) {
    std::vector<std::byte> bytes(sizeof values);
    std::memcpy(bytes.data(), values.data(), sizeof values);
    return bytes;
}

class DrawTest : public ::testing::Test {
   protected:
    void SetUp() override {
        biwa::Result<std::unique_ptr<Device>> made = Device::Create();
        if (!made) {
            ASSERT_EQ(made.error().code(), Errc::kUnsupported) << made.error();
            GTEST_SKIP() << made.error();
        }
        device_ = std::move(*made);
        device_->ImportAhead(*pool_, memory_.block());
    }

    // The triangle's list: a blue clear, red uniforms, the draw, and a copy back.
    std::vector<biwa::gpu::Command> Triangle(SetScissor scissor) const {
        return {
            SetRenderTargets{.colors = {texture_}},
            ClearColor{.color = {0.0F, 0.0F, 1.0F, 1.0F}, .mask = 0xF},
            UpdateBuffer{.pool = pool_, .offset = kUniforms, .data = Floats({1.0F, 0.0F, 0.0F, 1.0F})},
            BindProgram{.program = program_},
            BindUniformBuffer{.stage = Stage::kFragment, .index = 0, .pool = pool_, .offset = kUniforms, .size = 16},
            SetViewport{.width = kSize, .height = kSize},
            scissor,
            Draw{.first = 0, .count = 3},
            CopyTextureToBuffer{
                .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback}};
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
    std::shared_ptr<Program> program_ = std::make_shared<Program>(Shader::kCornerTriangle, Shader::kUniformColor);
};

// The triangle (0, 0), (16, 0), (0, 16) in texels covers the texels whose centres are inside it:
// x + y < 15. Those with x + y == 15 have their centre on its edge, which the rasteriser's rules
// decide; the rest stay as cleared.
TEST_F(DrawTest, DrawsTheTriangleInItsUniformColour) {
    const biwa::Result<std::uint64_t> number = Submit(Triangle(SetScissor{.width = kSize, .height = kSize}));
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            if (x + y < kSize - 1) {
                EXPECT_EQ(Texel(x, y), kRedTexel) << x << ", " << y;
            } else if (x + y > kSize - 1) {
                EXPECT_EQ(Texel(x, y), kBlueTexel) << x << ", " << y;
            } else {
                EXPECT_TRUE(Texel(x, y) == kRedTexel || Texel(x, y) == kBlueTexel) << x << ", " << y;
            }
        }
    }
}

// A uniform buffer the shader reads where the game has bound none reads zeros, as the console's GPU
// reads a constant buffer that is not enabled; the statistics count it.
TEST_F(DrawTest, ReadsZerosWhereNoUniformBufferIsBound) {
    std::vector<biwa::gpu::Command> commands = Triangle(SetScissor{.width = kSize, .height = kSize});
    ASSERT_EQ(std::erase_if(commands, [](const auto& each) { return std::holds_alternative<BindUniformBuffer>(each); }),
              1U);
    const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Texel(0, 0), 0U);
    EXPECT_EQ(Texel(kSize - 1, kSize - 1), kBlueTexel);
    EXPECT_EQ(device_->stats().uniforms_unbound, 1U);

    // Bound, it is read.
    const biwa::Result<std::uint64_t> bound = Submit(Triangle(SetScissor{.width = kSize, .height = kSize}));
    ASSERT_TRUE(bound) << bound.error();
    ASSERT_EQ(device_->WaitFor(*bound, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Texel(0, 0), kRedTexel);
    EXPECT_EQ(device_->stats().uniforms_unbound, 1U);
}

// Culling, as NVN gives it: the corner triangle, counter-clockwise in GL's window coordinates (its
// corners (-1, -1), (1, -1), (-1, 1) in order), is drawn with no culling or its back culled while
// counter-clockwise is the front, and culled as a front face, as a back face once clockwise is the
// front, and with both faces culled.
// --stats' counts: what the submissions asked of the GPU, the host's time recording them, and the
// GPU's time running them (every device tested has timestamps on its graphics queue).
TEST_F(DrawTest, CountsWhatItRecordsAndTheTimeItTakes) {
    for (int i = 0; i < 2; ++i) {
        const biwa::Result<std::uint64_t> number = Submit(Triangle(SetScissor{.width = kSize, .height = kSize}));
        ASSERT_TRUE(number) << number.error();
        ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    }
    const Device::Stats stats = device_->stats();
    EXPECT_EQ(stats.draws, 2U);
    EXPECT_EQ(stats.dispatches, 0U);
    EXPECT_EQ(stats.renderings, 2U);  // the clear and the draw in one: the uniforms' update between waits
    EXPECT_GT(stats.barriers, 0U);
    EXPECT_EQ(stats.target_copies, 0U);
    EXPECT_EQ(stats.uploads, 0U);  // the target is the GPU's: nothing to upload
    EXPECT_GT(stats.record_ns, 0U);
    EXPECT_GT(stats.gpu_ns, 0U);
}

// Uniforms updated between draws: each draw reads them as they were for it, in one rendering, and
// the pool is left as the last update left it; barriers between change nothing. An update of a
// part of what a draw reads is made before it, in a rendering of its own.
TEST_F(DrawTest, GoesOnRenderingThroughUpdatesAndBarriers) {
    const auto column = [](std::int32_t x) { return SetScissor{.x = x, .width = 1, .height = kSize}; };
    const auto color = [&](std::array<float, 4> values) {
        return UpdateBuffer{.pool = pool_, .offset = kUniforms, .data = Floats(values)};
    };
    const std::vector<std::byte> one = Floats({1.0F, 1.0F, 1.0F, 1.0F});
    const auto drawn = [&](const std::vector<biwa::gpu::Command>& between, bool updated = true) {
        std::vector<biwa::gpu::Command> commands = Triangle(column(0));
        if (!updated) {
            commands.erase(commands.begin() + 2);  // the uniforms stay as they are
        }
        const auto draw = commands.end() - 1;
        commands.insert(draw, between.begin(), between.end());
        const Device::Stats before = device_->stats();
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        return device_->stats().renderings - before.renderings;
    };
    const Draw draw{.first = 0, .count = 3};
    EXPECT_EQ(drawn({color({0.0F, 1.0F, 0.0F, 1.0F}), column(1), draw, biwa::gpu::Barrier{},
                     color({0.0F, 1.0F, 1.0F, 1.0F}), column(2), draw, column(3), draw}),
              1U);
    EXPECT_EQ(Texel(0, 0), kRedTexel);
    EXPECT_EQ(Texel(1, 0), 0xFF00'FF00U);
    EXPECT_EQ(Texel(2, 0), 0xFFFF'FF00U);
    EXPECT_EQ(Texel(3, 0), 0xFFFF'FF00U);
    EXPECT_EQ(Texel(4, 0), kBlueTexel);
    EXPECT_EQ(std::memcmp(storage_.data() + kUniforms, Floats({0.0F, 1.0F, 1.0F, 1.0F}).data(), 16), 0);

    // Parts that together are all of it, one of them over another's middle, are read so; the
    // green alone is not.
    const auto part = [&](std::uint64_t word, std::uint64_t words) {
        return UpdateBuffer{.pool = pool_,
                            .offset = kUniforms + (word * 4),
                            .data = {one.begin(), one.begin() + static_cast<std::ptrdiff_t>(words * 4)}};
    };
    const UpdateBuffer middle{.pool = pool_, .offset = kUniforms + 4, .data = std::vector<std::byte>(8, std::byte{0})};
    EXPECT_EQ(drawn({part(0, 4), middle, column(1), draw}), 1U);
    EXPECT_EQ(Texel(0, 0), kRedTexel);
    EXPECT_EQ(Texel(1, 0), kRedTexel);
    EXPECT_EQ(drawn({part(0, 2), part(1, 3), middle, part(2, 1), column(1), draw}), 1U);
    EXPECT_EQ(Texel(1, 0), 0xFFFF'00FFU);
    EXPECT_EQ(std::memcmp(storage_.data() + kUniforms, Floats({1.0F, 0.0F, 1.0F, 1.0F}).data(), 16), 0);
    EXPECT_EQ(drawn({part(1, 1), column(1), draw}, false), 2U);
    EXPECT_EQ(Texel(0, 0), 0xFFFF'00FFU);
    EXPECT_EQ(Texel(1, 0), 0xFFFF'FFFFU);
}

// A submission whose draws need pipelines not made yet is recorded again once they all are: it draws
// what it would have, and counts as once.
TEST_F(DrawTest, MakesTheNewPipelinesOfASubmissionTogether) {
    const auto column = [](std::int32_t x) { return SetScissor{.x = x, .width = 1, .height = kSize}; };
    const auto color = [&](std::array<float, 4> values) {
        return UpdateBuffer{.pool = pool_, .offset = kUniforms, .data = Floats(values)};
    };
    std::vector<biwa::gpu::Command> commands = Triangle(column(0));
    commands.insert(commands.end() - 1,
                    {column(1), color({0.0F, 1.0F, 0.0F, 1.0F}),
                     Draw{.primitive = biwa::gpu::Primitive::kTriangleStrip, .first = 0, .count = 3}, column(2),
                     biwa::gpu::SetDepthClamp{.clamp = true}, Draw{.first = 0, .count = 3}, column(3),
                     color({0.0F, 1.0F, 1.0F, 1.0F}),
                     Draw{.primitive = biwa::gpu::Primitive::kTriangleStrip, .first = 0, .count = 3}});
    for (const std::uint64_t made : {4U, 0U}) {
        const Device::Stats before = device_->stats();
        const biwa::Result<std::uint64_t> number = Submit(commands);
        ASSERT_TRUE(number) << number.error();
        ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
        const Device::Stats after = device_->stats();
        EXPECT_EQ(after.pipelines_at_draws - before.pipelines_at_draws, made);
        EXPECT_EQ(after.draws - before.draws, 4U);
        EXPECT_EQ(after.renderings - before.renderings, 1U);
        EXPECT_EQ(Texel(0, 0), kRedTexel);
        EXPECT_EQ(Texel(1, 0), 0xFF00'FF00U);
        EXPECT_EQ(Texel(2, 0), 0xFF00'FF00U);
        EXPECT_EQ(Texel(3, 0), 0xFFFF'FF00U);
        EXPECT_EQ(Texel(4, 0), kBlueTexel);
        commands.insert(commands.begin(), biwa::gpu::SetDepthClamp{.clamp = false});
    }
}

// The GPU's time by pass, with what each drew: renderings by what they draw into, and a small one by
// its program too.
TEST_F(DrawTest, TimesPasses) {
    using Pass = Device::Pass;
    ASSERT_TRUE(device_->TimePasses());
    const biwa::Result<std::uint64_t> none = Submit({});
    ASSERT_TRUE(none) << none.error();
    std::vector<biwa::gpu::Command> commands = Triangle(SetScissor{.width = kSize, .height = kSize});
    commands.insert(commands.end() - 1, 3, Draw{.first = 0, .count = 3});
    for (int i = 0; i < 2; ++i) {  // the first submission is recorded twice, its pipeline missing at first
        const biwa::Result<std::uint64_t> number = Submit(commands);
        ASSERT_TRUE(number) << number.error();
        ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    }
    const std::vector<Pass> passes = device_->TakePasses();
    const auto of = [&](Pass::Kind kind) {
        return std::ranges::find(passes, kind, [](const Pass& pass) { return pass.key.kind; });
    };
    const auto rendering = of(Pass::Kind::kRendering);
    ASSERT_NE(rendering, passes.end());
    EXPECT_EQ(rendering->key.width, kSize);
    EXPECT_EQ(rendering->key.height, kSize);
    EXPECT_EQ(rendering->key.colors, std::vector{texture_->desc().format});
    EXPECT_EQ(rendering->key.program, 0U);  // of more than a few draws
    EXPECT_EQ(rendering->passes, 2U);
    EXPECT_EQ(rendering->draws, 8U);
    EXPECT_EQ(rendering->vertices, 24U);
    EXPECT_GT(rendering->fragments, 0U);
    EXPECT_GT(rendering->ns, 0U);
    ASSERT_EQ(rendering->programs.size(), 1U);
    EXPECT_EQ(rendering->programs.begin()->second, 8U);
    const auto copy = of(Pass::Kind::kCopy);
    ASSERT_NE(copy, passes.end());
    EXPECT_EQ(copy->draws, 0U);
    EXPECT_TRUE(device_->TakePasses().empty());
}

// A pool of constants: draws read it as the last update before each left it, and it has no buffer
// for anything else to use. A submission refused leaves it as it was.
TEST_F(DrawTest, ReadsPoolsOfConstantsAsEachDrawFoundThem) {
    const auto constants = std::make_shared<Pool>(0x20, true);
    const auto color = [&](std::array<float, 4> values) {
        return UpdateBuffer{.pool = constants, .offset = 0x10, .data = Floats(values)};
    };
    const BindUniformBuffer bind{.stage = Stage::kFragment, .index = 0, .pool = constants, .offset = 0x10, .size = 16};
    const auto drawn = [&](const std::vector<biwa::gpu::Command>& more) {
        std::vector<biwa::gpu::Command> commands = Triangle(SetScissor{.width = 1, .height = kSize});
        commands.insert(commands.end() - 1, more.begin(), more.end());
        return Submit(std::move(commands));
    };
    const std::vector<biwa::gpu::Command> second = {SetScissor{.x = 1, .width = 1, .height = kSize},
                                                    Draw{.first = 0, .count = 3}};
    biwa::Result<std::uint64_t> number =
        drawn({bind, color({0.0F, 1.0F, 0.0F, 1.0F}), second[0], second[1], color({0.0F, 1.0F, 1.0F, 1.0F})});
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Texel(0, 0), kRedTexel);
    EXPECT_EQ(Texel(1, 0), 0xFF00'FF00U);

    const biwa::Result<std::uint64_t> refused =
        drawn({color({1.0F, 1.0F, 1.0F, 1.0F}),
               biwa::gpu::CopyBufferToTexture{.pool = constants, .texture = texture_, .width = 1, .height = 1}});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().message(), "a pool of constants used as anything but a uniform buffer");
    number = drawn({bind, second[0], second[1]});
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Texel(1, 0), 0xFFFF'FF00U);
}

TEST_F(DrawTest, CullsFacesAsNvnWindsThem) {
    using biwa::gpu::CullFace;
    using biwa::gpu::SetCullState;
    const auto drawn = [&](SetCullState cull) {
        std::vector<biwa::gpu::Command> commands = Triangle(SetScissor{.width = kSize, .height = kSize});
        commands.insert(commands.begin() + 1, cull);
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        return Texel(0, 0) == kRedTexel;
    };
    EXPECT_TRUE(drawn({}));
    EXPECT_TRUE(drawn({.cull = CullFace::kBack}));
    EXPECT_FALSE(drawn({.cull = CullFace::kFront}));
    EXPECT_FALSE(drawn({.cull = CullFace::kBack, .front_counter_clockwise = false}));
    EXPECT_TRUE(drawn({.cull = CullFace::kFront, .front_counter_clockwise = false}));
    EXPECT_FALSE(drawn({.cull = CullFace::kFrontAndBack}));
}

// Blending, as NVN's colour and blend states set it: half-transparent red over the blue clear by its
// alpha (0x80 of each, give or take the rounding), its alpha as drawn; then the constant colour's
// alpha as the factor, and the function kept while blending is off draws red alone.
TEST_F(DrawTest, BlendsAsTheBlendStateSays) {
    using biwa::gpu::BlendFactor;
    using biwa::gpu::SetBlendColor;
    using biwa::gpu::SetBlendFunction;
    using biwa::gpu::SetColorState;
    const auto drawn = [&](std::vector<biwa::gpu::Command> blend) {
        std::vector<biwa::gpu::Command> commands = Triangle(SetScissor{.width = kSize, .height = kSize});
        std::get<UpdateBuffer>(commands[2]).data = Floats({1.0F, 0.0F, 0.0F, 0.5F});
        commands.insert(commands.begin() + 1, blend.begin(), blend.end());
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        return Texel(0, 0);
    };
    const auto near = [](std::uint32_t texel, std::array<std::uint32_t, 4> expected) {
        for (std::uint32_t i = 0; i < 4; ++i) {
            const auto channel = static_cast<std::int32_t>((texel >> (8 * i)) & 0xFF);
            if (std::abs(channel - static_cast<std::int32_t>(expected.at(i))) > 1) {
                return false;
            }
        }
        return true;
    };
    const SetBlendFunction over{
        .function = {.src_color = BlendFactor::kSrcAlpha, .dst_color = BlendFactor::kOneMinusSrcAlpha}};
    const std::uint32_t over_blue = drawn({over, SetColorState{.blended = 1}});
    EXPECT_TRUE(near(over_blue, {0x80, 0, 0x80, 0x80})) << std::hex << over_blue;
    const SetBlendFunction constant{
        .function = {.src_color = BlendFactor::kConstantAlpha, .dst_color = BlendFactor::kOneMinusConstantAlpha}};
    const std::uint32_t quarter =
        drawn({constant, SetColorState{.blended = 1}, SetBlendColor{.color = {0.0F, 0.0F, 0.0F, 0.25F}}});
    EXPECT_TRUE(near(quarter, {0x40, 0, 0xBF, 0x80})) << std::hex << quarter;
    EXPECT_EQ(drawn({over, SetColorState{.blended = 0}}), 0x8000'00FFU);
}

// The channels a mask leaves out keep what the target held, blending or not; each target has its own.
TEST_F(DrawTest, WritesTheChannelsItsMasksSay) {
    using biwa::gpu::SetChannelMasks;
    using biwa::gpu::SetColorState;
    const auto drawn = [&](SetChannelMasks masks, std::uint32_t blended = 0) {
        std::vector<biwa::gpu::Command> commands = Triangle(SetScissor{.width = kSize, .height = kSize});
        std::get<UpdateBuffer>(commands[2]).data = Floats({1.0F, 1.0F, 0.0F, 0.0F});  // over blue, opaque
        commands.insert(commands.begin() + 1, {masks, SetColorState{.blended = blended}});
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        return Texel(0, 0);
    };
    EXPECT_EQ(drawn({}), 0x0000'FFFFU);
    EXPECT_EQ(drawn({.masks = {0x1}}), 0xFFFF'00FFU);  // red alone
    EXPECT_EQ(drawn({.masks = {0xA}}), 0x00FF'FF00U);  // green and alpha
    EXPECT_EQ(drawn({.masks = {0x0}}), kBlueTexel);
    EXPECT_EQ(drawn({.masks = {0x1}}, 1), 0xFFFF'00FFU);  // blended as ONE and ZERO
    // Two targets, the second's green alone (its shader draws the first only, but the masks differ).
    const auto second = std::make_shared<Texture>(biwa::gpu::TextureDesc{.width = kSize, .height = kSize});
    std::vector<biwa::gpu::Command> commands = Triangle(SetScissor{.width = kSize, .height = kSize});
    commands[0] = SetRenderTargets{.colors = {texture_, second}};
    commands.insert(commands.begin() + 1, {SetChannelMasks{.masks = {0x9, 0x0}}, SetColorState{}});
    const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Texel(0, 0), 0xFFFF'00FFU);  // red and alpha over blue
    EXPECT_FALSE(Submit({SetChannelMasks{.masks = {0x10}}}));
}

// Logic ops work on the bits of a normalized target, in blending's place: red (0xFF0000FF) with the
// blue clear (0xFFFF0000).
TEST_F(DrawTest, CombinesColoursAsTheLogicOpSays) {
    using biwa::gpu::LogicOp;
    using biwa::gpu::SetColorState;
    const auto drawn = [&](std::optional<LogicOp> op) -> std::optional<std::uint32_t> {
        std::vector<biwa::gpu::Command> commands = Triangle(SetScissor{.width = kSize, .height = kSize});
        commands.insert(commands.begin() + 1, SetColorState{.blended = 1, .logic_op = op});
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        if (!number) {
            EXPECT_EQ(number.error().code(), Errc::kUnsupported) << number.error();
            return std::nullopt;
        }
        EXPECT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
        return Texel(0, 0);
    };
    EXPECT_EQ(drawn(std::nullopt), kRedTexel);
    if (!drawn(LogicOp::kCopy)) {
        GTEST_SKIP() << "the device has no logic ops";
    }
    EXPECT_EQ(drawn(LogicOp::kCopy), kRedTexel);
    EXPECT_EQ(drawn(LogicOp::kXor), 0x00FF'00FFU);
    EXPECT_EQ(drawn(LogicOp::kAnd), 0xFF00'0000U);
    EXPECT_EQ(drawn(LogicOp::kOrInverted), 0xFFFF'FF00U);
    EXPECT_EQ(drawn(LogicOp::kNoOp), kBlueTexel);
    EXPECT_EQ(drawn(LogicOp::kClear), 0U);
    EXPECT_EQ(drawn(LogicOp::kSet), 0xFFFF'FFFFU);
}

// The stencil test against a depth-stencil target's stencil, cleared to 1: EQUAL to 1 draws, to 2
// does not; ALWAYS, replacing with 3, draws and leaves 3, which EQUAL to 3 then finds, as does EQUAL
// to 1 through a compare mask of 1; the test off draws whatever the values.
TEST_F(DrawTest, TestsTheStencil) {
    using biwa::gpu::CompareOp;
    using biwa::gpu::SetStencilState;
    using biwa::gpu::SetStencilValue;
    using biwa::gpu::StencilOp;
    const auto depth = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    const auto value = [](SetStencilValue::Which which, std::uint32_t number) {
        return SetStencilValue{.which = which, .value = number};
    };
    const auto drawn = [&](std::vector<biwa::gpu::Command> stencil, bool clear) {
        std::vector<biwa::gpu::Command> commands = Triangle(SetScissor{.width = kSize, .height = kSize});
        commands[0] = SetRenderTargets{.colors = {texture_}, .depth_stencil = depth};
        commands.insert(commands.begin() + 2, stencil.begin(), stencil.end());
        if (clear) {
            commands.insert(commands.begin() + 1, biwa::gpu::ClearDepthStencil{.write_depth = false, .stencil = 1});
        }
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        return Texel(0, 0) == kRedTexel;
    };
    using Which = SetStencilValue::Which;
    const auto test = [](CompareOp compare, StencilOp pass = StencilOp::kKeep) {
        const biwa::gpu::StencilFace face{.compare = compare, .pass = pass};
        return SetStencilState{.test = true, .front = face, .back = face};
    };
    EXPECT_TRUE(drawn({test(CompareOp::kEqual), value(Which::kReference, 1)}, true));
    EXPECT_FALSE(drawn({test(CompareOp::kEqual), value(Which::kReference, 2)}, true));
    EXPECT_TRUE(drawn({test(CompareOp::kAlways, StencilOp::kReplace), value(Which::kReference, 3)}, true));
    EXPECT_TRUE(drawn({test(CompareOp::kEqual), value(Which::kReference, 3)}, false));
    EXPECT_TRUE(drawn({test(CompareOp::kEqual), value(Which::kReference, 1), value(Which::kCompareMask, 1)}, false));
    EXPECT_TRUE(drawn({SetStencilState{}, value(Which::kReference, 2), value(Which::kCompareMask, 0xFF)}, true));
}

// Multisampled targets, resolved into the texture read back: 4 samples a texel, which every
// Vulkan device has. The triangle's diagonal covers two samples of each texel on it (x + y == 15), half
// red, half the clear's blue; the sample mask draws into the samples it names alone; and alpha to
// coverage into as many as the alpha says.
class MultisampleTest : public DrawTest {
   protected:
    static constexpr std::uint32_t kSamples = 4;
    static std::shared_ptr<Texture> Target(biwa::gpu::Format format) {
        return std::make_shared<Texture>(
            biwa::gpu::TextureDesc{.width = kSize, .height = kSize, .format = format, .samples = kSamples});
    }
    static biwa::gpu::BlitTexture Resolve(const std::shared_ptr<Texture>& from, const std::shared_ptr<Texture>& to) {
        const biwa::gpu::Rect whole{.width = kSize, .height = kSize};
        return {.source = from, .from = whole, .destination = to, .to = whole};
    }
    // The triangle's list into the multisampled target, `state` set before its draw, then the resolve.
    std::vector<biwa::gpu::Command> Multisampled(const std::vector<biwa::gpu::Command>& state) const {
        std::vector<biwa::gpu::Command> commands = Triangle(SetScissor{.width = kSize, .height = kSize});
        commands[0] = SetRenderTargets{.colors = {target_}};
        commands.insert(commands.end() - 1, Resolve(target_, texture_));
        commands.insert(commands.begin() + 7, state.begin(), state.end());
        return commands;
    }
    void Run(std::vector<biwa::gpu::Command> commands) {
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        ASSERT_TRUE(number) << number.error();
        ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    }
    std::string Refused(std::vector<biwa::gpu::Command> commands) {
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        return number ? std::string("submitted") : number.error().message();
    }
    // How many of a texel's samples are red (the others blue), as its resolved red says.
    std::uint32_t RedSamples(std::uint32_t x, std::uint32_t y) const {
        const std::uint32_t red = Texel(x, y) & 0xFF;
        const std::uint32_t blue = (Texel(x, y) >> 16) & 0xFF;
        const std::uint32_t samples = ((red * kSamples) + 127) / 255;
        EXPECT_NEAR(red, samples * 255.0 / kSamples, 1.0);
        EXPECT_NEAR(blue, 255.0 - (samples * 255.0 / kSamples), 1.0);
        return samples;
    }

    std::shared_ptr<Texture> target_ = Target(biwa::gpu::Format::kRgba8Unorm);
};

TEST_F(MultisampleTest, ResolvesTheSamplesDrawnTo) {
    for (int time = 0; time < 2; ++time) {  // drawn into again after it was resolved
        Run(Multisampled({}));
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                EXPECT_EQ(RedSamples(x, y), x + y < kSize - 1 ? 4U : (x + y == kSize - 1 ? 2U : 0U)) << x << ", " << y;
            }
        }
    }
}

TEST_F(MultisampleTest, DrawsIntoTheSamplesOfItsMaskAndCoverage) {
    using biwa::gpu::SetAlphaToCoverage;
    using biwa::gpu::SetSampleMask;
    for (const auto& [mask, samples] : std::to_array<std::pair<std::uint32_t, std::uint32_t>>(
             {{0x1, 1}, {0x6, 2}, {0xFFFF'FFFD, 3}, {0x10, 0}, {0xFFFF'FFFF, 4}})) {
        Run(Multisampled({SetSampleMask{.mask = mask}}));
        EXPECT_EQ(RedSamples(0, 0), samples) << mask;
    }
    const auto covered = [&](float alpha, bool enable) {
        std::vector<biwa::gpu::Command> commands = Multisampled({SetAlphaToCoverage{.enable = enable}});
        std::get<UpdateBuffer>(commands[2]).data = Floats({1.0F, 0.0F, 0.0F, alpha});
        Run(std::move(commands));
        return RedSamples(0, 0);
    };
    EXPECT_EQ(covered(0.0F, true), 0U);
    EXPECT_EQ(covered(1.0F, true), 4U);
    const std::uint32_t half = covered(0.5F, true);  // which samples, and just how many, is the device's
    EXPECT_GT(half, 0U);
    EXPECT_LT(half, 4U);
    EXPECT_EQ(covered(0.0F, false), 4U);
    // Neither does anything to a target of one sample a texel.
    std::vector<biwa::gpu::Command> single = Triangle(SetScissor{.width = kSize, .height = kSize});
    single.insert(single.begin() + 7, {SetSampleMask{.mask = 0}, SetAlphaToCoverage{.enable = true}});
    std::get<UpdateBuffer>(single[2]).data = Floats({1.0F, 0.0F, 0.0F, 0.0F});
    Run(std::move(single));
    EXPECT_EQ(Texel(0, 0), 0x0000'00FFU);
}

// A multisampled depth-stencil target, cleared to 0.75 and 1 and drawn to at 0.25 and 3, resolved:
// what a draw into a target of one sample then finds in the triangle is 0.25 and 3.
TEST_F(MultisampleTest, ResolvesDepthAndStencil) {
    using biwa::gpu::CompareOp;
    using biwa::gpu::SetDepthRange;
    using biwa::gpu::SetDepthState;
    using biwa::gpu::SetStencilState;
    using biwa::gpu::SetStencilValue;
    using biwa::gpu::StencilOp;
    const std::shared_ptr<Texture> samples = Target(biwa::gpu::Format::kDepth24Stencil8);
    const auto depth = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    const auto stencil = [](CompareOp compare, StencilOp pass) {
        const biwa::gpu::StencilFace face{.compare = compare, .pass = pass};
        return SetStencilState{.test = true, .front = face, .back = face};
    };
    const auto reference = [](std::uint32_t value) {
        return SetStencilValue{.which = SetStencilValue::Which::kReference, .value = value};
    };
    std::vector<biwa::gpu::Command> commands =
        Multisampled({biwa::gpu::ClearDepthStencil{.depth = 0.75F, .stencil = 1},
                      SetDepthRange{.min_depth = 0.25F, .max_depth = 0.25F},
                      SetDepthState{.test = true, .write = true, .compare = CompareOp::kLess},
                      stencil(CompareOp::kAlways, StencilOp::kReplace), reference(3)});
    commands[0] = SetRenderTargets{.colors = {target_}, .depth_stencil = samples};
    commands.insert(commands.end() - 1, Resolve(samples, depth));
    Run(std::move(commands));
    EXPECT_EQ(RedSamples(0, 0), 4U);
    const auto drawn = [&](float at, std::uint32_t value) {
        std::vector<biwa::gpu::Command> list = Triangle(SetScissor{.width = kSize, .height = kSize});
        list[0] = SetRenderTargets{.colors = {texture_}, .depth_stencil = depth};
        list.insert(list.begin() + 7, {SetDepthRange{.min_depth = at, .max_depth = at},
                                       SetDepthState{.test = true, .write = false, .compare = CompareOp::kEqual},
                                       stencil(CompareOp::kEqual, StencilOp::kKeep), reference(value)});
        Run(std::move(list));
        return Texel(0, 0) == kRedTexel;
    };
    EXPECT_TRUE(drawn(0.25F, 3));
    EXPECT_FALSE(drawn(0.75F, 3));
    EXPECT_FALSE(drawn(0.25F, 1));
}

TEST_F(MultisampleTest, RefusesWhatItCannotDo) {
    const auto make = [](biwa::gpu::TextureDesc desc) { return std::make_shared<Texture>(desc); };
    const auto depth = make({.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    const ClearColor clear{.color = {}, .mask = 0xF};
    EXPECT_EQ(Refused({SetRenderTargets{.colors = {target_}, .depth_stencil = depth}, clear}),
              "render targets of different samples a texel");
    EXPECT_EQ(Refused({SetRenderTargets{.colors = {make({.width = 4, .height = 4, .samples = 3})}}, clear}),
              "a texture of 3 samples a texel, of 1 levels and 0 slices, in format 0");
    EXPECT_EQ(Refused({CopyTextureToBuffer{.texture = target_, .width = 1, .height = 1, .pool = pool_}}),
              "clears, copies and presentations of multisampled textures are not handled yet");
    biwa::gpu::BlitTexture part = Resolve(target_, texture_);
    part.from.width = part.to.width = 8;
    const std::string only = "(multisampled textures are only resolved, whole, into one of their size and format)";
    EXPECT_EQ(Refused({part}), "a blit of 8 x 16 texels of 4 samples in format 0 to 8 x 16 of 1 in format 0 " + only);
    EXPECT_EQ(Refused({Resolve(texture_, target_)}),
              "a blit of 16 x 16 texels of 1 samples in format 0 to 16 x 16 of 4 in format 0 " + only);
}

// One program into a UNORM and an sRGB target: the same linear 0.5 grey, cleared and drawn, is 0x80
// in the first and 0xBC (0.5 encoded) in the second; alpha is never encoded.
TEST_F(DrawTest, DrawsIntoSrgbTargetsEncoded) {
    auto srgb = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kRgba8Srgb});
    const auto grey = [&](const std::shared_ptr<Texture>& target, std::uint64_t offset) {
        return std::vector<biwa::gpu::Command>{
            SetRenderTargets{.colors = {target}},
            ClearColor{.color = {0.5F, 0.5F, 0.5F, 0.5F}, .mask = 0xF},
            UpdateBuffer{.pool = pool_, .offset = kUniforms, .data = Floats({0.5F, 0.5F, 0.5F, 1.0F})},
            BindProgram{.program = program_},
            BindUniformBuffer{.stage = Stage::kFragment, .index = 0, .pool = pool_, .offset = kUniforms, .size = 16},
            SetViewport{.width = kSize, .height = kSize},
            SetScissor{.width = kSize, .height = kSize},
            Draw{.first = 0, .count = 3},
            CopyTextureToBuffer{.texture = target, .width = kSize, .height = kSize, .pool = pool_, .offset = offset}};
    };
    std::vector<biwa::gpu::Command> both = grey(texture_, kReadback);
    for (biwa::gpu::Command& command : grey(srgb, 0)) {
        both.push_back(std::move(command));
    }
    const biwa::Result<std::uint64_t> number = Submit(std::move(both));
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    const auto near = [](std::uint32_t texel, std::uint32_t expected) {
        for (int shift = 0; shift < 32; shift += 8) {
            const int a = static_cast<int>((texel >> shift) & 0xFF);
            const int b = static_cast<int>((expected >> shift) & 0xFF);
            if (a - b > 1 || b - a > 1) {
                return false;
            }
        }
        return true;
    };
    const auto srgb_texel = [&](std::uint32_t x, std::uint32_t y) {
        std::uint32_t texel = 0;
        std::memcpy(&texel, storage_.data() + (std::uint64_t{4} * ((y * kSize) + x)), sizeof texel);
        return texel;
    };
    EXPECT_PRED2(near, Texel(0, 0), 0xFF80'8080U);                  // drawn
    EXPECT_PRED2(near, Texel(kSize - 1, kSize - 1), 0x8080'8080U);  // cleared
    EXPECT_PRED2(near, srgb_texel(0, 0), 0xFFBC'BCBCU);
    EXPECT_PRED2(near, srgb_texel(kSize - 1, kSize - 1), 0x80BC'BCBCU);
}

TEST_F(DrawTest, DrawsOnlyInsideTheScissor) {
    const biwa::Result<std::uint64_t> number = Submit(Triangle(SetScissor{.x = 4, .y = 2, .width = 3, .height = 20}));
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Texel(4, 2), kRedTexel);
    EXPECT_EQ(Texel(6, 8), kRedTexel);
    EXPECT_EQ(Texel(3, 2), kBlueTexel);   // left of it
    EXPECT_EQ(Texel(7, 2), kBlueTexel);   // right of it
    EXPECT_EQ(Texel(5, 1), kBlueTexel);   // above it
    EXPECT_EQ(Texel(6, 12), kBlueTexel);  // inside it, outside the triangle
}

// A draw reads the pool as the game left it when submitting (here, uniforms the game wrote itself
// in a pool nothing else names), and renders over what the target held from an earlier submission.
TEST_F(DrawTest, ReadsThePoolAndKeepsTheTargetAsTheGameLeftThem) {
    const biwa::Result<std::uint64_t> cleared =
        Submit({SetRenderTargets{.colors = {texture_}}, ClearColor{.color = {1.0F, 0.0F, 0.0F, 1.0F}, .mask = 0xF}});
    ASSERT_TRUE(cleared) << cleared.error();
    std::vector<std::byte> uniforms = Floats({0.0F, 0.0F, 1.0F, 1.0F});
    auto uniform_pool = std::make_shared<Pool>(std::span(uniforms));
    const biwa::Result<std::uint64_t> drawn =
        Submit({BindProgram{.program = program_},
                BindUniformBuffer{.stage = Stage::kFragment, .index = 0, .pool = uniform_pool, .offset = 0, .size = 16},
                SetViewport{.width = kSize, .height = kSize}, SetScissor{.width = kSize, .height = kSize},
                Draw{.first = 0, .count = 3},
                CopyTextureToBuffer{
                    .texture = texture_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback}});
    ASSERT_TRUE(drawn) << drawn.error();
    ASSERT_EQ(device_->WaitFor(*drawn, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Texel(0, 0), kBlueTexel);  // drawn
    EXPECT_EQ(Texel(13, 0), kBlueTexel);
    EXPECT_EQ(Texel(15, 15), kRedTexel);  // cleared before
    EXPECT_EQ(Texel(8, 9), kRedTexel);
}

// A rectangle of what the draw made, from (10, 3): texels whose x + y is 13, 14, 15 and 16.
TEST_F(DrawTest, CopiesARectangleOfWhatItDrew) {
    std::vector<biwa::gpu::Command> commands = Triangle(SetScissor{.width = kSize, .height = kSize});
    commands.back() = CopyTextureToBuffer{
        .texture = texture_, .x = 10, .y = 3, .width = 4, .height = 1, .pool = pool_, .offset = kReadback};
    const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Texel(0, 0), kRedTexel);
    EXPECT_EQ(Texel(1, 0), kRedTexel);
    EXPECT_EQ(Texel(3, 0), kBlueTexel);
    EXPECT_EQ(Texel(4, 0), 0U);  // past the copy
}

TEST_F(DrawTest, RefusesDrawsItCannotMake) {
    const auto refused = [&](std::vector<biwa::gpu::Command> commands) {
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        return number ? std::string("submitted") : number.error().message();
    };
    const SetRenderTargets targets{.colors = {texture_}};
    EXPECT_EQ(refused({targets, Draw{.count = 3}}), "a draw with no program bound");
    EXPECT_EQ(refused({targets, BindProgram{.program = program_}, Draw{.count = 3}}),
              "a draw before the viewport and the scissor were set");
    EXPECT_EQ(refused({BindProgram{.program = std::make_shared<Program>(Shader::kUniformColor, Shader::kUniformColor)},
                       SetViewport{.width = 1, .height = 1}, SetScissor{.width = 1, .height = 1},
                       BindUniformBuffer{.stage = Stage::kFragment, .pool = pool_, .size = 16}, Draw{.count = 3}}),
              "a program of shaders 2 and 2, not a vertex and a fragment one");
    EXPECT_EQ(refused({biwa::gpu::SetDepthRange{.min_depth = -1.0F, .max_depth = 1.0F}}), "a depth range from -1 to 1");
    const std::uint64_t alignment = device_->uniform_alignment();
    if (alignment > 1) {
        EXPECT_EQ(
            refused({BindUniformBuffer{.stage = Stage::kFragment, .pool = pool_, .offset = alignment / 2, .size = 16}}),
            std::format("a uniform buffer at {:#x} of a pool, which the device needs aligned to {:#x}", alignment / 2,
                        alignment));
    }
    EXPECT_EQ(device_->submitted(), 0U);

    // A refused submission keeps nothing it set: here, the viewport and the scissor.
    EXPECT_EQ(refused({targets, BindProgram{.program = program_}, SetViewport{.width = 1, .height = 1},
                       SetScissor{.width = 1, .height = 1}, biwa::gpu::SetDepthRange{.min_depth = 2.0F}}),
              "a depth range from 2 to 1");
    EXPECT_EQ(refused({targets, BindProgram{.program = program_}, Draw{.count = 3}}),
              "a draw before the viewport and the scissor were set");
}

// Every shader compiled into Biwa.
std::vector<biwa::gpu::CompiledShader> Shaders() {
    std::vector<biwa::gpu::CompiledShader> shaders(std::from_range, biwa::gpu::BuiltinShaders());
    shaders.push_back(biwa::gpu::AstcDecoderShader());
    return shaders;
}

TEST(ShaderTest, AreCompiledFromTheirSourcesAsTheyAreNow) {
    for (const biwa::gpu::CompiledShader& shader : Shaders()) {
        std::ifstream file(std::filesystem::path(BIWA_SOURCES) / shader.source, std::ios::binary);
        ASSERT_TRUE(file) << shader.source;
        std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        std::erase(text, '\r');  // as the build hashed it: LF line ends
        const biwa::Sha256Digest digest = biwa::Sha256Of(std::as_bytes(std::span(text)));
        EXPECT_EQ(biwa::ToHex(digest), shader.sha256)
            << shader.source << " changed: cmake --build <build> --target biwa_shaders";
        EXPECT_EQ(shader.spirv.front(), 0x0723'0203U);  // SPIR-V's magic
    }
}

TEST(ShaderTest, AreValidSpirv) {
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / "biwa_shader_test";
    std::filesystem::create_directories(directory);
    for (const biwa::gpu::CompiledShader& shader : Shaders()) {
        const std::filesystem::path path = directory / (std::string(shader.sha256) + ".spv");
        {
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char*>(shader.spirv.data()),
                      static_cast<std::streamsize>(shader.spirv.size_bytes()));
        }
        const std::array<std::string, 4> args = {"spirv-val", "--target-env", "vulkan1.3", path.string()};
        const biwa::Result<int> result = biwa::platform::RunProgram(args);
        if (!result) {
            std::filesystem::remove_all(directory);
            GTEST_SKIP() << "spirv-val: " << result.error();
        }
        EXPECT_EQ(*result, 0) << shader.source;
    }
    std::filesystem::remove_all(directory);
}

}  // namespace
