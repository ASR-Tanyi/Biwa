// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Submissions on the machine's Vulkan device (lavapipe in CI): clears read back exactly through
// copies into pools, uniform updates copied back, lists calling lists, the state that lasts from
// one submission to the next, and the objects a list keeps. Skipped without a device.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"
#include "page_memory.h"

namespace {

using biwa::Errc;
using biwa::gpu::BlitTexture;
using biwa::gpu::Call;
using biwa::gpu::ClearColor;
using biwa::gpu::ClearTexture;
using biwa::gpu::CommandList;
using biwa::gpu::CopyBufferToTexture;
using biwa::gpu::CopyTextureToBuffer;
using biwa::gpu::Device;
using biwa::gpu::DeviceOptions;
using biwa::gpu::Pool;
using biwa::gpu::SetRenderTargets;
using biwa::gpu::Texture;
using biwa::gpu::UpdateBuffer;

constexpr std::uint64_t kForever = ~std::uint64_t{0};
constexpr std::array<float, 4> kRed = {1.0F, 0.0F, 0.0F, 1.0F};
constexpr std::array<float, 4> kBlue = {0.0F, 0.0F, 1.0F, 1.0F};
constexpr std::uint32_t kRedTexel = 0xFF00'00FF;  // R, G, B, A in memory order
constexpr std::uint32_t kBlueTexel = 0xFFFF'0000;
constexpr std::uint64_t kReadback = 0x100;

class SubmitTest : public ::testing::Test {
   protected:
    void SetUp() override {
        biwa::Result<std::unique_ptr<Device>> made = Device::Create();
        if (!made) {
            ASSERT_EQ(made.error().code(), Errc::kUnsupported) << made.error();
            GTEST_SKIP() << made.error();
        }
        device_ = std::move(*made);
    }

    static std::shared_ptr<const CommandList> List(std::vector<biwa::gpu::Command> commands) {
        return std::make_shared<const CommandList>(CommandList{.commands = std::move(commands)});
    }
    std::uint64_t Submit(std::vector<std::shared_ptr<const CommandList>> lists) {
        biwa::Result<std::uint64_t> number = device_->Submit(lists);
        EXPECT_TRUE(number) << number.error();
        return number.value_or(0);
    }
    void Finish(std::uint64_t number) {
        const biwa::Result<Device::Wait> waited = device_->WaitFor(number, kForever);
        ASSERT_TRUE(waited) << waited.error();
        EXPECT_NE(*waited, Device::Wait::kTimedOut);
    }
    std::uint32_t Texel(std::uint64_t offset) const {
        std::uint32_t texel = 0;
        std::memcpy(&texel, storage_.data() + offset, sizeof texel);
        return texel;
    }
    // A copy of all of `texture` to kReadback.
    CopyTextureToBuffer ReadBack(const std::shared_ptr<Texture>& texture) const {
        return {.texture = texture,
                .width = texture->desc().width,
                .height = texture->desc().height,
                .pool = pool_,
                .offset = kReadback};
    }

