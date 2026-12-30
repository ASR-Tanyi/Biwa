// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Draws sampling textures, as a game's programs do: a translated fragment shader samples the
// texture bound at index 0, across a quad that maps each texel to one pixel of the target. The
// textures' texels start out block-linear in a pool (as a game's GPU reads them), or are what the GPU
// drew into them. On the machine's Vulkan device (skipped without one), checked pixel by pixel.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "astc_blocks.h"
#include "biwa/core/error.h"
#include "biwa/gpu/block_linear.h"
#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"
#include "biwa/shader/translate.h"
#include "decoded.h"
#include "page_memory.h"
#include "shader/maxwell.h"
#include "video_core/textures/astc.h"

namespace {

using biwa::Errc;
using biwa::gpu::BindImage;
using biwa::gpu::BindProgram;
using biwa::gpu::BindTexture;
using biwa::gpu::BindUniformBuffer;
using biwa::gpu::BindVertexBuffer;
using biwa::gpu::BlitTexture;
using biwa::gpu::BlockLinear;
using biwa::gpu::ClearColor;
using biwa::gpu::CommandList;
using biwa::gpu::CopyTextureToBuffer;
using biwa::gpu::Device;
using biwa::gpu::Dispatch;
using biwa::gpu::DrawIndexed;
using biwa::gpu::Format;
using biwa::gpu::IndexType;
using biwa::gpu::Pool;
using biwa::gpu::Program;
using biwa::gpu::SetRenderTargets;
using biwa::gpu::SetScissor;
using biwa::gpu::SetVertexAttributes;
using biwa::gpu::SetVertexStreams;
using biwa::gpu::SetViewport;
using biwa::gpu::Texture;
using biwa::gpu::TextureDesc;
using biwa::gpu::VertexFormat;
using biwa::gpu::ViewType;
using biwa::test::AstcBlock;
using biwa::test::kAstcBlockSizes;
using biwa::test::RandomAstcBlock;
using biwa::test::ValidAstc;
using namespace biwa::test::maxwell;  // NOLINT(google-build-using-namespace): the encoders

constexpr std::uint64_t kForever = ~std::uint64_t{0};
constexpr std::uint32_t kSize = 16;
constexpr std::uint64_t kVertices = 0x100;
constexpr std::uint64_t kIndices = 0x200;
constexpr std::uint64_t kReadback = 0x400;
constexpr std::uint64_t kUniforms = 0x800;   // a compute program's uniform buffers, 0x100 apart
constexpr std::uint64_t kTextures = 0x1000;  // the sampled textures' storage
constexpr std::uint32_t kRed = 0xFF00'00FF;
constexpr std::uint32_t kGreen = 0xFF00'FF00;
constexpr std::uint32_t kBlue = 0xFFFF'0000;
constexpr std::uint32_t kWhite = 0xFFFF'FFFF;

// Texel (x, y) of the pattern textures: R from x, G from y, B the layer.
std::uint32_t Pattern(std::uint32_t x, std::uint32_t y, std::uint32_t layer) {
    return 0xFF00'0000 | (layer << 16) | ((y * 16) << 8) | (x * 16);
}

class TextureTest : public ::testing::Test {
   protected:
    void SetUp() override {
        biwa::Result<std::unique_ptr<Device>> made = Device::Create(options_);
        if (!made) {
            ASSERT_EQ(made.error().code(), Errc::kUnsupported) << made.error();
            GTEST_SKIP() << made.error();
        }
        device_ = std::move(*made);
        device_->ImportAhead(*pool_, memory_.block());
        // Vertex: position from attribute 0, (u, v) from attribute 1 passed on as generic 0.
        // Fragment: the texture at index 0 (its handle at 0x20), sampled at (u, v).
        const std::vector<std::byte> vertex =
            StageBytes(kVertexHeader, 0,
                       {Ald(0, 0x80, 2), Ald(4, 0x90, 2), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), Mov32i(6, 0),
                        Mov32i(7, Bits(1.0F)), AstPosition(0), Ast(4, 0x80), kExit});
        const std::vector<std::byte> fragment =
            StageBytes(kFragmentHeader, 0xF, {Ipa(0, 0x80), Ipa(1, 0x84), Tex(0, 0, 0x20), kExit});
        biwa::shader::StageCode vertex_code{.stage = biwa::shader::Stage::kVertex, .bytes = vertex};
        vertex_code.inputs[0] = biwa::shader::InputType::kFloat;
        vertex_code.inputs[1] = biwa::shader::InputType::kFloat;
        const std::array<biwa::shader::StageCode, 2> codes = {
            vertex_code, biwa::shader::StageCode{.stage = biwa::shader::Stage::kFragment, .bytes = fragment}};
        biwa::Result<std::vector<biwa::shader::Translated>> translated = biwa::shader::TranslateProgram(codes);
        ASSERT_TRUE(translated) << translated.error();
        const biwa::shader::Translated& fragment_stage = (*translated)[1];
        ASSERT_EQ(fragment_stage.textures.size(), 1U);
        ASSERT_EQ(fragment_stage.textures[0].offset, 0x20U);
        program_ = std::make_shared<Program>(
            biwa::gpu::TranslatedStage{.spirv = (*translated)[0].spirv, .inputs = (*translated)[0].inputs},
            biwa::gpu::TranslatedStage{
                .spirv = fragment_stage.spirv,
                .textures = {{.index = 0, .binding = fragment_stage.textures[0].binding, .type = ViewType::k2D}}});

        // (x, y, u, v): the whole target, texel for pixel.
        Put(kVertices, std::array<float, 16>{-1.0F, -1.0F, 0.0F, 0.0F, 1.0F, -1.0F, 1.0F, 0.0F, -1.0F, 1.0F, 0.0F, 1.0F,
                                             1.0F, 1.0F, 1.0F, 1.0F});
        Put(kIndices, std::array<std::uint16_t, 6>{0, 1, 2, 2, 1, 3});
    }

    template <typename T, std::size_t N>
    void Put(std::uint64_t offset, const std::array<T, N>& values) {
        std::memcpy(storage_.data() + offset, values.data(), sizeof values);
    }
    // Writes format blocks into a texture's storage at kTextures, block-linear: `block(x, y, layer)`
    // gives the bytes of block (x, y) of level 0.
    template <typename Block>
    void Tile(const BlockLinear& texture, Block block) {
        const biwa::gpu::Layout layout = biwa::gpu::LayoutOf(texture);
        const biwa::gpu::LevelLayout& level = layout.levels[0];
        const std::uint64_t row_bytes = std::uint64_t{level.columns} * texture.bytes;
        const std::uint64_t gobs_across = (row_bytes + 63) / 64;
        const std::uint64_t block_gobs = std::uint64_t{1} << level.block_height;
        for (std::uint32_t layer = 0; layer < texture.layers; ++layer) {
            for (std::uint32_t y = 0; y < level.rows; ++y) {
                for (std::uint32_t x = 0; x < level.columns; ++x) {
                    const auto bytes = block(x, y, layer);
                    for (std::uint32_t i = 0; i < texture.bytes; ++i) {
                        const std::uint64_t byte = (std::uint64_t{x} * texture.bytes) + i;
                        const std::uint64_t at = (layout.layer_stride * layer) +
                                                 (y / (8 * block_gobs) * gobs_across * 512 * block_gobs) +
                                                 ((y / 8) % block_gobs * 512) + (byte / 64 * 512 * block_gobs) +
                                                 biwa::gpu::GobOffset(byte, y);
                        storage_[kTextures + at] = static_cast<std::byte>(bytes[i]);
                    }
                }
            }
        }
    }
    // A pattern texture (RGBA8): its texels in the pool, block-linear.
    std::shared_ptr<Texture> PatternTexture(std::uint32_t width, std::uint32_t height, std::uint32_t layers,
                                            bool storage = false) {
        const BlockLinear layout{.width = width, .height = height, .layers = layers};
        Tile(layout, [](std::uint32_t x, std::uint32_t y, std::uint32_t layer) {
            const std::uint32_t texel = Pattern(x, y, layer);
            std::array<std::uint8_t, 4> bytes{};
            std::memcpy(bytes.data(), &texel, 4);
            return bytes;
        });
        return std::make_shared<Texture>(
            TextureDesc{.width = width, .height = height, .layers = layers, .storage = storage},
            biwa::gpu::TextureStorage{.pool = pool_, .offset = kTextures, .layout = layout});
    }

    // Draws the quad sampling `bind` into the target (and `depth`, if any), `draws` times, then reads
    // the target back; after `before`.
    biwa::Result<std::uint64_t> Draw(const BindTexture& bind, std::vector<biwa::gpu::Command> before = {},
                                     std::shared_ptr<Texture> depth = nullptr, int draws = 1) {
        std::vector<biwa::gpu::Command> commands = std::move(before);
        commands.insert(
            commands.end(),
            {SetRenderTargets{.colors = {target_}, .depth_stencil = std::move(depth)},
             ClearColor{.color = {0.0F, 0.0F, 0.0F, 0.0F}, .mask = 0xF}, BindProgram{.program = program_},
             SetViewport{.width = kSize, .height = kSize}, SetScissor{.width = kSize, .height = kSize},
             SetVertexAttributes{.attributes = {{.location = 0, .format = VertexFormat::kFloat2},
                                                {.location = 1, .offset = 8, .format = VertexFormat::kFloat2}}},
             SetVertexStreams{.streams = {{.stride = 16}}},
             BindVertexBuffer{.stream = 0, .pool = pool_, .offset = kVertices, .size = 64}, bind});
        for (int i = 0; i < draws; ++i) {
            commands.emplace_back(DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices});
        }
        commands.emplace_back(CopyTextureToBuffer{
            .texture = target_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
        const std::vector<std::shared_ptr<const CommandList>> lists = {
            std::make_shared<const CommandList>(CommandList{.commands = std::move(commands)})};
        biwa::Result<std::uint64_t> number = device_->Submit(lists);
        if (number) {
            EXPECT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
        }
        return number;
    }
    std::uint32_t Pixel(std::uint32_t x, std::uint32_t y) const {
        std::uint32_t pixel = 0;
        std::memcpy(&pixel, storage_.data() + kReadback + (std::uint64_t{4} * ((y * kSize) + x)), sizeof pixel);
        return pixel;
    }
    static BindTexture Nearest(std::shared_ptr<Texture> texture, biwa::gpu::ViewDesc view = {}) {
        return {.stage = biwa::gpu::Stage::kFragment,
                .index = 0,
                .texture = std::move(texture),
                .view = view,
                .sampler = {.min = biwa::gpu::Filter::kNearest, .mag = biwa::gpu::Filter::kNearest}};
    }

    biwa::gpu::DeviceOptions options_;
    std::unique_ptr<Device> device_;
    PageMemory memory_{0x4000};  // the device uses it as its own, where it can
    std::span<std::byte> storage_ = memory_.span();
    std::shared_ptr<Pool> pool_ = std::make_shared<Pool>(std::span(storage_));
    std::shared_ptr<Texture> target_ = std::make_shared<Texture>(TextureDesc{.width = kSize, .height = kSize});
    std::shared_ptr<Program> program_;
};

// A 16 x 16 RGBA8 texture, block-linear in its pool: each pixel is its texel; so too filtered
// linearly and anisotropically (as far as the device does), at the texels' centres.
TEST_F(TextureTest, SamplesABlockLinearTexture) {
    const std::shared_ptr<Texture> texture = PatternTexture(kSize, kSize, 1);
    BindTexture filtered = Nearest(texture);
    filtered.sampler = {.anisotropy = 16.0F};
    for (const BindTexture& bind : {Nearest(texture), filtered}) {
        const biwa::Result<std::uint64_t> number = Draw(bind);
        ASSERT_TRUE(number) << number.error();
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                EXPECT_EQ(Pixel(x, y), Pattern(x, y, 0)) << x << ", " << y;
            }
        }
    }
}

// A texture's storage is checked once a submission, however many draws sample it.
TEST_F(TextureTest, ChecksATexturesStorageOnceASubmission) {
    const std::shared_ptr<Texture> texture = PatternTexture(kSize, kSize, 1);
    const std::uint64_t bytes = biwa::gpu::LayoutOf(BlockLinear{.width = kSize, .height = kSize, .layers = 1}).size;
    for (const int draws : {1, 3}) {
        const std::uint64_t before = device_->stats().hashed_bytes;
        const biwa::Result<std::uint64_t> number = Draw(Nearest(texture), {}, nullptr, draws);
        ASSERT_TRUE(number) << number.error();
        EXPECT_EQ(device_->stats().hashed_bytes - before, bytes) << draws;
        EXPECT_EQ(Pixel(9, 14), Pattern(9, 14, 0));
    }
}