    std::unique_ptr<Device> device_;
    PageMemory memory_{0x1000};  // the device uses it as its own, where it can
    std::span<std::byte> storage_ = memory_.span();
    std::shared_ptr<Pool> pool_ = std::make_shared<Pool>(std::span(storage_));
    std::shared_ptr<Texture> texture_ = std::make_shared<Texture>(biwa::gpu::TextureDesc{.width = 4, .height = 4});
};

// Updates one after another share their barriers, but for one that writes over another's bytes,
// which comes after it; barriers in a row, with nothing between them, are one.
TEST_F(SubmitTest, SharesBarriersBetweenUpdatesInARow) {
    const auto update = [&](std::uint64_t offset, std::byte value) {
        return UpdateBuffer{.pool = pool_, .offset = offset, .data = std::vector<std::byte>(16, value)};
    };
    const auto barriers = [&](std::vector<biwa::gpu::Command> commands) {
        const std::uint64_t before = device_->stats().barriers;
        Finish(Submit({List(std::move(commands))}));
        return device_->stats().barriers - before;
    };
    const std::uint64_t one = barriers({update(0x40, std::byte{1})});
    EXPECT_EQ(barriers({update(0x40, std::byte{2}), update(0x50, std::byte{3}), update(0x30, std::byte{4})}), one);
    EXPECT_EQ(Texel(0x30), 0x0404'0404U);
    EXPECT_EQ(Texel(0x40), 0x0202'0202U);
    EXPECT_EQ(Texel(0x50), 0x0303'0303U);
    EXPECT_EQ(barriers({update(0x40, std::byte{5}), update(0x60, std::byte{6}), update(0x48, std::byte{7})}), one + 1);
    EXPECT_EQ(Texel(0x44), 0x0505'0505U);
    EXPECT_EQ(Texel(0x48), 0x0707'0707U);
    EXPECT_EQ(Texel(0x54), 0x0707'0707U);
    EXPECT_EQ(Texel(0x60), 0x0606'0606U);
    EXPECT_EQ(barriers({update(0x40, std::byte{8}), biwa::gpu::Barrier{}, biwa::gpu::Barrier{}}), one);
}

// Setting the targets that are set leaves the rendering under way as it is.
TEST_F(SubmitTest, GoesOnRenderingToTheSameTargets) {
    const std::uint64_t before = device_->stats().renderings;
    Finish(Submit({List({SetRenderTargets{.colors = {texture_}}, ClearColor{.index = 0, .color = kRed, .mask = 0xF},
                         SetRenderTargets{.colors = {texture_}}, ClearColor{.index = 0, .color = kBlue, .mask = 0xF},
                         ReadBack(texture_)})}));
    EXPECT_EQ(Texel(kReadback), kBlueTexel);
    EXPECT_EQ(device_->stats().renderings - before, 1U);
}

TEST_F(SubmitTest, ClearsAndReadsBackExactly) {
    const std::uint64_t number =
        Submit({List({SetRenderTargets{.colors = {texture_}}, ClearColor{.index = 0, .color = kRed, .mask = 0xF},
                      ReadBack(texture_)})});
    EXPECT_EQ(number, 1U);
    EXPECT_EQ(device_->submitted(), 1U);
    Finish(number);
    for (std::uint64_t i = 0; i < 16; ++i) {
        EXPECT_EQ(Texel(kReadback + (4 * i)), kRedTexel) << i;
    }
    EXPECT_EQ(Texel(kReadback + 64), 0U);  // past the copy
    const Device::Stats stats = device_->stats();
    EXPECT_EQ(stats.submissions, 1U);
    EXPECT_EQ(stats.presents, 0U);
    EXPECT_EQ(device_->WaitFor(number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kAlreadyDone);
    EXPECT_EQ(device_->WaitFor(2, kForever).error().code(), Errc::kInvalidArgument);

    // A rectangle of it after a blue clear, rows packed.
    Finish(Submit(
        {List({ClearColor{.color = kBlue, .mask = 0xF},
               CopyTextureToBuffer{
                   .texture = texture_, .x = 1, .y = 2, .width = 3, .height = 2, .pool = pool_, .offset = 0x200}})}));
    for (std::uint64_t i = 0; i < 6; ++i) {
        EXPECT_EQ(Texel(0x200 + (4 * i)), kBlueTexel) << i;
    }
    EXPECT_EQ(Texel(0x200 + 24), 0U);
}

// R11G11B10F: 1.0, 0.5 and 0.25 are exact in its small floats (exponent bias 15; R and G have 6
// mantissa bits, B 5), packed R low.
TEST_F(SubmitTest, ClearsAPackedFloatTexture) {
    auto packed = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = 4, .height = 4, .format = biwa::gpu::Format::kR11G11B10Float});
    Finish(Submit({List({SetRenderTargets{.colors = {packed}},
                         ClearColor{.color = {1.0F, 0.5F, 0.25F, 1.0F}, .mask = 0xF}, ReadBack(packed)})}));
    constexpr std::uint32_t kExpected = (15U << 6) | ((14U << 6) << 11) | ((13U << 5) << 22);
    static_assert(kExpected == 0x681C'03C0);
    for (std::uint64_t i = 0; i < 16; ++i) {
        EXPECT_EQ(Texel(kReadback + (4 * i)), kExpected) << i;
    }
}

// RGBA32F: four floats a texel, as cleared.
TEST_F(SubmitTest, ClearsAFloatTexture) {
    auto floats = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = 2, .height = 2, .format = biwa::gpu::Format::kRgba32Float});
    Finish(Submit({List({SetRenderTargets{.colors = {floats}},
                         ClearColor{.color = {1.5F, -2.0F, 0.125F, 1e9F}, .mask = 0xF}, ReadBack(floats)})}));
    for (std::uint64_t i = 0; i < 4; ++i) {
        std::array<float, 4> texel{};
        std::memcpy(texel.data(), storage_.data() + kReadback + (16 * i), sizeof texel);
        EXPECT_EQ(texel, (std::array{1.5F, -2.0F, 0.125F, 1e9F})) << i;
    }
}

// R8: a byte a texel, copied out rows packed.
TEST_F(SubmitTest, ClearsAndCopiesAByteTexture) {
    auto red = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = 4, .height = 4, .format = biwa::gpu::Format::kR8Unorm});
    Finish(Submit({List({SetRenderTargets{.colors = {red}}, ClearColor{.color = {1.0F, 0.0F, 0.0F, 1.0F}, .mask = 0xF},
                         ReadBack(red)})}));
    for (std::uint64_t i = 0; i < 16; ++i) {
        EXPECT_EQ(std::to_integer<int>(storage_[kReadback + i]), 0xFF) << i;
    }
    EXPECT_EQ(std::to_integer<int>(storage_[kReadback + 16]), 0);  // past the copy
}

// RG8: two bytes a texel, R first.
TEST_F(SubmitTest, ClearsATwoByteTexture) {
    auto pairs = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = 4, .height = 4, .format = biwa::gpu::Format::kRg8Unorm});
    Finish(Submit({List({SetRenderTargets{.colors = {pairs}},
                         ClearColor{.color = {1.0F, 0.0F, 0.0F, 1.0F}, .mask = 0xF}, ReadBack(pairs)})}));
    for (std::uint64_t i = 0; i < 16; ++i) {
        EXPECT_EQ(std::to_integer<int>(storage_[kReadback + (2 * i)]), 0xFF) << i;
        EXPECT_EQ(std::to_integer<int>(storage_[kReadback + (2 * i) + 1]), 0) << i;
    }
    EXPECT_EQ(std::to_integer<int>(storage_[kReadback + 32]), 0);  // past the copy
}

// RGBA16F: four half floats a texel.
TEST_F(SubmitTest, ClearsAHalfFloatTexture) {
    auto halves = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = 4, .height = 4, .format = biwa::gpu::Format::kRgba16Float});
    Finish(Submit({List({SetRenderTargets{.colors = {halves}},
                         ClearColor{.color = {2.0F, 0.5F, 0.0F, 1.0F}, .mask = 0xF}, ReadBack(halves)})}));
    constexpr std::array<std::uint16_t, 4> kExpected = {0x4000, 0x3800, 0, 0x3C00};
    for (std::uint64_t i = 0; i < 16; ++i) {
        EXPECT_EQ(std::memcmp(&storage_[kReadback + (sizeof kExpected * i)], kExpected.data(), sizeof kExpected), 0)
            << i;
    }
}