// A texture in a pool the game's CPU does not reach is looked at once: as it is uploaded. What
// writes to its storage after all (the GPU, here; elsewhere in the pool is nothing to it) has it
// looked at in every submission from then on, and so has a pool the CPU reaches.
TEST_F(TextureTest, LooksAtConstantStorageOnce) {
    using biwa::gpu::CpuAccess;
    const std::uint64_t bytes = biwa::gpu::LayoutOf(BlockLinear{.width = kSize, .height = kSize, .layers = 1}).size;
    using Seen = std::array<std::uint64_t, 4>;  // bytes hashed, bytes taken as constant, changes, uploads
    const auto draw = [&](const std::shared_ptr<Texture>& texture) {
        const Device::Stats before = device_->stats();
        const biwa::Result<std::uint64_t> number = Draw(Nearest(texture));
        EXPECT_TRUE(number) << number.error();
        const Device::Stats after = device_->stats();
        return Seen{after.hashed_bytes - before.hashed_bytes, after.constant_bytes - before.constant_bytes,
                    after.textures_changed - before.textures_changed, after.uploads - before.uploads};
    };
    const std::shared_ptr<Texture> reached = PatternTexture(kSize, kSize, 1);
    EXPECT_EQ(draw(reached), (Seen{bytes, 0, 0, 1}));
    EXPECT_EQ(draw(reached), (Seen{bytes, 0, 0, 0}));
    storage_[kTextures] ^= std::byte{1};
    EXPECT_EQ(draw(reached), (Seen{bytes, 0, 1, 1}));

    pool_ = std::make_shared<Pool>(std::span(storage_), CpuAccess::kNone);
    const std::shared_ptr<Texture> constant = PatternTexture(kSize, kSize, 1);
    EXPECT_EQ(draw(constant), (Seen{bytes, 0, 0, 1}));
    EXPECT_EQ(draw(constant), (Seen{0, bytes, 0, 0}));  // the draws' readback writes elsewhere in the pool
    // The same storage seen as another texture is uploaded for itself.
    const std::shared_ptr<Texture> alias = PatternTexture(kSize, kSize, 1);
    EXPECT_EQ(draw(alias), (Seen{bytes, 0, 0, 1}));

    // The GPU writes its first texel: seen once the write is done.
    const std::vector<std::byte> white(4, std::byte{0xFF});
    const std::vector<std::shared_ptr<const CommandList>> lists = {std::make_shared<const CommandList>(
        CommandList{.commands = {biwa::gpu::UpdateBuffer{.pool = pool_, .offset = kTextures, .data = white}}})};
    const biwa::Result<std::uint64_t> number = device_->Submit(lists);
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(draw(constant), (Seen{bytes, 0, 1, 1}));
    EXPECT_EQ(Pixel(0, 0), kWhite);
    EXPECT_EQ(draw(constant), (Seen{bytes, 0, 0, 0}));
}

// The pages of a pool that stay as they are.
TEST(PoolTest, KnowsWhatIsConstant) {
    using biwa::gpu::CpuAccess;
    std::vector<std::byte> memory(0x4800);
    EXPECT_FALSE(Pool(std::span(memory)).Constant(0, 1));
    Pool pool(std::span(memory), CpuAccess::kNone);
    EXPECT_TRUE(pool.Constant(0, memory.size()));
    pool.Written(0x1FFF, 2);
    EXPECT_TRUE(pool.Constant(0, 0x1000));
    EXPECT_FALSE(pool.Constant(0xFFF, 2));
    EXPECT_FALSE(pool.Constant(0x2FFF, 1));
    EXPECT_TRUE(pool.Constant(0x3000, 0x1800));
    pool.Written(0x5000, 1);  // past its end
    pool.Written(0x4700, 0);
    EXPECT_TRUE(pool.Constant(0x3000, 0x1800));
    pool.Written(0x4700, 0x10000);  // as far as it goes
    EXPECT_FALSE(pool.Constant(0x4000, 1));
}

// A linear (pitch) texture: its rows 96 bytes apart, sampled as they are, and uploaded again when
// its storage changes; a pitch shorter than a row is refused.
TEST_F(TextureTest, SamplesALinearTexture) {
    constexpr std::uint32_t kPitch = 96;
    const auto put = [&](std::uint32_t x, std::uint32_t y, std::uint32_t texel) {
        std::memcpy(&storage_[kTextures + (std::uint64_t{y} * kPitch) + (std::uint64_t{x} * 4)], &texel, 4);
    };
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            put(x, y, Pattern(x, y, 0));
        }
    }
    const BlockLinear layout{.width = kSize, .height = kSize};
    const auto linear = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize},
        biwa::gpu::TextureStorage{.pool = pool_, .offset = kTextures, .layout = layout, .pitch = kPitch});
    biwa::Result<std::uint64_t> number = Draw(Nearest(linear));
    ASSERT_TRUE(number) << number.error();
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            EXPECT_EQ(Pixel(x, y), Pattern(x, y, 0)) << x << ", " << y;
        }
    }
    put(3, 5, 0xFF12'3456);
    number = Draw(Nearest(linear));
    ASSERT_TRUE(number) << number.error();
    EXPECT_EQ(Pixel(3, 5), 0xFF12'3456U);
    EXPECT_EQ(Pixel(4, 5), Pattern(4, 5, 0));

    const auto narrow = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize},
        biwa::gpu::TextureStorage{.pool = pool_, .offset = kTextures, .layout = layout, .pitch = 32});
    number = Draw(Nearest(narrow));
    ASSERT_FALSE(number);
    EXPECT_EQ(number.error().code(), Errc::kUnsupported);
}

// B5G6R5: R in the low 5 bits of each 16-bit texel, B in the top 5, as a game's RGB565 textures
// hold them. Block-linear and linear, red (left), blue (top right) and green (bottom right) each
// land where they belong.
TEST_F(TextureTest, SamplesB5G6R5Textures) {
    const auto word = [](std::uint32_t x, std::uint32_t y) -> std::uint16_t {
        return x < kSize / 2 ? 0x001F : (y < kSize / 2 ? 0xF800 : 0x07E0);
    };
    const auto expected = [](std::uint32_t x, std::uint32_t y) -> std::uint32_t {
        return x < kSize / 2 ? 0xFF00'00FF : (y < kSize / 2 ? 0xFFFF'0000 : 0xFF00'FF00);
    };
    const BlockLinear layout{.width = kSize, .height = kSize, .bytes = 2};
    Tile(layout, [&](std::uint32_t x, std::uint32_t y, std::uint32_t /*layer*/) {
        std::array<std::uint8_t, 4> bytes{};
        const std::uint16_t texel = word(x, y);
        std::memcpy(bytes.data(), &texel, sizeof texel);
        return bytes;
    });
    const TextureDesc desc{.width = kSize, .height = kSize, .format = Format::kB5G6R5Unorm};
    biwa::Result<std::uint64_t> number = Draw(Nearest(std::make_shared<Texture>(
        desc, biwa::gpu::TextureStorage{.pool = pool_, .offset = kTextures, .layout = layout})));
    ASSERT_TRUE(number) << number.error();
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            EXPECT_EQ(Pixel(x, y), expected(x, y)) << "block-linear " << x << ", " << y;
        }
    }

    constexpr std::uint32_t kPitch = kSize * 2;
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const std::uint16_t texel = word(x, y);
            std::memcpy(&storage_[kTextures + (std::uint64_t{y} * kPitch) + (std::uint64_t{x} * 2)], &texel, 2);
        }
    }
    number = Draw(Nearest(std::make_shared<Texture>(
        desc, biwa::gpu::TextureStorage{.pool = pool_, .offset = kTextures, .layout = layout, .pitch = kPitch})));
    ASSERT_TRUE(number) << number.error();
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            EXPECT_EQ(Pixel(x, y), expected(x, y)) << "linear " << x << ", " << y;
        }
    }
}

// Mirror-clamp-to-edge wrap: u from -1 to 1 across the target samples the texture mirrored left
// of 0, texel 15 - 2x for pixel x, then as it is (where the device samples with it).
TEST_F(TextureTest, SamplesMirroredAndClampedToTheEdge) {
    Put(kVertices, std::array<float, 16>{-1.0F, -1.0F, -1.0F, 0.0F, 1.0F, -1.0F, 1.0F, 0.0F, -1.0F, 1.0F, -1.0F, 1.0F,
                                         1.0F, 1.0F, 1.0F, 1.0F});
    BindTexture bind = Nearest(PatternTexture(kSize, kSize, 1));
    bind.sampler.wrap[0] = biwa::gpu::Wrap::kMirrorClampToEdge;
    const biwa::Result<std::uint64_t> number = Draw(bind);
    if (!number && number.error().code() == Errc::kUnsupported) {
        GTEST_SKIP() << number.error();
    }
    ASSERT_TRUE(number) << number.error();
    for (std::uint32_t x = 0; x < kSize; ++x) {
        const std::uint32_t texel = x < kSize / 2 ? 15 - (2 * x) : (2 * x) - 15;
        EXPECT_EQ(Pixel(x, 3), Pattern(texel, 3, 0)) << x;
    }
}

// Clamp-to-border wrap: u from -1 to 1 across the target samples the border left of 0, in the
// border colours Vulkan has; a border colour matters only where a coordinate clamps to it.
TEST_F(TextureTest, SamplesTheBorderColour) {
    Put(kVertices, std::array<float, 16>{-1.0F, -1.0F, -1.0F, 0.0F, 1.0F, -1.0F, 1.0F, 0.0F, -1.0F, 1.0F, -1.0F, 1.0F,
                                         1.0F, 1.0F, 1.0F, 1.0F});
    const std::shared_ptr<Texture> texture = PatternTexture(kSize, kSize, 1);
    const auto drawn = [&](std::array<float, 4> border, biwa::gpu::Wrap wrap) {
        BindTexture bind = Nearest(texture);
        bind.sampler.wrap[0] = wrap;
        bind.sampler.border = border;
        const biwa::Result<std::uint64_t> number = Draw(bind);
        return number ? std::optional<std::uint32_t>(Pixel(3, 3)) : std::nullopt;
    };
    EXPECT_EQ(drawn({1.0F, 1.0F, 1.0F, 1.0F}, biwa::gpu::Wrap::kClampToBorder), kWhite);
    EXPECT_EQ(drawn({0.0F, 0.0F, 0.0F, 1.0F}, biwa::gpu::Wrap::kClampToBorder), 0xFF00'0000U);
    EXPECT_EQ(drawn({}, biwa::gpu::Wrap::kClampToBorder), 0U);
    EXPECT_EQ(Pixel(12, 3), Pattern(9, 3, 0));  // u 0.5625: texel 9
    EXPECT_EQ(drawn({0.5F, 0.0F, 0.0F, 1.0F}, biwa::gpu::Wrap::kClampToEdge), Pattern(0, 3, 0));
    const biwa::Result<std::uint64_t> refused = Draw([&] {
        BindTexture bind = Nearest(texture);
        bind.sampler.wrap[1] = biwa::gpu::Wrap::kClampToBorder;
        bind.sampler.border = {0.5F, 0.0F, 0.0F, 1.0F};
        return bind;
    }());
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().message(), "the border colour 0.5, 0, 0, 1");
}

// A view of layer 2 of a 3-layer texture, as 2D; and the storage changed after a draw is uploaded
// again for the next (its bytes are still the texture's).
TEST_F(TextureTest, SamplesALayerAndUploadsChangedStorage) {
    const std::shared_ptr<Texture> texture = PatternTexture(kSize, kSize, 3);
    ASSERT_TRUE(Draw(Nearest(texture, {.base_layer = 2})));
    EXPECT_EQ(Pixel(3, 5), Pattern(3, 5, 2));
    EXPECT_EQ(Pixel(15, 15), Pattern(15, 15, 2));
    const std::optional<biwa::gpu::TextureStorage>& storage = texture->storage();
    ASSERT_TRUE(storage.has_value());
    if (!storage) {
        return;
    }
    const biwa::gpu::Layout layout = biwa::gpu::LayoutOf(storage->layout);
    std::memset(storage_.data() + kTextures + (layout.layer_stride * 2), 0xFF, layout.levels[0].size);
    ASSERT_TRUE(Draw(Nearest(texture, {.base_layer = 2})));
    EXPECT_EQ(Pixel(3, 5), kWhite);
}

// BC1: 8 x 8 texels in 2 x 2 blocks of one colour each (both endpoints it, every index 0).
TEST_F(TextureTest, SamplesABc1Texture) {
    const BlockLinear layout{.width = 8, .height = 8, .block = 4, .bytes = 8};
    constexpr std::array<std::uint16_t, 4> kColours = {0xF800, 0x07E0, 0x001F, 0xFFFF};  // RGB565
    Tile(layout, [&](std::uint32_t x, std::uint32_t y, std::uint32_t /*layer*/) {
        const std::uint16_t colour = kColours.at((y * 2) + x);
        return std::array<std::uint8_t, 8>{static_cast<std::uint8_t>(colour),
                                           static_cast<std::uint8_t>(colour >> 8),
                                           static_cast<std::uint8_t>(colour),
                                           static_cast<std::uint8_t>(colour >> 8),
                                           0,
                                           0,
                                           0,
                                           0};
    });
    const auto texture =
        std::make_shared<Texture>(TextureDesc{.width = 8, .height = 8, .format = Format::kBc1RgbaSrgb},
                                  biwa::gpu::TextureStorage{.pool = pool_, .offset = kTextures, .layout = layout});
    const biwa::Result<std::uint64_t> number = Draw(Nearest(texture));
    if (!number && number.error().code() == Errc::kUnsupported) {
        GTEST_SKIP() << number.error();
    }
    ASSERT_TRUE(number) << number.error();
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const std::uint32_t quadrant = ((y / 8) * 2) + (x / 8);
            EXPECT_EQ(Pixel(x, y), (std::array{kRed, kGreen, kBlue, kWhite}.at(quadrant))) << x << ", " << y;
        }
    }
}

// BC7: 8 x 8 texels in 2 x 2 blocks of one colour each, in mode 6 (7-bit endpoints and a bit each
// below them, 4-bit indices, all 0): white, and red whose green and blue are 1. Read as sRGB, the
// 1s decode to 0; read linearly, they stay 1.
TEST_F(TextureTest, SamplesBc7Textures) {
    const BlockLinear layout{.width = 8, .height = 8, .block = 4, .bytes = 16};
    const auto block = [](std::uint8_t red, std::uint8_t green_blue) {
        std::array<std::uint8_t, 16> bytes{};
        const auto put = [&](std::uint32_t at, std::uint32_t bits, std::uint32_t value) {
            for (std::uint32_t i = 0; i < bits; ++i) {
                if (((value >> i) & 1) != 0) {
                    bytes.at((at + i) / 8) |= static_cast<std::uint8_t>(1U << ((at + i) % 8));
                }
            }
        };
        put(6, 1, 1);  // mode 6
        const std::array<std::uint8_t, 4> channels = {red, green_blue, green_blue, 0x7F};
        for (std::uint32_t channel = 0; channel < 4; ++channel) {
            put(7 + (channel * 14), 7, channels.at(channel));
            put(14 + (channel * 14), 7, channels.at(channel));
        }
        put(63, 2, 3);  // both endpoints' low bits 1
        return bytes;
    };
    Tile(layout, [&](std::uint32_t x, std::uint32_t y, std::uint32_t /*layer*/) {
        return (x + y) % 2 == 0 ? block(0x7F, 0x7F) : block(0x7F, 0);
    });
    for (const auto& [format, red] : {std::pair{Format::kBc7Srgb, kRed}, std::pair{Format::kBc7Unorm, 0xFF01'01FFU}}) {
        const auto texture =
            std::make_shared<Texture>(TextureDesc{.width = 8, .height = 8, .format = format},
                                      biwa::gpu::TextureStorage{.pool = pool_, .offset = kTextures, .layout = layout});
        const biwa::Result<std::uint64_t> number = Draw(Nearest(texture));
        if (!number && number.error().code() == Errc::kUnsupported) {
            GTEST_SKIP() << number.error();
        }
        ASSERT_TRUE(number) << number.error();
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                EXPECT_EQ(Pixel(x, y), ((x / 8) + (y / 8)) % 2 == 0 ? kWhite : red) << x << ", " << y;
            }
        }
    }
}

// ASTC, decoded when uploaded: 8 x 8 texels of void-extent blocks, each one colour (white and red
// as 16-bit values; sRGB-encoded 1.0 and 0.0 decode to themselves), of 4 x 4 and of 5 x 4 texels.
TEST_F(TextureTest, SamplesAstcTextures) {
    const auto block = [](std::uint16_t green_blue) {
        std::array<std::uint8_t, 16> bytes{0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};  // void extent, LDR
        const std::array<std::uint16_t, 4> channels = {0xFFFF, green_blue, green_blue, 0xFFFF};
        for (std::uint32_t channel = 0; channel < 4; ++channel) {
            bytes.at(8 + (2 * channel)) = static_cast<std::uint8_t>(channels.at(channel));
            bytes.at(9 + (2 * channel)) = static_cast<std::uint8_t>(channels.at(channel) >> 8);
        }
        return bytes;
    };
    for (const auto& [format, across, down] :
         {std::tuple{Format::kAstcSrgb, 4U, 4U}, std::tuple{Format::kAstcUnorm, 5U, 4U}}) {
        const BlockLinear layout{.width = 8, .height = 8, .block = across, .bytes = 16, .block_down = down};
        Tile(layout, [&](std::uint32_t x, std::uint32_t y, std::uint32_t /*layer*/) {
            return (x + y) % 2 == 0 ? block(0xFFFF) : block(0);
        });
        const auto texture =
            std::make_shared<Texture>(TextureDesc{.width = 8, .height = 8, .format = format},
                                      biwa::gpu::TextureStorage{.pool = pool_, .offset = kTextures, .layout = layout});
        const biwa::Result<std::uint64_t> number = Draw(Nearest(texture));
        ASSERT_TRUE(number) << number.error();
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                const bool white = ((x / 2 / across) + (y / 2 / down)) % 2 == 0;  // 2 x 2 pixels a texel
                EXPECT_EQ(Pixel(x, y), white ? kWhite : kRed) << across << " x " << down << ": " << x << ", " << y;
            }
        }
    }
}

// Textures of many pieces, which threads share: every texel of one with levels and layers and of one
// larger than a staging buffer.
TEST_F(TextureTest, UploadsLargeTextures) {
    const auto stored = [](const TextureDesc& desc, BlockLinear layout, const auto& block) {
        const biwa::gpu::Layout levels = biwa::gpu::LayoutOf(layout);
        const auto pool = std::make_shared<Pool>(levels.size);
        for (std::uint32_t layer = 0; layer < layout.layers; ++layer) {
            for (std::uint32_t level = 0; level < layout.levels; ++level) {
                const biwa::gpu::LevelLayout& shape = levels.levels[level];
                std::vector<std::byte> linear(std::uint64_t{shape.columns} * shape.rows * layout.bytes);
                for (std::uint32_t y = 0; y < shape.rows; ++y) {
                    for (std::uint32_t x = 0; x < shape.columns; ++x) {
                        const auto bytes = block(x, y, layer + level);
                        std::memcpy(&linear[((std::uint64_t{y} * shape.columns) + x) * layout.bytes], bytes.data(),
                                    layout.bytes);
                    }
                }
                EXPECT_TRUE(biwa::gpu::Tile(layout, levels, level, layer,
                                            {.width = shape.columns, .height = shape.rows}, linear, pool->storage()));
            }
        }
        return std::make_shared<Texture>(desc, biwa::gpu::TextureStorage{.pool = pool, .layout = layout});
    };
    const auto texel = [](std::uint32_t x, std::uint32_t y, std::uint32_t z) {
        const std::uint32_t value = (x * 2654435761U) ^ (y * 40503U) ^ (z << 30);
        std::array<std::byte, 4> bytes{};
        std::memcpy(bytes.data(), &value, sizeof value);
        return bytes;
    };
    struct Plain {
        std::uint32_t width, height, levels, layers;
    };
    for (const Plain& each : {Plain{700, 611, 3, 2}, Plain{2200, 2100, 1, 1}}) {
        const auto texture =
            stored({.width = each.width, .height = each.height, .levels = each.levels, .layers = each.layers},
                   {.width = each.width,
                    .height = each.height,
                    .levels = each.levels,
                    .layers = each.layers,
                    .block_height = 4},
                   texel);
        const biwa::Result<std::uint64_t> drawn = Draw(Nearest(texture));
        ASSERT_TRUE(drawn) << drawn.error();
        std::vector<biwa::gpu::Command> commands;
        std::vector<std::shared_ptr<Pool>> read;
        for (std::uint32_t layer = 0; layer < each.layers; ++layer) {
            for (std::uint32_t level = 0; level < each.levels; ++level) {
                const std::uint32_t width = each.width >> level;
                const std::uint32_t height = each.height >> level;
                read.push_back(std::make_shared<Pool>(std::uint64_t{width} * height * 4));
                commands.emplace_back(CopyTextureToBuffer{.texture = texture,
                                                          .width = width,
                                                          .height = height,
                                                          .pool = read.back(),
                                                          .level = level,
                                                          .layer = layer});
            }
        }
        const std::vector<std::shared_ptr<const CommandList>> lists = {
            std::make_shared<const CommandList>(CommandList{.commands = std::move(commands)})};
        const biwa::Result<std::uint64_t> number = device_->Submit(lists);
        ASSERT_TRUE(number) << number.error();
        ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
        for (std::uint32_t i = 0; i < read.size(); ++i) {
            const std::uint32_t level = i % each.levels;
            const std::uint32_t width = each.width >> level;
            std::uint64_t wrong = 0;
            for (std::uint32_t y = 0; y < each.height >> level; ++y) {
                for (std::uint32_t x = 0; x < width; ++x) {
                    const auto expected = texel(x, y, (i / each.levels) + level);
                    wrong +=
                        std::memcmp(&read[i]->storage()[((std::uint64_t{y} * width) + x) * 4], expected.data(), 4) != 0;
                }
            }
            EXPECT_EQ(wrong, 0U) << each.width << ", layer " << i / each.levels << ", level " << level;
        }
    }
}

// ASTC textures, compared with yuzu's CPU decoder, called here.
class AstcTest : public TextureTest {
   protected:
    // A texture of the blocks `block(x, y, level, layer)`, in a pool as a game has it and in rows.
    struct Astc {
        template <typename Make>
        Astc(const BlockLinear& tiled, const Make& block) : layout(tiled) {
            const biwa::gpu::Layout shape = LayoutOf(layout);
            const auto pool = std::make_shared<Pool>(shape.size);
            for (std::uint32_t layer = 0; layer < layout.layers; ++layer) {
                for (std::uint32_t level = 0; level < layout.levels; ++level) {
                    const biwa::gpu::LevelLayout& at = shape.levels.at(level);
                    std::vector<AstcBlock>& blocks = rows.emplace_back();
                    for (std::uint32_t y = 0; y < at.rows; ++y) {
                        for (std::uint32_t x = 0; x < at.columns; ++x) {
                            blocks.push_back(block(x, y, level, layer));
                        }
                    }
                    EXPECT_TRUE(biwa::gpu::Tile(layout, shape, level, layer, {.width = at.columns, .height = at.rows},
                                                std::as_bytes(std::span(blocks)), pool->storage()));
                }
            }
            texture = std::make_shared<Texture>(TextureDesc{.width = layout.width,
                                                            .height = layout.height,
                                                            .format = Format::kAstcUnorm,
                                                            .levels = layout.levels,
                                                            .layers = layout.layers},
                                                biwa::gpu::TextureStorage{.pool = pool, .layout = layout});
        }
        [[nodiscard]] std::uint32_t width(std::size_t i) const { return std::max(layout.width >> level(i), 1U); }
        [[nodiscard]] std::uint32_t height(std::size_t i) const { return std::max(layout.height >> level(i), 1U); }
        [[nodiscard]] std::uint32_t level(std::size_t i) const { return static_cast<std::uint32_t>(i % layout.levels); }
        BlockLinear layout;
        std::vector<std::vector<AstcBlock>> rows;  // of each level of each layer
        std::shared_ptr<Texture> texture;
    };

    // The texels of every level of every layer, each drawn into a target of its size.
    std::vector<std::vector<std::uint8_t>> Read(const Astc& astc) {
        std::vector<biwa::gpu::Command> commands = {
            BindProgram{.program = program_},
            SetVertexAttributes{.attributes = {{.location = 0, .format = VertexFormat::kFloat2},
                                               {.location = 1, .offset = 8, .format = VertexFormat::kFloat2}}},
            SetVertexStreams{.streams = {{.stride = 16}}},
            BindVertexBuffer{.stream = 0, .pool = pool_, .offset = kVertices, .size = 64}};
        std::vector<std::shared_ptr<Pool>> pools;
        for (std::uint32_t i = 0; i < astc.rows.size(); ++i) {
            const std::uint32_t width = astc.width(i);
            const std::uint32_t height = astc.height(i);
            const auto target = std::make_shared<Texture>(TextureDesc{.width = width, .height = height});
            pools.push_back(std::make_shared<Pool>(std::uint64_t{width} * height * 4));
            commands.insert(
                commands.end(),
                {SetRenderTargets{.colors = {target}},
                 SetViewport{.width = static_cast<std::int32_t>(width), .height = static_cast<std::int32_t>(height)},
                 SetScissor{.width = static_cast<std::int32_t>(width), .height = static_cast<std::int32_t>(height)},
                 Nearest(astc.texture, {.base_level = astc.level(i), .base_layer = i / astc.layout.levels}),
                 DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices},
                 CopyTextureToBuffer{.texture = target, .width = width, .height = height, .pool = pools.back()}});
        }
        const std::vector<std::shared_ptr<const CommandList>> lists = {
            std::make_shared<const CommandList>(CommandList{.commands = std::move(commands)})};
        const biwa::Result<std::uint64_t> number = device_->Submit(lists);
        std::vector<std::vector<std::uint8_t>> levels;
        if (!number) {
            ADD_FAILURE() << number.error();
            return levels;
        }
        EXPECT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
        for (const std::shared_ptr<Pool>& pool : pools) {
            const auto* const bytes = reinterpret_cast<const std::uint8_t*>(pool->storage().data());
            levels.emplace_back(bytes, bytes + pool->storage().size());
        }
        return levels;
    }

    // Textures of every block size, with levels and layers whose last blocks are cut short, of blocks
    // that use all of the format, are the CPU decoder's texels, byte for byte. How many bytes.
    std::uint64_t CompareWithTheCpuDecoder() {
        std::uint64_t compared = 0;
        std::mt19937_64 random(20261230);  // NOLINT(bugprone-random-generator-seed): the same blocks each run
        for (const auto& size : kAstcBlockSizes) {
            const std::uint32_t across = size.first;
            const std::uint32_t down = size.second;
            const Astc astc({.width = (16 * across) - 1,
                             .height = (16 * down) - 3,
                             .levels = 3,
                             .layers = 2,
                             .block = across,
                             .bytes = 16,
                             .block_height = 1,
                             .block_down = down},
                            [&](auto...) { return RandomAstcBlock(random, across, down); });
            const std::vector<std::vector<std::uint8_t>> levels = Read(astc);
            EXPECT_EQ(levels.size(), astc.rows.size());
            for (std::size_t i = 0; i < levels.size(); ++i) {
                std::vector<std::uint8_t> expected(levels[i].size());
                Tegra::Texture::ASTC::Decompress(
                    std::span(astc.rows[i].front().data(), astc.rows[i].size() * sizeof(AstcBlock)), astc.width(i),
                    astc.height(i), 1, across, down, expected);
                EXPECT_TRUE(levels[i] == expected) << across << " x " << down << ", " << i;
                compared += expected.size();
            }
        }
        return compared;
    }
};