// B5G6R5: R, G and B in 5, 6 and 5 bits of a 16-bit word, R at the bottom (0.5 rounds to 16 of 31
// and 32 of 63).
TEST_F(SubmitTest, ClearsAPackedSixteenBitTexture) {
    auto packed = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = 4, .height = 4, .format = biwa::gpu::Format::kB5G6R5Unorm});
    Finish(Submit({List({SetRenderTargets{.colors = {packed}},
                         ClearColor{.color = {1.0F, 0.5F, 0.0F, 1.0F}, .mask = 0xF}, ReadBack(packed)})}));
    constexpr std::uint16_t kExpected = 31U | (32U << 5);
    for (std::uint64_t i = 0; i < 16; ++i) {
        std::uint16_t texel = 0;
        std::memcpy(&texel, storage_.data() + kReadback + (2 * i), sizeof texel);
        EXPECT_EQ(texel, kExpected) << i;
    }
}

// A whole texture cleared outside rendering, then blitted into an sRGB texture of half its size:
// the nearest texels, encoded (0.5 is 0xBC, 0.25 is 0x89).
TEST_F(SubmitTest, ClearsATextureAndBlitsItBetweenFormats) {
    auto packed = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = 8, .height = 8, .format = biwa::gpu::Format::kR11G11B10Float});
    auto srgb = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = 4, .height = 4, .format = biwa::gpu::Format::kRgba8Srgb});
    Finish(Submit({List({ClearTexture{.texture = packed, .color = {1.0F, 0.5F, 0.25F, 1.0F}},
                         ClearTexture{.texture = srgb, .color = {0.0F, 0.0F, 0.0F, 0.0F}},
                         BlitTexture{.source = packed,
                                     .from = {.width = 8, .height = 8},
                                     .destination = srgb,
                                     .to = {.x = 2, .y = 2, .width = 2, .height = 2}},
                         ReadBack(srgb)})}));
    for (std::uint64_t y = 0; y < 4; ++y) {
        for (std::uint64_t x = 0; x < 4; ++x) {
            const std::uint32_t texel = Texel(kReadback + (4 * ((y * 4) + x)));
            if (x < 2 || y < 2) {
                EXPECT_EQ(texel, 0U) << x << "," << y;
                continue;
            }
            EXPECT_EQ(texel & 0xFF, 0xFFU);
            EXPECT_NEAR(static_cast<int>((texel >> 8) & 0xFF), 0xBC, 1);
            EXPECT_NEAR(static_cast<int>((texel >> 16) & 0xFF), 0x89, 1);
            EXPECT_EQ(texel >> 24, 0xFFU);
        }
    }
    const std::vector<std::shared_ptr<const CommandList>> outside = {List({BlitTexture{
        .source = packed, .from = {.width = 9, .height = 8}, .destination = srgb, .to = {.width = 4, .height = 4}}})};
    const biwa::Result<std::uint64_t> refused = device_->Submit(outside);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code(), Errc::kInvalidArgument);
}