// Decoded by threads, as on a device whose pipeline is not made.
class AstcOnThreadsTest : public AstcTest {
   protected:
    AstcOnThreadsTest() { options_.astc_on_device = false; }
};
// Decoded by the device.
class AstcOnDeviceTest : public AstcTest {
   protected:
    void SetUp() override {
        AstcTest::SetUp();
        if (IsSkipped() || HasFatalFailure()) {
            return;
        }
        // The first ASTC texture has the pipeline begun, and is decoded by threads.
        Read(Astc({.width = 8, .height = 8, .block = 4, .bytes = 16}, [](auto...) { return AstcBlock{0xFC, 0xFD}; }));
        EXPECT_EQ(device_->stats().decoded_bytes, 256U);
        device_->WaitForPipelinesAhead();
    }
};

TEST_F(AstcOnThreadsTest, DecodesAsTheCpuDecoderDoes) {
    const std::uint64_t bytes = CompareWithTheCpuDecoder();
    EXPECT_EQ(device_->stats().decoded_bytes, bytes);
    EXPECT_EQ(device_->stats().device_decoded_bytes, 0U);
}

TEST_F(AstcOnDeviceTest, DecodesAsTheCpuDecoderDoes) {
    const std::uint64_t bytes = CompareWithTheCpuDecoder();
    EXPECT_EQ(device_->stats().device_decoded_bytes, bytes);
    EXPECT_EQ(device_->stats().decoded_bytes, 256U);     // the first
    EXPECT_EQ(device_->stats().decoded_held_bytes, 0U);  // and it is not kept any more
}