// A depth-stencil texture exists, but a submission that uses it fails, saying so.
TEST_F(SubmitTest, RefusesDepthStencilTexturesItCannotRunYet) {
    auto depth = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = 4, .height = 4, .format = biwa::gpu::Format::kDepth24Stencil8});
    const std::vector<std::shared_ptr<const CommandList>> lists = {List({ReadBack(depth)})};
    const biwa::Result<std::uint64_t> number = device_->Submit(lists);
    ASSERT_FALSE(number);
    EXPECT_EQ(number.error().code(), Errc::kUnsupported);
    EXPECT_NE(number.error().message().find("depth-stencil textures are not handled yet"), std::string::npos)
        << number.error();
}

// So does a compressed texture.
TEST_F(SubmitTest, RefusesCompressedTexturesItCannotRunYet) {
    auto compressed = std::make_shared<Texture>(
        biwa::gpu::TextureDesc{.width = 8, .height = 8, .format = biwa::gpu::Format::kBc1RgbaSrgb});
    const std::vector<std::shared_ptr<const CommandList>> lists = {List({ReadBack(compressed)})};
    const biwa::Result<std::uint64_t> number = device_->Submit(lists);
    ASSERT_FALSE(number);
    EXPECT_EQ(number.error().code(), Errc::kUnsupported);
    EXPECT_NE(number.error().message().find("compressed textures are not handled yet"), std::string::npos)
        << number.error();
}