// Blocks the profile does not have decode to zeros, and those beside them as they should.
TEST_F(AstcOnDeviceTest, DecodesReservedBlocksToZeros) {
    std::mt19937_64 random(7);  // NOLINT(bugprone-random-generator-seed): the same blocks each run
    const Astc astc({.width = 384, .height = 384, .block = 6, .bytes = 16, .block_height = 2, .block_down = 6},
                    [&](std::uint32_t x, std::uint32_t y, auto...) {
                        if ((x + y) % 2 == 0) {
                            return AstcBlock{0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                             1,    0x11, 2,    0x22, 3,    0x33, 4,    0x44};
                        }
                        AstcBlock block{};
                        do {
                            const std::array<std::uint64_t, 2> words = {random(), random()};
                            std::memcpy(block.data(), words.data(), sizeof words);
                        } while (ValidAstc(block, 6, 6));
                        return block;
                    });
    const std::vector<std::vector<std::uint8_t>> levels = Read(astc);
    ASSERT_EQ(levels.size(), 1U);
    std::uint64_t wrong = 0;
    for (std::uint32_t y = 0; y < 384; ++y) {
        for (std::uint32_t x = 0; x < 384; ++x) {
            std::uint32_t texel = 0;
            std::memcpy(&texel, &levels[0][((std::uint64_t{y} * 384) + x) * 4], 4);
            wrong += texel != (((x / 6) + (y / 6)) % 2 == 0 ? 0x4433'2211U : 0U) ? 1 : 0;
        }
    }
    EXPECT_EQ(wrong, 0U);
}

// A texture whose texels are more than the device's buffer for them, decoded in parts, and others in
// the same submission, one after another: a void extent's color says which block it is.
TEST_F(AstcOnDeviceTest, DecodesMoreThanFitsAtOnce) {
    const auto color = [](std::uint32_t x, std::uint32_t y, std::uint32_t level, std::uint32_t layer) {
        return x | (y << 10) | (level << 20) | (layer << 28);
    };
    const Astc astc({.width = 5001,
                     .height = 4003,
                     .levels = 2,
                     .layers = 2,
                     .block = 10,
                     .bytes = 16,
                     .block_height = 4,
                     .block_down = 10},
                    [&](std::uint32_t x, std::uint32_t y, std::uint32_t level, std::uint32_t layer) {
                        const std::uint32_t texel = color(x, y, level, layer);
                        AstcBlock block{0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
                        for (std::uint32_t i = 0; i < 4; ++i) {
                            block.at(9 + (2 * i)) = static_cast<std::uint8_t>(texel >> (8 * i));
                        }
                        return block;
                    });
    const std::vector<std::vector<std::uint8_t>> levels = Read(astc);
    ASSERT_EQ(levels.size(), 4U);
    for (std::uint32_t i = 0; i < 4; ++i) {
        const std::uint32_t width = 5001 >> (i % 2);
        const std::uint32_t height = 4003 >> (i % 2);
        std::uint64_t wrong = 0;
        for (std::uint32_t y = 0; y < height; ++y) {
            for (std::uint32_t x = 0; x < width; ++x) {
                std::uint32_t texel = 0;
                std::memcpy(&texel, &levels[i][((std::uint64_t{y} * width) + x) * 4], 4);
                wrong += texel != color(x / 10, y / 10, i % 2, i / 2) ? 1 : 0;
            }
        }
        EXPECT_EQ(wrong, 0U) << "layer " << i / 2 << ", level " << i % 2;
    }
    const std::uint64_t texels = 2 * ((std::uint64_t{5001} * 4003) + (std::uint64_t{2500} * 2001));
    EXPECT_GE(device_->stats().device_decoded_bytes, texels * 4);
}

// A texture of many pieces, which threads share, its last blocks cut short: decoded, then taken as
// decoded before.
TEST_F(AstcOnThreadsTest, SharesALargeTexture) {
    const auto extent = [](std::uint32_t x, std::uint32_t y, auto...) {
        std::array<std::uint8_t, 16> bytes{0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};  // void extent, LDR
        bytes[9] = static_cast<std::uint8_t>(x);
        bytes[8] = bytes[9];
        bytes[11] = static_cast<std::uint8_t>(y);
        bytes[10] = bytes[11];
        bytes[14] = 0xFF;
        bytes[15] = 0xFF;
        return bytes;
    };
    // Decoded, then as decoded before.
    for (int time = 0; time < 2; ++time) {
        const Astc astc({.width = 1273, .height = 1018, .block = 5, .bytes = 16, .block_height = 4, .block_down = 4},
                        extent);
        const biwa::Result<std::uint64_t> number = Draw(Nearest(astc.texture));
        ASSERT_TRUE(number) << number.error();
        EXPECT_EQ(device_->host_times().kept_bytes, time == 0 ? 0U : 1273U * 1018 * 4);
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                const std::uint32_t across = ((2 * x) + 1) * 1273 / (2 * kSize) / 5;
                const std::uint32_t down = ((2 * y) + 1) * 1018 / (2 * kSize) / 4;
                EXPECT_EQ(Pixel(x, y), 0xFF00'0000U | ((down & 0xFF) << 8) | (across & 0xFF)) << x << ", " << y;
            }
        }
    }
}

// A texture made again with the bytes of one before is not decoded again, one whose bytes changed is,
// and both are drawn as they are.
TEST_F(AstcOnThreadsTest, KeepsDecodedTextures) {
    const auto draw = [&](std::uint16_t green_blue) {
        const BlockLinear layout{.width = 8, .height = 8, .block = 4, .bytes = 16};
        Tile(layout, [&](std::uint32_t, std::uint32_t, std::uint32_t) {
            std::array<std::uint8_t, 16> block{0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};  // void extent, LDR
            const std::array<std::uint16_t, 4> channels = {0xFFFF, green_blue, green_blue, 0xFFFF};
            std::memcpy(&block[8], channels.data(), sizeof channels);
            return block;
        });
        const auto texture =
            std::make_shared<Texture>(TextureDesc{.width = 8, .height = 8, .format = Format::kAstcSrgb},
                                      biwa::gpu::TextureStorage{.pool = pool_, .offset = kTextures, .layout = layout});
        const Device::HostTimes before = device_->host_times();
        const biwa::Result<std::uint64_t> number = Draw(Nearest(texture));
        EXPECT_TRUE(number) << number.error();
        const Device::HostTimes after = device_->host_times();
        EXPECT_EQ(Pixel(5, 9), green_blue != 0 ? kWhite : kRed);
        return std::pair{after.decoded_bytes - before.decoded_bytes, after.kept_bytes - before.kept_bytes};
    };
    using Bytes = std::pair<std::uint64_t, std::uint64_t>;  // decoded, and taken as decoded before
    EXPECT_EQ(draw(0xFFFF), (Bytes{256, 0}));
    EXPECT_EQ(draw(0xFFFF), (Bytes{0, 256}));
    EXPECT_EQ(draw(0), (Bytes{256, 0}));
    EXPECT_EQ(draw(0xFFFF), (Bytes{0, 256}));
    EXPECT_EQ(device_->stats().decoded_held_bytes, 512U);
}

// What is kept of decoded textures: no more than the room there is, the last used of them.
TEST(DecodedTexturesTest, LetsGoOfTheLeastRecentlyUsed) {
    using biwa::gpu::DecodedTextures;
    const auto key = [](std::uint64_t hash) {
        return DecodedTextures::Key{.hash = hash, .size = 16, .layout = {.width = 8}};
    };
    const auto texels = [](std::uint64_t size) { return std::make_shared<const DecodedTextures::Texels>(size); };
    DecodedTextures decoded(100);
    decoded.Keep(key(1), texels(40));
    decoded.Keep(key(2), texels(40));
    EXPECT_NE(decoded.Find(key(1)), nullptr);
    decoded.Keep(key(3), texels(40));  // no room: 2 was used before 1
    EXPECT_EQ(decoded.bytes(), 80U);
    EXPECT_EQ(decoded.Find(key(2)), nullptr);
    EXPECT_NE(decoded.Find(key(1)), nullptr);
    EXPECT_NE(decoded.Find(key(3)), nullptr);
    decoded.Keep(key(4), texels(51));  // more than half of the room
    EXPECT_EQ(decoded.Find(key(4)), nullptr);
    // The same bytes in another format, size or layout are another texture.
    DecodedTextures::Key other = key(3);
    other.format = Format::kAstcSrgb;
    EXPECT_EQ(decoded.Find(other), nullptr);
    other = key(3);
    other.layout.block_height = 1;
    EXPECT_EQ(decoded.Find(other), nullptr);
}

// The formats of one, two or four channels: a texture all of one texel, sampled. A channel the format
// does not have reads 0, and alpha 1; negative values draw 0.
TEST_F(TextureTest, SamplesNormalizedAndFloatFormats) {
    struct Case {
        Format format;
        std::uint32_t bytes;
        std::uint64_t texel;  // its bytes from the lowest
        std::uint32_t drawn;
    };
    for (const Case& each : std::to_array<Case>({
             {Format::kR8Snorm, 1, 0x7F, 0xFF00'00FF},
             {Format::kRg8Snorm, 2, 0x817F, 0xFF00'00FF},
             {Format::kRg8Snorm, 2, 0x7F81, 0xFF00'FF00},
             {Format::kRgba8Snorm, 4, 0x7F81'007F, 0xFF00'00FF},
             {Format::kR16Unorm, 2, 0x9999, 0xFF00'0099},
             {Format::kRg16Unorm, 4, 0x8080'1010, 0xFF00'8010},
             {Format::kRgba16Unorm, 8, 0xFFFF'C0C0'8080'1010, 0xFFC0'8010},
             {Format::kR16Float, 2, 0x38CD, 0xFF00'0099},                    // 0.6
             {Format::kRg16Float, 4, 0x3C00'38CD, 0xFF00'FF99},              // 0.6, 1
             {Format::kRgba16Float, 8, 0x3C00'BC00'3C00'38CD, 0xFF00'FF99},  // 0.6, 1, -1, 1
             {Format::kRg32Float, 8, 0x3F80'0000'3F19'999A, 0xFF00'FF99},    // 0.6, 1
             {Format::kRgb10A2Unorm, 4, 0xC000'0000 | (614U << 10) | 1023U, 0xFF00'99FF},
         })) {
        const BlockLinear layout{.width = 8, .height = 8, .bytes = each.bytes};
        Tile(layout, [&](std::uint32_t, std::uint32_t, std::uint32_t) {
            std::array<std::byte, 8> texel{};
            std::memcpy(texel.data(), &each.texel, texel.size());
            return texel;
        });
        const auto texture =
            std::make_shared<Texture>(TextureDesc{.width = 8, .height = 8, .format = each.format},
                                      biwa::gpu::TextureStorage{.pool = pool_, .offset = kTextures, .layout = layout});
        const biwa::Result<std::uint64_t> number = Draw(Nearest(texture));
        ASSERT_TRUE(number) << static_cast<int>(each.format) << ": " << number.error();
        EXPECT_EQ(Pixel(5, 9), each.drawn) << static_cast<int>(each.format) << std::hex << ": " << Pixel(5, 9);
    }
}

// Every BC format, 8 x 8 texels of blocks all zeros, which each decodes to black (of no alpha, or
// opaque): sampled, its blocks' sizes as the format has them.
TEST_F(TextureTest, SamplesEveryBcFormat) {
    for (const auto& [format, bytes] : std::to_array<std::pair<Format, std::uint32_t>>({
             {Format::kBc1RgbUnorm, 8},
             {Format::kBc1RgbaUnorm, 8},
             {Format::kBc1RgbSrgb, 8},
             {Format::kBc1RgbaSrgb, 8},
             {Format::kBc2Unorm, 16},
             {Format::kBc2Srgb, 16},
             {Format::kBc3Unorm, 16},
             {Format::kBc3Srgb, 16},
             {Format::kBc4Unorm, 8},
             {Format::kBc4Snorm, 8},
             {Format::kBc5Unorm, 16},
             {Format::kBc5Snorm, 16},
             {Format::kBc6hUfloat, 16},
             {Format::kBc6hSfloat, 16},
             {Format::kBc7Unorm, 16},
             {Format::kBc7Srgb, 16},
         })) {
        const BlockLinear layout{.width = 8, .height = 8, .block = 4, .bytes = bytes};
        std::memset(storage_.data() + kTextures, 0, biwa::gpu::LayoutOf(layout).size);
        const auto texture =
            std::make_shared<Texture>(TextureDesc{.width = 8, .height = 8, .format = format},
                                      biwa::gpu::TextureStorage{.pool = pool_, .offset = kTextures, .layout = layout});
        const biwa::Result<std::uint64_t> number = Draw(Nearest(texture));
        if (!number && number.error().code() == Errc::kUnsupported) {
            GTEST_SKIP() << number.error();
        }
        ASSERT_TRUE(number) << static_cast<int>(format) << ": " << number.error();
        EXPECT_EQ(Pixel(5, 9) & 0x00FF'FFFFU, 0U) << static_cast<int>(format);
    }
}

// A texture the GPU drew into is sampled as drawn, not as its storage (still the pattern) holds.
TEST_F(TextureTest, SamplesWhatTheGpuDrewNotTheStorage) {
    const std::shared_ptr<Texture> texture = PatternTexture(kSize, kSize, 1);
    const std::vector<std::shared_ptr<const CommandList>> lists = {std::make_shared<const CommandList>(
        CommandList{.commands = {SetRenderTargets{.colors = {texture}},
                                 ClearColor{.color = {0.0F, 1.0F, 0.0F, 1.0F}, .mask = 0xF}}})};
    ASSERT_TRUE(device_->Submit(lists));
    ASSERT_TRUE(Draw(Nearest(texture)));
    EXPECT_EQ(Pixel(0, 0), kGreen);
    EXPECT_EQ(Pixel(9, 12), kGreen);
}

// Where no texture is bound, the program samples zeros.
TEST_F(TextureTest, SamplesZerosWhereNoTextureIsBound) {
    ASSERT_TRUE(Draw(Nearest(PatternTexture(kSize, kSize, 1))));
    EXPECT_NE(Pixel(3, 5), 0U);
    const biwa::Result<std::uint64_t> number = Draw(BindTexture{.stage = biwa::gpu::Stage::kFragment});
    ASSERT_TRUE(number) << number.error();
    EXPECT_EQ(Pixel(3, 5), 0U);
    EXPECT_EQ(Pixel(15, 0), 0U);
}

// A texture the shader's type cannot see, a 3D texture sampled as 2D, reads zeros, as the console's
// GPU reads a descriptor of an incompatible type.
TEST_F(TextureTest, SamplesZerosFromATextureOfAnIncompatibleType) {
    ASSERT_TRUE(Draw(Nearest(PatternTexture(kSize, kSize, 1))));
    EXPECT_NE(Pixel(3, 5), 0U);
    const auto volume = std::make_shared<Texture>(TextureDesc{.width = kSize, .height = kSize, .depth = 2});
    const biwa::Result<std::uint64_t> number = Draw(Nearest(volume, {.type = ViewType::k3D}));
    ASSERT_TRUE(number) << number.error();
    EXPECT_EQ(Pixel(3, 5), 0U);
    EXPECT_EQ(Pixel(15, 0), 0U);
}

// A texture bound as another type than the shader samples it as is sampled as the shader's type:
// a 2D array view (of layer 2 of three; of four of a cube's six, from layer 2) or a cube view sampled
// as 2D reads its first layer.
TEST_F(TextureTest, SamplesTexturesAsTheShaderSaysWhateverTheirViewsType) {
    ASSERT_TRUE(Draw(Nearest(PatternTexture(kSize, kSize, 3), {.type = ViewType::k2DArray, .base_layer = 2})));
    EXPECT_EQ(Pixel(3, 5), Pattern(3, 5, 2));
    ASSERT_TRUE(Draw(Nearest(PatternTexture(kSize, kSize, 6), {.type = ViewType::kCube, .layers = 6})));
    EXPECT_EQ(Pixel(3, 5), Pattern(3, 5, 0));
    ASSERT_TRUE(
        Draw(Nearest(PatternTexture(kSize, kSize, 6), {.type = ViewType::k2DArray, .base_layer = 2, .layers = 4})));
    EXPECT_EQ(Pixel(3, 5), Pattern(3, 5, 2));
}

TEST_F(TextureTest, RefusesDrawsSamplingTexturesAsTheyAreNot) {
    const auto refused = [&](const BindTexture& bind) {
        const biwa::Result<std::uint64_t> number = Draw(bind);
        return number ? std::string("submitted") : number.error().message();
    };
    const std::shared_ptr<Texture> texture = PatternTexture(kSize, kSize, 1);
    EXPECT_EQ(refused(Nearest(texture, {.base_layer = 1})),
              "a view of levels 0+1, layers 1+1 as type 0 of a texture of 1 levels and 1 layers");
}

// A draw sampling the texture it draws into samples it as it was before the draw: the pattern drawn
// into the target, then the target drawn into itself mirrored, reads the pattern mirrored, not
// texels the draw has written.
TEST_F(TextureTest, SamplesItsOwnRenderTargetAsItWasBeforeTheDraw) {
    constexpr std::uint64_t kMirrored = 0x140;  // (x, y, u, v) with u from 1 to 0
    Put(kMirrored, std::array<float, 16>{-1.0F, -1.0F, 1.0F, 0.0F, 1.0F, -1.0F, 0.0F, 0.0F, -1.0F, 1.0F, 1.0F, 1.0F,
                                         1.0F, 1.0F, 0.0F, 1.0F});
    const auto quad = [&](std::uint64_t vertices) {
        return std::vector<biwa::gpu::Command>{
            BindVertexBuffer{.stream = 0, .pool = pool_, .offset = vertices, .size = 64},
            DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices}};
    };
    std::vector<biwa::gpu::Command> commands = {
        SetRenderTargets{.colors = {target_}},
        BindProgram{.program = program_},
        SetViewport{.width = kSize, .height = kSize},
        SetScissor{.width = kSize, .height = kSize},
        SetVertexAttributes{.attributes = {{.location = 0, .format = VertexFormat::kFloat2},
                                           {.location = 1, .offset = 8, .format = VertexFormat::kFloat2}}},
        SetVertexStreams{.streams = {{.stride = 16}}},
        Nearest(PatternTexture(kSize, kSize, 1))};
    std::ranges::move(quad(kVertices), std::back_inserter(commands));
    commands.emplace_back(Nearest(target_));
    std::ranges::move(quad(kMirrored), std::back_inserter(commands));
    commands.emplace_back(
        CopyTextureToBuffer{.texture = target_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
    const std::vector<std::shared_ptr<const CommandList>> lists = {
        std::make_shared<const CommandList>(CommandList{.commands = std::move(commands)})};
    const biwa::Result<std::uint64_t> number = device_->Submit(lists);
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    for (const auto& [x, y] : {std::pair{0U, 0U}, std::pair{3U, 5U}, std::pair{12U, 9U}, std::pair{15U, 15U}}) {
        EXPECT_EQ(Pixel(x, y), Pattern(kSize - 1 - x, y, 0)) << x << ", " << y;
    }
}

// A compute program that stores to an image, then a draw that samples it, as a game makes a
// texture on the GPU: one invocation per texel writes R and G from its coordinates (x / 32, y / 32)
// and B and A from its uniform buffer (constant buffer 3, uniform buffer 0), in the image's own
// format, through the image handle at 0x120 (image 0). Level 0 of a 2-level texture first, then
// level 1 through a view of that level alone, with other B; the draw samples level 1.
class ImageTest : public TextureTest {
   protected:
    void SetUp() override {
        TextureTest::SetUp();
        if (IsSkipped() || HasFatalFailure()) {
            return;
        }
        const std::vector<std::byte> code =
            StageBytes(0, 0,
                       {S2r(0, 0x25), S2r(1, 0x26), I2f(4, 0), I2f(5, 1), Fmul32i(4, 4, Bits(1.0F / 32)),
                        Fmul32i(5, 5, Bits(1.0F / 32)), MovCbuf(6, 3, 0), MovCbuf(7, 3, 4), Sust(4, 0, 0x120), kExit});
        const biwa::Result<biwa::shader::Translated> translated =
            biwa::shader::Translate({.stage = biwa::shader::Stage::kCompute, .bytes = code, .code_offset = 0x80});
        ASSERT_TRUE(translated) << translated.error();
        ASSERT_EQ(translated->constant_buffers.size(), 1U);
        ASSERT_EQ(translated->constant_buffers[0].index, 3U);
        ASSERT_EQ(translated->images.size(), 1U);
        ASSERT_EQ(translated->images[0].offset, 0x120U);
        compute_ = std::make_shared<Program>(biwa::gpu::TranslatedStage{
            .spirv = translated->spirv,
            .uniforms = {{.index = 0, .binding = translated->constant_buffers[0].binding}},
            .images = {
                {.index = 0, .binding = translated->images[0].binding, .type = ViewType::k2D, .written = true}}});
        Put(kUniforms, std::array<float, 2>{0.2F, 1.0F});
        Put(kUniforms + 0x100, std::array<float, 2>{0.6F, 1.0F});
    }
    // Stores to `view` of `texture` with the uniform buffer at kUniforms + `uniforms`.
    std::vector<biwa::gpu::Command> Store(std::shared_ptr<Texture> texture, biwa::gpu::ViewDesc view,
                                          std::uint64_t uniforms, std::uint32_t size) const {
        return {BindProgram{.program = compute_},
                BindUniformBuffer{.stage = biwa::gpu::Stage::kCompute,
                                  .index = 0,
                                  .pool = pool_,
                                  .offset = kUniforms + uniforms,
                                  .size = 8},
                BindImage{.stage = biwa::gpu::Stage::kCompute, .index = 0, .texture = std::move(texture), .view = view},
                Dispatch{.x = size, .y = size}};
    }
    // What texel (x, y) holds, B from `blue`: as the float stored is converted to 8 bits.
    static std::uint32_t Stored(std::uint32_t x, std::uint32_t y, std::uint32_t blue) {
        const auto unorm = [](std::uint32_t coordinate) { return ((coordinate * 255) + 16) / 32; };
        return 0xFF00'0000 | (blue << 16) | (unorm(y) << 8) | unorm(x);
    }

    std::shared_ptr<Program> compute_;
};

TEST_F(ImageTest, SamplesWhatAComputeProgramStoredToALevel) {
    const auto texture =
        std::make_shared<Texture>(TextureDesc{.width = kSize, .height = kSize, .levels = 2, .storage = true});
    // Views of every level from their base, as a game binds them: images of their base levels.
    std::vector<biwa::gpu::Command> before = Store(texture, {}, 0, kSize);
    const std::vector<biwa::gpu::Command> level1 = Store(texture, {.base_level = 1}, 0x100, kSize / 2);
    before.insert(before.end(), level1.begin(), level1.end());
    const biwa::Result<std::uint64_t> number = Draw(Nearest(texture, {.base_level = 1}), std::move(before));
    if (!number && number.error().code() == Errc::kUnsupported) {
        GTEST_SKIP() << number.error();  // a device that does not store to images without a format
    }
    ASSERT_TRUE(number) << number.error();
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            EXPECT_EQ(Pixel(x, y), Stored(x / 2, y / 2, 153)) << x << ", " << y;  // 0.6 * 255
        }
    }
    // Level 0, sampled after: what the first dispatch stored there.
    ASSERT_TRUE(Draw(Nearest(texture, {.levels = 1})));
    EXPECT_EQ(Pixel(0, 0), Stored(0, 0, 51));  // 0.2 * 255
    EXPECT_EQ(Pixel(13, 6), Stored(13, 6, 51));
}

// A shader that reads an image through its handle as a texture (a game's queries an image's size
// so) reads the image bound at that index: here the fragment shader samples it.
TEST_F(ImageTest, ReadsAnImageAsATexture) {
    const auto& stages = program_->translated();
    if (!stages) {
        FAIL() << "the program is not a graphics one";
    }
    biwa::gpu::TranslatedStage reading = (*stages)[1];
    reading.textures[0].image = true;
    program_ = std::make_shared<Program>((*stages)[0], std::move(reading));
    const std::shared_ptr<Texture> texture = PatternTexture(kSize, kSize, 1, true);
    const biwa::Result<std::uint64_t> number =
        Draw(BindTexture{}, {BindImage{.stage = biwa::gpu::Stage::kFragment, .index = 0, .texture = texture}});
    ASSERT_TRUE(number) << number.error();
    EXPECT_EQ(Pixel(3, 5), Pattern(3, 5, 0));
    EXPECT_EQ(Pixel(15, 0), Pattern(15, 0, 0));
    const biwa::Result<std::uint64_t> unbound =
        Draw(BindTexture{}, {BindImage{.stage = biwa::gpu::Stage::kFragment, .index = 0}});
    ASSERT_FALSE(unbound);
    EXPECT_EQ(unbound.error().message(), "a draw with no image at index 0 of stage 1");
}

TEST_F(ImageTest, RefusesImagesItCannotStoreTo) {
    const std::shared_ptr<Texture> sampled = PatternTexture(kSize, kSize, 1);
    const auto refused = [&](std::shared_ptr<Texture> texture, biwa::gpu::ViewDesc view) {
        const biwa::Result<std::uint64_t> number = Draw(Nearest(sampled), Store(std::move(texture), view, 0, 1));
        return number ? std::string("submitted") : number.error().message();
    };
    const std::string unbound = refused(nullptr, {});
    if (unbound.contains("does not do without a format")) {
        GTEST_SKIP() << unbound;
    }
    EXPECT_EQ(unbound, "no image at index 0 of stage 2");
    EXPECT_EQ(refused(sampled, {}), "an image of a texture not made to be one");
    const auto texture =
        std::make_shared<Texture>(TextureDesc{.width = kSize, .height = kSize, .levels = 2, .storage = true});
    EXPECT_EQ(refused(texture, {.base_level = 2}),
              "an image of level 2, layers 0+1 as type 0 of a texture of 2 levels and 1 layers");
    EXPECT_EQ(refused(texture, {.type = ViewType::k3D, .layers = 2}),
              "an image of level 0, layers 0+2 as type 2 of a texture of 2 levels and 1 layers");
    // A cube's view is an image of its faces' layers, a 2D array (which the program does not store to).
    const auto cube = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize, .levels = 2, .layers = 6, .storage = true});
    EXPECT_EQ(refused(cube, {.type = ViewType::kCube, .layers = 6}),
              "image 0 of stage 2 stored to as type 0, bound as type 1");
    const auto srgb = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize, .format = Format::kRgba8Srgb, .storage = true});
    const std::string message = refused(srgb, {});
    if (message != "submitted") {  // a device may store to sRGB textures
        EXPECT_EQ(message, std::format("an image in format {}, which the device does not store to",
                                       static_cast<int>(Format::kRgba8Srgb)));
    }
}

// Shadow samples: a depth texture cleared to 0.5, sampled by a fragment shader comparing a
// reference with it (TEX.DC) through a sampler comparing LESS: 1 where the reference is less, else 0.
class ShadowTest : public TextureTest {
   protected:
    // The fixture's quad with a fragment shader that compares `reference` with the texture at index 0
    // and writes the result to red (opaque).
    std::shared_ptr<Program> Comparing(float reference) {
        const std::vector<std::byte> vertex =
            StageBytes(kVertexHeader, 0,
                       {Ald(0, 0x80, 2), Ald(4, 0x90, 2), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), Mov32i(6, 0),
                        Mov32i(7, Bits(1.0F)), AstPosition(0), Ast(4, 0x80), kExit});
        const std::vector<std::byte> fragment =
            StageBytes(kFragmentHeader, 0xF,
                       {Ipa(0, 0x80), Ipa(1, 0x84), Mov32i(2, Bits(reference)), TexDc(0, 0, 0x20, 2), Mov32i(1, 0),
                        Mov32i(2, 0), Mov32i(3, Bits(1.0F)), kExit});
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
        const biwa::shader::Translated& stage = (*translated)[1];
        EXPECT_EQ(stage.textures.size(), 1U);
        EXPECT_TRUE(!stage.textures.empty() && stage.textures[0].depth);
        return std::make_shared<Program>(
            biwa::gpu::TranslatedStage{.spirv = (*translated)[0].spirv, .inputs = (*translated)[0].inputs},
            biwa::gpu::TranslatedStage{.spirv = stage.spirv,
                                       .textures = {{.index = 0,
                                                     .binding = stage.textures.empty() ? 0 : stage.textures[0].binding,
                                                     .type = ViewType::k2D,
                                                     .depth = true}}});
    }
    // Clears `depth` to 0.5, through the colour target too.
    std::vector<biwa::gpu::Command> Cleared(const std::shared_ptr<Texture>& depth) const {
        return {SetRenderTargets{.colors = {target_}, .depth_stencil = depth},
                biwa::gpu::ClearDepthStencil{.depth = 0.5F}};
    }
    // Runs `parts` in turn, drawing into the target and `depth` (cleared to `cleared`, its stencil to
    // 0) with the quad's vertices, `depth` bound to be sampled; then reads the target back.
    biwa::Result<std::uint64_t> Commands(const std::shared_ptr<Texture>& depth, float cleared,
                                         const std::vector<std::vector<biwa::gpu::Command>>& parts) {
        std::vector<biwa::gpu::Command> commands = {
            SetRenderTargets{.colors = {target_}, .depth_stencil = depth},
            ClearColor{.color = {0.0F, 0.0F, 0.0F, 0.0F}, .mask = 0xF},
            biwa::gpu::ClearDepthStencil{.depth = cleared},
            BindProgram{.program = program_},
            SetViewport{.width = kSize, .height = kSize},
            SetVertexAttributes{.attributes = {{.location = 0, .format = VertexFormat::kFloat2},
                                               {.location = 1, .offset = 8, .format = VertexFormat::kFloat2}}},
            SetVertexStreams{.streams = {{.stride = 16}}},
            BindVertexBuffer{.stream = 0, .pool = pool_, .offset = kVertices, .size = 64},
            Shadow(depth)};
        for (const std::vector<biwa::gpu::Command>& part : parts) {
            commands.insert(commands.end(), part.begin(), part.end());
        }
        commands.emplace_back(CopyTextureToBuffer{
            .texture = target_, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback});
        const std::vector<std::shared_ptr<const CommandList>> lists = {
            std::make_shared<const CommandList>(CommandList{.commands = std::move(commands)})};
        biwa::Result<std::uint64_t> number = device_->Submit(lists);
        EXPECT_TRUE(number) << number.error();
        if (number) {
            EXPECT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
        }
        return number;
    }
    static BindTexture Shadow(std::shared_ptr<Texture> texture, biwa::gpu::ViewDesc view = {}) {
        return {.stage = biwa::gpu::Stage::kFragment,
                .texture = std::move(texture),
                .view = view,
                .sampler = {.min = biwa::gpu::Filter::kLinear,
                            .mag = biwa::gpu::Filter::kLinear,
                            .compare = biwa::gpu::CompareOp::kLess}};
    }
};

TEST_F(ShadowTest, ComparesAReferenceWithADepthTexture) {
    const auto depth = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    for (const auto& [reference, red] : {std::pair{0.25F, 0xFFU}, std::pair{0.75F, 0x00U}}) {
        program_ = Comparing(reference);
        ASSERT_TRUE(program_);
        const biwa::Result<std::uint64_t> number = Draw(Shadow(depth), Cleared(depth));
        ASSERT_TRUE(number) << number.error();
        EXPECT_EQ(Pixel(0, 0), 0xFF00'0000U | red) << reference;
        EXPECT_EQ(Pixel(9, 14), 0xFF00'0000U | red) << reference;
    }
}

// With no texture bound a shadow sample compares with a depth of zero.
TEST_F(ShadowTest, ComparesWithZeroWhereNoTextureIsBound) {
    const BindTexture elsewhere{.stage = biwa::gpu::Stage::kFragment, .index = 1, .texture = target_};
    const auto depth = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    for (const auto& [reference, red] : {std::pair{0.0F, 0xFFU}, std::pair{0.25F, 0x00U}, std::pair{0.0F, 0xFFU}}) {
        program_ = Comparing(reference);
        ASSERT_TRUE(program_);
        const biwa::Result<std::uint64_t> number = Draw(elsewhere, Cleared(depth));
        ASSERT_TRUE(number) << number.error();
        EXPECT_EQ(Pixel(0, 0), 0xFF00'0000U | red) << reference;
        EXPECT_EQ(Pixel(9, 14), 0xFF00'0000U | red) << reference;
    }
}

// A depth texture copied (blitted, unscaled or scaled) from another is sampled as the other was cleared.
TEST_F(ShadowTest, ComparesWithADepthTextureCopiedFromAnother) {
    const auto cleared = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    const auto copied = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    std::vector<biwa::gpu::Command> before = Cleared(cleared);
    before.emplace_back(BlitTexture{.source = cleared,
                                    .from = {.width = kSize, .height = kSize},
                                    .destination = copied,
                                    .to = {.width = kSize, .height = kSize}});
    for (const auto& [reference, red] : {std::pair{0.25F, 0xFFU}, std::pair{0.75F, 0x00U}}) {
        program_ = Comparing(reference);
        ASSERT_TRUE(program_);
        const biwa::Result<std::uint64_t> number = Draw(Shadow(copied), before);
        ASSERT_TRUE(number) << number.error();
        EXPECT_EQ(Pixel(0, 0), 0xFF00'0000U | red) << reference;
        EXPECT_EQ(Pixel(9, 14), 0xFF00'0000U | red) << reference;
    }
    const auto refused = [&](const BlitTexture& blit) {
        const biwa::Result<std::uint64_t> number = Draw(Shadow(copied), {blit});
        return number ? std::string("submitted") : number.error().message();
    };
    // Scaled into a texture of half the size: the nearest texels, where the device blits its
    // depth-stencil format.
    const auto half = std::make_shared<Texture>(
        TextureDesc{.width = kSize / 2, .height = kSize / 2, .format = biwa::gpu::Format::kDepth24Stencil8});
    std::vector<biwa::gpu::Command> scaled = Cleared(cleared);
    scaled.emplace_back(BlitTexture{.source = cleared,
                                    .from = {.width = kSize, .height = kSize},
                                    .destination = half,
                                    .to = {.width = kSize / 2, .height = kSize / 2}});
    program_ = Comparing(0.25F);
    ASSERT_TRUE(program_);
    const biwa::Result<std::uint64_t> number = Draw(Shadow(half), scaled);
    if (number) {
        EXPECT_EQ(Pixel(0, 0), 0xFF00'00FFU);
        EXPECT_EQ(Pixel(9, 14), 0xFF00'00FFU);
    } else {
        EXPECT_EQ(number.error().message(), "a scaled blit of depth-stencil textures, which the device does not blit");
    }
    EXPECT_EQ(refused({.source = cleared,
                       .from = {.width = kSize, .height = kSize},
                       .destination = target_,
                       .to = {.width = kSize, .height = kSize}}),
              "a blit between a depth-stencil texture and a colour one");
}

// A draw sampling its depth target compares with the depth it held before the draw.
TEST_F(ShadowTest, ComparesWithItsOwnDepthTarget) {
    const auto depth = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    for (const auto& [reference, red] : {std::pair{0.25F, 0xFFU}, std::pair{0.75F, 0x00U}}) {
        program_ = Comparing(reference);
        ASSERT_TRUE(program_);
        const biwa::Result<std::uint64_t> number = Draw(Shadow(depth), Cleared(depth), depth);
        ASSERT_TRUE(number) << number.error();
        EXPECT_EQ(Pixel(0, 0), 0xFF00'0000U | red) << reference;
        EXPECT_EQ(Pixel(9, 14), 0xFF00'0000U | red) << reference;
    }
}

// Draws that sample their depth target and do not write it (a game's soft particles) sample it in
// place, in one rendering; one that writes it samples a copy made before it, and the draws after
// it sample what it wrote. Each draws a quarter of the target, comparing 0.75 with the depth, 1 at
// first and at most 0.5 once drawn.
TEST_F(ShadowTest, SamplesADepthTargetInPlaceWhereItIsNotWritten) {
    const auto depth = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    program_ = Comparing(0.75F);
    ASSERT_TRUE(program_);
    const auto quarter = [&](std::int32_t first, std::int32_t count, bool write) -> std::vector<biwa::gpu::Command> {
        return {biwa::gpu::SetDepthState{.test = true, .write = write, .compare = biwa::gpu::CompareOp::kAlways},
                SetScissor{.x = first * 4, .width = count * 4, .height = kSize},
                DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices}};
    };
    const Device::Stats before = device_->stats();
    ASSERT_TRUE(
        Commands(depth, 1.0F, {quarter(0, 1, false), quarter(1, 1, false), quarter(2, 2, true), quarter(3, 1, false)}));
    for (const auto& [x, red] :
         {std::pair{1U, 0xFFU}, std::pair{5U, 0xFFU}, std::pair{9U, 0xFFU}, std::pair{13U, 0U}}) {
        EXPECT_EQ(Pixel(x, 7), 0xFF00'0000U | red) << x;
    }
    const Device::Stats after = device_->stats();
    EXPECT_EQ(after.targets_in_place - before.targets_in_place, 3U);
    EXPECT_EQ(after.target_copies - before.target_copies, 1U);
    EXPECT_EQ(after.depth_target_copies - before.depth_target_copies, 1U);
    EXPECT_EQ(after.draws - before.draws, 4U);
    // The clears', the first two draws', the writing one's and the last's.
    EXPECT_EQ(after.renderings - before.renderings, 4U);
}

// A draw that writes its depth target's stencil and samples its depth samples it in place too, the
// stencil written; and so does one whose stencil operations have no bits to write.
TEST_F(ShadowTest, SamplesATargetsDepthWhileWritingItsStencil) {
    using biwa::gpu::SetStencilValue;
    using biwa::gpu::StencilOp;
    const auto depth = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    program_ = Comparing(0.75F);
    ASSERT_TRUE(program_);
    const auto draw = [&](biwa::gpu::CompareOp compare, StencilOp pass, std::uint32_t mask, std::int32_t width,
                          std::uint32_t reference) -> std::vector<biwa::gpu::Command> {
        const biwa::gpu::StencilFace face{.compare = compare, .pass = pass};
        return {biwa::gpu::SetStencilState{.test = true, .front = face, .back = face},
                SetStencilValue{.which = SetStencilValue::Which::kWriteMask, .value = mask},
                SetStencilValue{.which = SetStencilValue::Which::kReference, .value = reference},
                SetScissor{.width = width, .height = kSize},
                DrawIndexed{.type = IndexType::kU16, .count = 6, .pool = pool_, .offset = kIndices}};
    };
    const Device::Stats before = device_->stats();
    // The left half's stencil written; then what has it, twice: the first time would clear it.
    ASSERT_TRUE(Commands(depth, 1.0F,
                         {draw(biwa::gpu::CompareOp::kAlways, StencilOp::kReplace, 0xFF, 8, 0x5A),
                          {ClearColor{.color = {0.0F, 0.0F, 0.0F, 0.0F}, .mask = 0xF}},
                          draw(biwa::gpu::CompareOp::kEqual, StencilOp::kZero, 0, kSize, 0x5A),
                          {ClearColor{.color = {0.0F, 0.0F, 0.0F, 0.0F}, .mask = 0xF}},
                          draw(biwa::gpu::CompareOp::kEqual, StencilOp::kKeep, 0xFF, kSize, 0x5A)}));
    EXPECT_EQ(Pixel(3, 7), 0xFF00'00FFU);
    EXPECT_EQ(Pixel(12, 7), 0U);
    const Device::Stats after = device_->stats();
    EXPECT_EQ(after.targets_in_place - before.targets_in_place, 3U);
    EXPECT_EQ(after.target_copies - before.target_copies, 0U);
}

// --stats' counts of what the device holds: textures, their views, the copies of targets sampled
// while drawn into and buffers, each gone from them once let go.
TEST_F(TextureTest, CountsWhatItHolds) {
    ASSERT_TRUE(Draw(Nearest(target_)));  // a copy of the target
    const Device::Stats before = device_->stats();
    EXPECT_EQ(before.held_target_copies, 1U);
    EXPECT_GE(before.held_target_copy_bytes, std::uint64_t{kSize} * kSize * 4);
    EXPECT_EQ(before.textures, 2U);
    EXPECT_GE(before.texture_bytes, 2 * before.held_target_copy_bytes);
    EXPECT_EQ(before.buffers, 1U);
    EXPECT_GE(before.buffer_bytes + before.imported_bytes, storage_.size());
    {
        const std::shared_ptr<Texture> texture = PatternTexture(kSize, kSize, 2);
        ASSERT_TRUE(Draw(Nearest(texture)));
        ASSERT_TRUE(Draw(Nearest(texture, {.base_layer = 1})));
        const Device::Stats with = device_->stats();
        EXPECT_EQ(with.textures, 3U);
        EXPECT_EQ(with.texture_views, before.texture_views + 2);
        EXPECT_GT(with.texture_bytes, before.texture_bytes);
    }
    // The submissions that used it hold it until they are done and retired, as a wait does.
    target_ = std::make_shared<Texture>(TextureDesc{.width = kSize, .height = kSize});
    ASSERT_TRUE(Draw(Nearest(nullptr)));  // zeros, in a texture of the device's own
    ASSERT_TRUE(Draw(Nearest(nullptr)));
    const Device::Stats after = device_->stats();
    EXPECT_EQ(after.held_target_copies, 0U);
    EXPECT_EQ(after.held_target_copy_bytes, 0U);
    EXPECT_EQ(after.textures, 2U);  // the new target and the zeros
    EXPECT_EQ(after.texture_views, 1U);
    EXPECT_EQ(after.imported_bytes, before.imported_bytes);
    EXPECT_TRUE(after.device_memory_budget != 0 || after.device_memory_used == 0);
}

// Pools in one block of memory, imported once ahead of the submissions that name them, on another
// thread: those make nothing for them, and each reads and writes its own part of the block.
TEST_F(TextureTest, ImportsABlockOfPoolsAhead) {
    const std::uint64_t before = device_->stats().imported_bytes;
    const PageMemory memory(0x8000);
    const std::span<std::byte> block = memory.span();
    const auto first = std::make_shared<Pool>(block.subspan(0x1000, 0x2000));
    const auto second = std::make_shared<Pool>(block.subspan(0x3000, 0x5000));
    std::thread([&] { device_->ImportAhead(*first, block); }).join();
    if (!first->backing) {
        GTEST_SKIP() << "the device does not import host memory";
    }
    device_->ImportAhead(*second, block);
    ASSERT_NE(second->backing, nullptr);
    const auto past = std::make_shared<Pool>(memory.span().subspan(0x4000));
    device_->ImportAhead(*past, block.first(0x6000));
    EXPECT_EQ(past->backing, nullptr);  // it is not in the block

    const auto texture = std::make_shared<Texture>(TextureDesc{.width = 4, .height = 4});
    for (std::size_t i = 0; i < 64; ++i) {
        second->storage()[0x100 + i] = static_cast<std::byte>(i);
    }
    const std::vector<std::byte> bytes(4, std::byte{0x5A});
    const std::vector<std::shared_ptr<const CommandList>> lists = {std::make_shared<const CommandList>(
        CommandList{.commands = {biwa::gpu::UpdateBuffer{.pool = first, .offset = 0x10, .data = bytes},
                                 biwa::gpu::CopyBufferToTexture{
                                     .pool = second, .offset = 0x100, .texture = texture, .width = 4, .height = 4},
                                 biwa::gpu::CopyTextureToBuffer{
                                     .texture = texture, .width = 4, .height = 4, .pool = first, .offset = 0x200}}})};
    const biwa::Result<std::uint64_t> number = device_->Submit(lists);
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(device_->stats().imported_bytes - before, 0x8000U);
    EXPECT_EQ(block[0x1010], std::byte{0x5A});
    EXPECT_EQ(block[0x1013], std::byte{0x5A});
    EXPECT_EQ(block[0x10], std::byte{0});
    EXPECT_TRUE(std::ranges::equal(block.subspan(0x1200, 64), block.subspan(0x3100, 64)));
}

// Textures share the driver's allocations of memory: a scene's hundreds take a few.
TEST_F(TextureTest, SharesMemoryBetweenTextures) {
    ASSERT_TRUE(Draw(Nearest(target_)));
    const Device::Stats before = device_->stats();
    std::vector<std::shared_ptr<Texture>> textures;
    for (int i = 0; i < 40; ++i) {
        textures.push_back(PatternTexture(kSize, kSize, 1));
        ASSERT_TRUE(Draw(Nearest(textures.back())));
    }
    const Device::Stats with = device_->stats();
    EXPECT_EQ(with.textures, before.textures + textures.size());
    EXPECT_LE(with.memory_allocations, before.memory_allocations + 2);
}

// Whether a sample compares is the shader's: a plain sample through a sampler that compares reads
// the depth as a plain one does; a comparison through a sampler that does not compares with
// LESS_OR_EQUAL, and through a view of the stencil compares with the depth. A comparison of a
// texture with no depth is refused.
TEST_F(ShadowTest, SamplesAsTheShaderSaysWhateverIsBound) {
    const auto depth = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    const auto pixel = [&](const BindTexture& bind) -> std::optional<std::uint32_t> {
        const biwa::Result<std::uint64_t> number = Draw(bind, Cleared(depth));
        EXPECT_TRUE(number) << number.error();
        return number ? std::optional(Pixel(5, 5)) : std::nullopt;
    };
    const std::optional<std::uint32_t> plain = pixel(Nearest(depth));
    ASSERT_TRUE(plain);
    EXPECT_EQ(pixel(Shadow(depth)), plain);
    for (const auto& [reference, red] : {std::pair{0.25F, 0xFFU}, std::pair{0.5F, 0xFFU}, std::pair{0.75F, 0x00U}}) {
        program_ = Comparing(reference);
        ASSERT_TRUE(program_);
        EXPECT_EQ(pixel(Nearest(depth)), 0xFF00'0000U | red) << reference;
        EXPECT_EQ(pixel(Nearest(depth, {.stencil = true})), 0xFF00'0000U | red) << reference;
    }
    const biwa::Result<std::uint64_t> number = Draw(Shadow(PatternTexture(kSize, kSize, 1)), Cleared(depth));
    ASSERT_FALSE(number);
    EXPECT_EQ(number.error().message(), "a shadow sample of a texture with no depth");
}

// A depth-stencil texture's stencil, through a view of it: sampled as the unsigned integers it is
// (a variant of the program translated again for it), the nearest texel whatever the sampler's
// filters. The fragment shader scales it to the target's red: stencil / 255.
TEST_F(ShadowTest, SamplesAStencilAsUnsignedIntegers) {
    const std::vector<std::byte> vertex =
        StageBytes(kVertexHeader, 0,
                   {Ald(0, 0x80, 2), Ald(4, 0x90, 2), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), Mov32i(6, 0),
                    Mov32i(7, Bits(1.0F)), AstPosition(0), Ast(4, 0x80), kExit});
    const std::vector<std::byte> fragment =
        StageBytes(kFragmentHeader, 0xF,
                   {Ipa(0, 0x80), Ipa(1, 0x84), Tex(0, 0, 0x20), I2fU32(0, 0), Mov32i(4, Bits(1.0F / 255.0F)),
                    Fmul(0, 0, 4), Mov32i(1, 0), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), kExit});
    const auto translate = [&](std::vector<std::uint32_t> integers) {
        biwa::shader::StageCode vertex_code{.stage = biwa::shader::Stage::kVertex, .bytes = vertex};
        vertex_code.inputs[0] = biwa::shader::InputType::kFloat;
        vertex_code.inputs[1] = biwa::shader::InputType::kFloat;
        biwa::shader::StageCode fragment_code{.stage = biwa::shader::Stage::kFragment, .bytes = fragment};
        fragment_code.integer_textures = std::move(integers);
        const std::array<biwa::shader::StageCode, 2> codes = {vertex_code, fragment_code};
        return biwa::shader::TranslateProgram(codes);
    };
    biwa::Result<std::vector<biwa::shader::Translated>> floats = translate({});
    ASSERT_TRUE(floats) << floats.error();
    ASSERT_EQ((*floats)[1].textures.size(), 1U);
    EXPECT_FALSE((*floats)[1].textures[0].integer);
    std::vector<biwa::gpu::ProgramVariant> asked;
    program_ = std::make_shared<Program>(
        biwa::gpu::TranslatedStage{.spirv = (*floats)[0].spirv, .inputs = (*floats)[0].inputs},
        biwa::gpu::TranslatedStage{
            .spirv = (*floats)[1].spirv,
            .textures = {{.index = 0, .binding = (*floats)[1].textures[0].binding, .type = ViewType::k2D}}},
        [&](const biwa::gpu::ProgramVariant& variant) -> biwa::Result<std::vector<std::vector<std::uint32_t>>> {
            asked.push_back(variant);
            biwa::Result<std::vector<biwa::shader::Translated>> integers = translate({0x20});
            if (!integers) {
                return std::unexpected(std::move(integers).error());
            }
            EXPECT_TRUE((*integers)[1].textures[0].integer);
            return std::vector<std::vector<std::uint32_t>>{(*integers)[0].spirv, (*integers)[1].spirv};
        });
    const auto depth = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    for (const std::uint32_t stencil : {0x5AU, 0xC3U}) {
        BindTexture stencil_view = Nearest(depth, {.stencil = true});
        stencil_view.sampler.min = biwa::gpu::Filter::kLinear;  // not for integers: the nearest texel
        stencil_view.sampler.mag = biwa::gpu::Filter::kLinear;
        const biwa::Result<std::uint64_t> number =
            Draw(stencil_view, {SetRenderTargets{.colors = {target_}, .depth_stencil = depth},
                                biwa::gpu::ClearDepthStencil{.depth = 0.5F, .stencil = stencil}});
        ASSERT_TRUE(number) << number.error();
        EXPECT_EQ(Pixel(0, 0), 0xFF00'0000U | stencil);
        EXPECT_EQ(Pixel(9, 14), 0xFF00'0000U | stencil);
    }
    ASSERT_EQ(asked.size(), 1U);  // one variant, for both draws
    EXPECT_EQ(asked[0].integer_textures.at(1), std::vector<std::uint32_t>{0});
    EXPECT_TRUE(asked[0].integer_textures.at(0).empty());
}

// A shader that samples one texture both ways, its stencil on one path and a depth comparison on
// another, with a stencil view and a sampler that does not compare bound: the plain sample gets
// the stencil, the comparison the depth with LESS_OR_EQUAL. Here both run: red is stencil / 255,
// green the comparison of 0.25 with the cleared depth, 0.5.
TEST_F(ShadowTest, SamplesATextureBothWays) {
    const std::vector<std::byte> vertex =
        StageBytes(kVertexHeader, 0,
                   {Ald(0, 0x80, 2), Ald(4, 0x90, 2), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), Mov32i(6, 0),
                    Mov32i(7, Bits(1.0F)), AstPosition(0), Ast(4, 0x80), kExit});
    const std::vector<std::byte> fragment = StageBytes(
        kFragmentHeader, 0xF,
        {Ipa(0, 0x80), Ipa(1, 0x84), Mov32i(10, Bits(0.25F)), Tex(4, 0, 0x20), TexDc(8, 0, 0x20, 10), I2fU32(4, 4),
         Mov32i(5, Bits(1.0F / 255.0F)), Fmul(0, 4, 5), Fadd(1, 8, kRz), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), kExit});
    const auto translate = [&](std::vector<std::uint32_t> integers) {
        biwa::shader::StageCode vertex_code{.stage = biwa::shader::Stage::kVertex, .bytes = vertex};
        vertex_code.inputs[0] = biwa::shader::InputType::kFloat;
        vertex_code.inputs[1] = biwa::shader::InputType::kFloat;
        biwa::shader::StageCode fragment_code{.stage = biwa::shader::Stage::kFragment, .bytes = fragment};
        fragment_code.integer_textures = std::move(integers);
        const std::array<biwa::shader::StageCode, 2> codes = {vertex_code, fragment_code};
        return biwa::shader::TranslateProgram(codes);
    };
    biwa::Result<std::vector<biwa::shader::Translated>> floats = translate({});
    ASSERT_TRUE(floats) << floats.error();
    ASSERT_EQ((*floats)[1].textures.size(), 2U);  // one handle, a binding each way
    biwa::gpu::TranslatedStage fragment_stage{.spirv = (*floats)[1].spirv};
    for (const biwa::shader::Texture& texture : (*floats)[1].textures) {
        EXPECT_EQ(texture.offset, 0x20U);
        fragment_stage.textures.push_back(
            {.index = 0, .binding = texture.binding, .type = ViewType::k2D, .depth = texture.depth});
    }
    program_ = std::make_shared<Program>(
        biwa::gpu::TranslatedStage{.spirv = (*floats)[0].spirv, .inputs = (*floats)[0].inputs},
        std::move(fragment_stage),
        [&](const biwa::gpu::ProgramVariant& variant) -> biwa::Result<std::vector<std::vector<std::uint32_t>>> {
            EXPECT_EQ(variant.integer_textures.at(1), std::vector<std::uint32_t>{0});
            biwa::Result<std::vector<biwa::shader::Translated>> integers = translate({0x20});
            if (!integers) {
                return std::unexpected(std::move(integers).error());
            }
            for (const biwa::shader::Texture& texture : (*integers)[1].textures) {
                EXPECT_EQ(texture.integer, !texture.depth);
            }
            return std::vector<std::vector<std::uint32_t>>{(*integers)[0].spirv, (*integers)[1].spirv};
        });
    const auto depth = std::make_shared<Texture>(
        TextureDesc{.width = kSize, .height = kSize, .format = biwa::gpu::Format::kDepth24Stencil8});
    const biwa::Result<std::uint64_t> number =
        Draw(Nearest(depth, {.stencil = true}), {SetRenderTargets{.colors = {target_}, .depth_stencil = depth},
                                                 biwa::gpu::ClearDepthStencil{.depth = 0.5F, .stencil = 0x5A}});
    ASSERT_TRUE(number) << number.error();
    EXPECT_EQ(Pixel(0, 0), 0xFF00'FF5AU);
    EXPECT_EQ(Pixel(9, 14), 0xFF00'FF5AU);
}

// 3D textures: the fixture's quad with a fragment shader sampling a 3D texture at (u, v, w).
class VolumeTest : public ImageTest {
   protected:
    std::shared_ptr<Program> Sampling(float w) {
        const std::vector<std::byte> vertex =
            StageBytes(kVertexHeader, 0,
                       {Ald(0, 0x80, 2), Ald(4, 0x90, 2), Mov32i(2, 0), Mov32i(3, Bits(1.0F)), Mov32i(6, 0),
                        Mov32i(7, Bits(1.0F)), AstPosition(0), Ast(4, 0x80), kExit});
        const std::vector<std::byte> fragment = StageBytes(
            kFragmentHeader, 0xF, {Ipa(0, 0x80), Ipa(1, 0x84), Mov32i(2, Bits(w)), Tex(0, 0, 0x20, 4), kExit});
        biwa::shader::StageCode vertex_code{.stage = biwa::shader::Stage::kVertex, .bytes = vertex};
        vertex_code.inputs[0] = biwa::shader::InputType::kFloat;
        vertex_code.inputs[1] = biwa::shader::InputType::kFloat;
        const std::array<biwa::shader::StageCode, 2> codes = {
            vertex_code, biwa::shader::StageCode{.stage = biwa::shader::Stage::kFragment, .bytes = fragment}};
        biwa::Result<std::vector<biwa::shader::Translated>> translated = biwa::shader::TranslateProgram(codes);
        EXPECT_TRUE(translated) << translated.error();
        if (!translated || (*translated)[1].textures.size() != 1) {
            return nullptr;
        }
        const biwa::shader::Translated& stage = (*translated)[1];
        EXPECT_EQ(stage.textures[0].type, biwa::shader::TextureType::k3D);
        return std::make_shared<Program>(
            biwa::gpu::TranslatedStage{.spirv = (*translated)[0].spirv, .inputs = (*translated)[0].inputs},
            biwa::gpu::TranslatedStage{
                .spirv = stage.spirv,
                .textures = {{.index = 0, .binding = stage.textures[0].binding, .type = ViewType::k3D}}});
    }
    static constexpr std::uint32_t kSlices = 4;
};

// Its texels block-linear in the pool, 4 slices in blocks 2 deep: each slice sampled as stored.
TEST_F(VolumeTest, SamplesSlicesOfA3DTexture) {
    const BlockLinear layout{.width = kSize, .height = kSize, .block_height = 1, .depth = kSlices, .block_depth = 1};
    const biwa::gpu::Layout laid = biwa::gpu::LayoutOf(layout);
    std::vector<std::uint32_t> texels(std::size_t{kSize} * kSize * kSlices);
    for (std::uint32_t z = 0; z < kSlices; ++z) {
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                texels[(((z * kSize) + y) * kSize) + x] = Pattern(x, y, z);
            }
        }
    }
    ASSERT_TRUE(biwa::gpu::Tile(layout, laid, 0, 0, {.width = kSize, .height = kSize, .depth = kSlices},
                                std::as_bytes(std::span(texels)), std::span(storage_).subspan(kTextures)));
    const auto volume =
        std::make_shared<Texture>(TextureDesc{.width = kSize, .height = kSize, .depth = kSlices},
                                  biwa::gpu::TextureStorage{.pool = pool_, .offset = kTextures, .layout = layout});
    const std::shared_ptr<Program> flat_program = program_;
    for (const std::uint32_t slice : {0U, 3U}) {
        program_ = Sampling((static_cast<float>(slice) + 0.5F) / kSlices);
        ASSERT_TRUE(program_);
        const biwa::Result<std::uint64_t> number = Draw(Nearest(volume, {.type = ViewType::k3D}));
        ASSERT_TRUE(number) << number.error();
        EXPECT_EQ(Pixel(0, 0), Pattern(0, 0, slice));
        EXPECT_EQ(Pixel(11, 5), Pattern(11, 5, slice));
    }
    // Seen as 3D, a 2D texture fails (and it, sampled as 2D).
    const biwa::Result<std::uint64_t> deep = Draw(Nearest(PatternTexture(kSize, kSize, 1), {.type = ViewType::k3D}));
    ASSERT_FALSE(deep);
    EXPECT_EQ(deep.error().message(), "a texture of 0 slices seen as type 2");
    program_ = flat_program;
    const biwa::Result<std::uint64_t> flat = Draw(Nearest(volume));
    ASSERT_FALSE(flat);
    EXPECT_EQ(flat.error().message(), "a texture of 4 slices seen as type 0");
}

// A compute program storing to every texel of a 3D image (SUST.3D), as a game makes a 3D lookup
// table: B from the slice; then each slice sampled.
TEST_F(VolumeTest, SamplesWhatAComputeProgramStoredToA3DImage) {
    const std::vector<std::byte> code =
        StageBytes(0, 0,
                   {S2r(0, 0x25), S2r(1, 0x26), S2r(2, 0x27), I2f(4, 0), I2f(5, 1), I2f(6, 2),
                    Fmul32i(4, 4, Bits(1.0F / 32)), Fmul32i(5, 5, Bits(1.0F / 32)), Fmul32i(6, 6, Bits(1.0F / 32)),
                    Mov32i(7, Bits(1.0F)), Sust3d(4, 0, 0x120), kExit});
    const biwa::Result<biwa::shader::Translated> translated =
        biwa::shader::Translate({.stage = biwa::shader::Stage::kCompute, .bytes = code, .code_offset = 0x80});
    ASSERT_TRUE(translated) << translated.error();
    ASSERT_EQ(translated->images.size(), 1U);
    EXPECT_EQ(translated->images[0].type, biwa::shader::TextureType::k3D);
    const auto compute = std::make_shared<Program>(biwa::gpu::TranslatedStage{
        .spirv = translated->spirv,
        .images = {{.index = 0, .binding = translated->images[0].binding, .type = ViewType::k3D, .written = true}}});
    const auto volume =
        std::make_shared<Texture>(TextureDesc{.width = kSize, .height = kSize, .depth = kSlices, .storage = true});
    const std::vector<biwa::gpu::Command> stored = {BindProgram{.program = compute},
                                                    BindImage{.stage = biwa::gpu::Stage::kCompute,
                                                              .index = 0,
                                                              .texture = volume,
                                                              .view = {.type = ViewType::k3D, .levels = 1}},
                                                    Dispatch{.x = kSize, .y = kSize, .z = kSlices}};
    for (const std::uint32_t slice : {1U, 2U}) {
        program_ = Sampling((static_cast<float>(slice) + 0.5F) / kSlices);
        ASSERT_TRUE(program_);
        const biwa::Result<std::uint64_t> number = Draw(Nearest(volume, {.type = ViewType::k3D}), stored);
        if (!number && number.error().code() == Errc::kUnsupported) {
            GTEST_SKIP() << number.error();
        }
        ASSERT_TRUE(number) << number.error();
        const std::uint32_t blue = ((slice * 255) + 16) / 32;
        EXPECT_EQ(Pixel(0, 0), Stored(0, 0, blue));
        EXPECT_EQ(Pixel(13, 6), Stored(13, 6, blue));
    }
}

}  // namespace