TEST_F(SubmitTest, CopiesBackOnlyWhatTheGpuWrote) {
    const std::vector<std::byte> data = {std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
                                         std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
    storage_[0x48] = std::byte{0x11};
    const std::uint64_t number = Submit({List({UpdateBuffer{.pool = pool_, .offset = 0x40, .data = data}})});
    storage_[0x48] = std::byte{0x22};  // the game writes beside it while the GPU runs
    Finish(number);
    EXPECT_EQ(std::memcmp(storage_.data() + 0x40, data.data(), data.size()), 0);
    EXPECT_EQ(storage_[0x48], std::byte{0x22});
}

// A pool of the device's alone: its zeros copied in once, then only what commands write, kept
// between submissions; the host's bytes are never copied to it again, nor its bytes back.
TEST_F(SubmitTest, KeepsADeviceOnlyPoolOnTheDevice) {
    const auto own = std::make_shared<Pool>(0x100, true);
    const std::vector<std::byte> first = {std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    const std::vector<std::byte> second = {std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
    Finish(Submit({List({UpdateBuffer{.pool = own, .offset = 0, .data = first}})}));
    const std::uint64_t copied = device_->stats().pool_bytes_in;
    Finish(Submit({List({UpdateBuffer{.pool = own, .offset = 4, .data = second}})}));
    EXPECT_EQ(device_->stats().pool_bytes_in, copied);  // not copied in again
    Finish(Submit({List(
        {CopyBufferToTexture{.pool = own, .offset = 0, .texture = texture_, .width = 2, .height = 1},
         CopyTextureToBuffer{.texture = texture_, .width = 2, .height = 1, .pool = pool_, .offset = kReadback}})}));
    EXPECT_EQ(std::memcmp(storage_.data() + kReadback, first.data(), first.size()), 0);
    EXPECT_EQ(std::memcmp(storage_.data() + kReadback + 4, second.data(), second.size()), 0);
    EXPECT_TRUE(std::ranges::all_of(own->storage(), [](std::byte b) { return b == std::byte{0}; }));
}

// Lists that call lists, several lists in one submission, render targets set in one submission and
// used in the next, and a texture only the lists still hold.
TEST_F(SubmitTest, RunsListsAsTheGameRecordedThem) {
    const std::shared_ptr<const CommandList> clear_red = List({ClearColor{.color = kRed, .mask = 0xF}});
    const std::shared_ptr<const CommandList> calls =
        List({SetRenderTargets{.colors = {texture_}}, Call{.list = clear_red}});
    const std::shared_ptr<const CommandList> read_back = List({ReadBack(texture_)});
    texture_.reset();  // the game finalised it after recording
    Finish(Submit({calls, read_back}));
    EXPECT_EQ(Texel(kReadback), kRedTexel);
    EXPECT_EQ(Texel(kReadback + 60), kRedTexel);

    // The targets last until the next SetRenderTargets, across submissions, which run in order
    // though a submission no longer waits for the one before.
    auto other = std::make_shared<Texture>(biwa::gpu::TextureDesc{.width = 2, .height = 2});
    const std::uint64_t set = Submit({List({SetRenderTargets{.colors = {other}}})});
    const std::uint64_t cleared = Submit({List({ClearColor{.color = kBlue, .mask = 0xF}, ReadBack(other)})});
    EXPECT_EQ(cleared, set + 1);
    Finish(cleared);
    EXPECT_EQ(device_->WaitFor(set, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kAlreadyDone);
    EXPECT_EQ(Texel(kReadback), kBlueTexel);
    EXPECT_EQ(Texel(kReadback + 12), kBlueTexel);
    EXPECT_EQ(Texel(kReadback + 16), kRedTexel);  // the 4 x 4 texture's second row, from before
}

// Presented textures become the device's last frame, after what was submitted before them.
TEST_F(SubmitTest, PresentsFrames) {
    biwa::Result<Device::Frame> frame = device_->LastFrame();
    ASSERT_TRUE(frame) << frame.error();
    EXPECT_EQ(frame->presents, 0U);
    EXPECT_TRUE(frame->texels.empty());

    const auto texel = [&](std::size_t i) {
        std::uint32_t value = 0;
        std::memcpy(&value, frame->texels.data() + (4 * i), sizeof value);
        return value;
    };
    Submit({List({SetRenderTargets{.colors = {texture_}}, ClearColor{.color = kRed, .mask = 0xF}})});
    ASSERT_TRUE(device_->Present(texture_));
    frame = device_->LastFrame();
    ASSERT_TRUE(frame) << frame.error();
    EXPECT_EQ(frame->presents, 1U);
    EXPECT_EQ(frame->width, 4U);
    EXPECT_EQ(frame->height, 4U);
    ASSERT_EQ(frame->texels.size(), 64U);
    for (std::size_t i = 0; i < 16; ++i) {
        EXPECT_EQ(texel(i), kRedTexel) << i;
    }

    auto other = std::make_shared<Texture>(biwa::gpu::TextureDesc{.width = 2, .height = 2});
    Submit({List({SetRenderTargets{.colors = {other}}, ClearColor{.color = kBlue, .mask = 0xF}})});
    ASSERT_TRUE(device_->Present(other));
    other.reset();  // the presentation keeps it
    frame = device_->LastFrame();
    ASSERT_TRUE(frame) << frame.error();
    EXPECT_EQ(frame->presents, 2U);
    EXPECT_EQ(frame->width, 2U);
    ASSERT_EQ(frame->texels.size(), 16U);
    EXPECT_EQ(texel(3), kBlueTexel);

    ASSERT_TRUE(device_->Present(texture_));
    frame = device_->LastFrame();
    ASSERT_TRUE(frame) << frame.error();
    EXPECT_EQ(frame->presents, 3U);
    EXPECT_EQ(frame->width, 4U);
    EXPECT_EQ(texel(15), kRedTexel);
}

// A texture presented with the lower-left origin is shown from its last row (row 0 is the bottom),
// one with the upper-left origin from its first; so are copies made bottom up.
TEST_F(SubmitTest, PresentsLowerLeftFramesFromTheirLastRow) {
    auto red = std::make_shared<Texture>(biwa::gpu::TextureDesc{.width = 4, .height = 1});
    Finish(Submit({List({SetRenderTargets{.colors = {red}}, ClearColor{.color = kRed, .mask = 0xF},
                         SetRenderTargets{.colors = {texture_}}, ClearColor{.color = kBlue, .mask = 0xF},
                         BlitTexture{.source = red,
                                     .from = {.width = 4, .height = 1},
                                     .destination = texture_,
                                     .to = {.width = 4, .height = 1}}})}));
    const auto row = [](const Device::Frame& frame, std::size_t y) {
        std::array<std::uint32_t, 4> texels{};
        std::memcpy(texels.data(), frame.texels.data() + (16 * y), sizeof texels);
        return texels;
    };
    constexpr std::array<std::uint32_t, 4> kRedRow = {kRedTexel, kRedTexel, kRedTexel, kRedTexel};
    constexpr std::array<std::uint32_t, 4> kBlueRow = {kBlueTexel, kBlueTexel, kBlueTexel, kBlueTexel};

    ASSERT_TRUE(device_->Present(texture_, Device::Origin::kLowerLeft));
    biwa::Result<Device::Frame> frame = device_->LastFrame();
    ASSERT_TRUE(frame) << frame.error();
    EXPECT_EQ(row(*frame, 0), kBlueRow);
    EXPECT_EQ(row(*frame, 3), kRedRow);

    ASSERT_TRUE(device_->Present(texture_, Device::Origin::kUpperLeft));
    frame = device_->LastFrame();
    ASSERT_TRUE(frame) << frame.error();
    EXPECT_EQ(row(*frame, 0), kRedRow);
    EXPECT_EQ(row(*frame, 3), kBlueRow);

    // Rows 0 to 1 of columns 1 to 2, bottom up: row 1 (blue), then row 0 (red).
    Finish(Submit({List({CopyTextureToBuffer{.texture = texture_,
                                             .x = 1,
                                             .width = 2,
                                             .height = 2,
                                             .pool = pool_,
                                             .offset = kReadback,
                                             .bottom_up = true}})}));
    EXPECT_EQ(Texel(kReadback), kBlueTexel);
    EXPECT_EQ(Texel(kReadback + 4), kBlueTexel);
    EXPECT_EQ(Texel(kReadback + 8), kRedTexel);
    EXPECT_EQ(Texel(kReadback + 12), kRedTexel);
    EXPECT_EQ(Texel(kReadback + 16), 0U);
}

// Texels copied from a pool into a texture, the pool's rows further apart than they are wide, then
// back out to rows as far apart: the texture's texels outside the rectangle keep their clear, and
// the bytes between the rows read back stay the game's.
TEST_F(SubmitTest, CopiesBetweenPoolsAndTexturesWithRowsApart) {
    constexpr std::uint64_t kSource = 0x400;
    constexpr std::uint32_t kRowLength = 5;  // texels; the rectangle is 2 x 3
    constexpr std::uint32_t kGap = 0xCCCC'CCCC;
    for (std::uint32_t row = 0; row < 3; ++row) {
        for (std::uint32_t x = 0; x < kRowLength; ++x) {
            const std::uint32_t value = x < 2 ? 0xFF00'0000U | (row << 8) | x : kGap;
            std::memcpy(storage_.data() + kSource + (std::size_t{4} * ((row * kRowLength) + x)), &value, sizeof value);
            std::memcpy(storage_.data() + kReadback + (std::size_t{4} * ((row * kRowLength) + x)), &kGap, sizeof kGap);
        }
    }
    Finish(Submit(
        {List({SetRenderTargets{.colors = {texture_}}, ClearColor{.color = kBlue, .mask = 0xF},
               CopyBufferToTexture{.pool = pool_,
                                   .offset = kSource,
                                   .row_length = kRowLength,
                                   .texture = texture_,
                                   .x = 1,
                                   .y = 1,
                                   .width = 2,
                                   .height = 3},
               CopyTextureToBuffer{.texture = texture_,
                                   .x = 1,
                                   .y = 1,
                                   .width = 2,
                                   .height = 3,
                                   .pool = pool_,
                                   .offset = kReadback,
                                   .row_length = kRowLength},
               CopyTextureToBuffer{.texture = texture_, .width = 4, .height = 4, .pool = pool_, .offset = 0x800}})}));
    for (std::uint32_t row = 0; row < 3; ++row) {
        for (std::uint32_t x = 0; x < kRowLength; ++x) {
            const std::uint32_t expected = x < 2 ? 0xFF00'0000U | (row << 8) | x : kGap;
            EXPECT_EQ(Texel(kReadback + (std::uint64_t{4} * ((row * kRowLength) + x))), expected) << row << ", " << x;
        }
    }
    for (std::uint32_t y = 0; y < 4; ++y) {
        for (std::uint32_t x = 0; x < 4; ++x) {
            const bool copied = x >= 1 && x <= 2 && y >= 1;
            const std::uint32_t expected = copied ? 0xFF00'0000U | ((y - 1) << 8) | (x - 1) : kBlueTexel;
            EXPECT_EQ(Texel(0x800 + (std::uint64_t{4} * ((y * 4) + x))), expected) << x << ", " << y;
        }
    }
}

// Copies into and out of a level and a layer other than the first: the rectangle in that image,
// nothing else touched.
TEST_F(SubmitTest, CopiesBetweenPoolsAndALevelAndLayerOfATexture) {
    auto layered = std::make_shared<Texture>(biwa::gpu::TextureDesc{.width = 4, .height = 4, .levels = 2, .layers = 2});
    constexpr std::uint64_t kSource = 0x400;
    const std::array<std::uint32_t, 4> texels = {0xFF00'0001, 0xFF00'0002, 0xFF00'0003, 0xFF00'0004};
    std::memcpy(storage_.data() + kSource, texels.data(), sizeof texels);
    std::vector<std::byte> zeros(16);
    Finish(Submit({List(
        {UpdateBuffer{.pool = pool_, .offset = 0x800, .data = zeros},
         CopyBufferToTexture{
             .pool = pool_, .offset = 0x800, .texture = layered, .width = 2, .height = 2, .level = 1, .layer = 0},
         CopyBufferToTexture{
             .pool = pool_, .offset = kSource, .texture = layered, .width = 2, .height = 2, .level = 1, .layer = 1},
         CopyTextureToBuffer{
             .texture = layered, .width = 2, .height = 2, .pool = pool_, .offset = kReadback, .level = 1, .layer = 1},
         CopyTextureToBuffer{.texture = layered,
                             .x = 1,
                             .y = 1,
                             .width = 1,
                             .height = 1,
                             .pool = pool_,
                             .offset = 0x900,
                             .level = 1,
                             .layer = 0}})}));
    for (std::uint32_t i = 0; i < 4; ++i) {
        EXPECT_EQ(Texel(kReadback + (std::uint64_t{4} * i)), texels.at(i)) << i;
    }
    EXPECT_EQ(Texel(0x900), 0U);  // layer 0 of level 1: what was copied there, not layer 1's
}

// A blit from a level and layer of one texture to a level and layer of another, as is and mirrored
// in y (the source's rows in the opposite order).
TEST_F(SubmitTest, BlitsBetweenLevelsAndLayersAndMirrorsInY) {
    auto layered = std::make_shared<Texture>(biwa::gpu::TextureDesc{.width = 4, .height = 4, .levels = 2, .layers = 2});
    auto other = std::make_shared<Texture>(biwa::gpu::TextureDesc{.width = 4, .height = 4, .levels = 2, .layers = 3});
    constexpr std::uint64_t kSource = 0x400;
    const std::array<std::uint32_t, 4> texels = {0xFF00'0001, 0xFF00'0002, 0xFF00'0003, 0xFF00'0004};  // 2 x 2
    std::memcpy(storage_.data() + kSource, texels.data(), sizeof texels);
    const BlitTexture blit{.source = layered,
                           .from = {.width = 2, .height = 2},
                           .destination = other,
                           .to = {.width = 2, .height = 2},
                           .from_level = 1,
                           .from_layer = 1,
                           .to_level = 1,
                           .to_layer = 2};
    BlitTexture mirrored = blit;
    mirrored.to_layer = 0;
    mirrored.mirror_y = true;
    Finish(Submit({List(
        {CopyBufferToTexture{
             .pool = pool_, .offset = kSource, .texture = layered, .width = 2, .height = 2, .level = 1, .layer = 1},
         blit, mirrored,
         CopyTextureToBuffer{
             .texture = other, .width = 2, .height = 2, .pool = pool_, .offset = kReadback, .level = 1, .layer = 2},
         CopyTextureToBuffer{
             .texture = other, .width = 2, .height = 2, .pool = pool_, .offset = 0x900, .level = 1, .layer = 0}})}));
    for (std::uint32_t i = 0; i < 4; ++i) {
        EXPECT_EQ(Texel(kReadback + (std::uint64_t{4} * i)), texels.at(i)) << i;
    }
    const std::array<std::uint32_t, 4> flipped = {texels[2], texels[3], texels[0], texels[1]};
    for (std::uint32_t i = 0; i < 4; ++i) {
        EXPECT_EQ(Texel(0x900 + (std::uint64_t{4} * i)), flipped.at(i)) << i;
    }
    BlitTexture past = blit;
    past.from_layer = 2;  // the source has 2
    const std::vector<std::shared_ptr<const CommandList>> outside = {List({past})};
    EXPECT_FALSE(device_->Submit(outside));
}

// A pool whose memory is not page-aligned, or any pool on a device told not to import them, goes
// through a buffer of the device's: copied whole before the submission, its texels written by the
// device copied back after. A page-aligned pool on a device that imports host memory is the
// device's own: nothing is copied either way, and the texels land in it all the same.
TEST_F(SubmitTest, CopiesPoolsOnlyWhereItCannotUseThemAsItsOwn) {
    const auto clear_and_read = [&](Device& device, const std::shared_ptr<Pool>& pool) {
        const std::vector<std::shared_ptr<const CommandList>> lists = {
            List({SetRenderTargets{.colors = {texture_}}, ClearColor{.color = kRed, .mask = 0xF},
                  CopyTextureToBuffer{.texture = texture_, .width = 4, .height = 4, .pool = pool}})};
        const biwa::Result<std::uint64_t> number = device.Submit(lists);
        ASSERT_TRUE(number) << number.error();
        ASSERT_TRUE(device.WaitFor(*number, kForever));
        std::uint32_t texel = 0;
        std::memcpy(&texel, pool->storage().data() + 60, sizeof texel);
        EXPECT_EQ(texel, kRedTexel);
    };
    std::vector<std::byte> unaligned(0x1001);
    const auto odd = std::make_shared<Pool>(std::span(unaligned).subspan(1));
    clear_and_read(*device_, odd);
    const Device::Stats stats = device_->stats();
    EXPECT_EQ(stats.pool_bytes_in, 0x1000U);  // the whole pool, before the submission
    EXPECT_EQ(stats.bytes_back, 64U);         // the texels copied out
    clear_and_read(*device_, pool_);
    const bool imports = device_->stats().pool_bytes_in == 0x1000U;  // lavapipe does
    EXPECT_EQ(device_->stats().bytes_back, imports ? 64U : 128U);
    texture_ = std::make_shared<Texture>(texture_->desc());  // of the next device
    biwa::Result<std::unique_ptr<Device>> copying =
        Device::Create(DeviceOptions{.surface = {}, .import_pools = false, .cache_dir = {}});
    ASSERT_TRUE(copying) << copying.error();
    PageMemory memory(0x1000);
    clear_and_read(**copying, std::make_shared<Pool>(memory.span()));
    EXPECT_EQ((*copying)->stats().pool_bytes_in, 0x1000U);
    EXPECT_EQ((*copying)->stats().bytes_back, 64U);
}

// Submissions overlap: the next is submitted while the last runs, two at once at most; one that
// names a pool copied into the device's buffer waits for the last that named it first.
TEST_F(SubmitTest, SubmitsWhileTheLastRunsAndWaitsOnlyForWhatItMust) {
    // Many submissions of imported pools: none waits until two are running.
    const auto clear = [&](const std::array<float, 4>& color) {
        return Submit({List(
            {SetRenderTargets{.colors = {texture_}}, ClearColor{.color = color, .mask = 0xF}, ReadBack(texture_)})});
    };
    std::uint64_t last = 0;
    for (int i = 0; i < 8; ++i) {
        last = clear(i % 2 == 0 ? kRed : kBlue);
    }
    Finish(last);
    EXPECT_EQ(Texel(kReadback), kBlueTexel);  // the last, which ran last
    // A copied pool: written back between the submissions that name it.
    std::vector<std::byte> unaligned(0x1001);
    const auto copied = std::make_shared<Pool>(std::span(unaligned).subspan(1));
    const auto read_into = [&](const std::array<float, 4>& color) {
        return Submit({List({SetRenderTargets{.colors = {texture_}}, ClearColor{.color = color, .mask = 0xF},
                             CopyTextureToBuffer{.texture = texture_, .width = 4, .height = 4, .pool = copied}})});
    };
    read_into(kRed);
    const std::uint64_t blue = read_into(kBlue);
    Finish(blue);
    std::uint32_t texel = 0;
    std::memcpy(&texel, copied->storage().data(), sizeof texel);
    EXPECT_EQ(texel, kBlueTexel);
    EXPECT_EQ(device_->stats().bytes_back, 128U);  // both copies' texels, in order
}

TEST_F(SubmitTest, RefusesWhatItCannotRunYet) {
    const auto refused = [&](std::vector<biwa::gpu::Command> commands) {
        const std::vector<std::shared_ptr<const CommandList>> lists = {List(std::move(commands))};
        const biwa::Result<std::uint64_t> number = device_->Submit(lists);
        return number ? biwa::Error(Errc::kInternal, "submitted") : number.error();
    };
    EXPECT_EQ(refused({ClearColor{.color = kRed, .mask = 0xF}}).message(), "a clear or draw with no render targets");
    EXPECT_EQ(refused({SetRenderTargets{.colors = {texture_}}, ClearColor{.color = kRed, .mask = 0x1}}),
              biwa::Error(Errc::kUnsupported, "a clear of some channels only (mask 0x1)"));
    EXPECT_EQ(refused({ClearColor{.index = 1, .color = kRed, .mask = 0xF}}).code(), Errc::kInvalidArgument);
    EXPECT_EQ(refused({UpdateBuffer{.pool = pool_, .offset = 2, .data = std::vector<std::byte>(4)}}).code(),
              Errc::kUnsupported);
    EXPECT_EQ(refused({CopyTextureToBuffer{.texture = texture_, .x = 2, .width = 3, .height = 1, .pool = pool_}}),
              biwa::Error(Errc::kInvalidArgument,
                          "a copy of 3 x 1 texels at (2, 0) of level 0 (4 x 4), layer 0 of a texture of 1 levels, 1 "
                          "layers"));
    EXPECT_EQ(
        refused({CopyTextureToBuffer{.texture = texture_, .width = 1, .height = 1, .pool = pool_, .level = 1}}).code(),
        Errc::kInvalidArgument);
    EXPECT_EQ(
        refused({CopyBufferToTexture{.pool = pool_, .texture = texture_, .width = 1, .height = 1, .layer = 1}}).code(),
        Errc::kInvalidArgument);
    EXPECT_EQ(
        refused({CopyTextureToBuffer{.texture = texture_, .width = 4, .height = 4, .pool = pool_, .offset = 0xFC4}})
            .code(),
        Errc::kInvalidArgument);
    EXPECT_EQ(
        refused({CopyBufferToTexture{.pool = pool_, .row_length = 2, .texture = texture_, .width = 3, .height = 1}}),
        biwa::Error(Errc::kInvalidArgument, "a copy of rows of 3 texels 2 texels apart"));
    EXPECT_EQ(
        refused({CopyBufferToTexture{.pool = pool_, .offset = 0xFF8, .texture = texture_, .width = 4, .height = 1}}),
        biwa::Error(Errc::kInvalidArgument, "a copy of 0x10 bytes at 0xff8 of a pool of 0x1000"));
    EXPECT_EQ(device_->submitted(), 0U);

    // Nothing of them ran; the device goes on.
    Finish(Submit(
        {List({SetRenderTargets{.colors = {texture_}}, ClearColor{.color = kBlue, .mask = 0xF}, ReadBack(texture_)})}));
    EXPECT_EQ(Texel(kReadback), kBlueTexel);
}

}  // namespace
