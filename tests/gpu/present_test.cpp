// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Presenting to a surface through a swapchain: a headless surface (VK_EXT_headless_surface) stands
// for a window.

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"

namespace {

using biwa::Errc;
using biwa::gpu::ClearColor;
using biwa::gpu::CommandList;
using biwa::gpu::Device;
using biwa::gpu::DeviceOptions;
using biwa::gpu::Format;
using biwa::gpu::Letterbox;
using biwa::gpu::Placement;
using biwa::gpu::PresentMode;
using biwa::gpu::SetRenderTargets;
using biwa::gpu::Texture;
using biwa::gpu::TextureDesc;

constexpr std::uint64_t kForever = ~std::uint64_t{0};

TEST(LetterboxTest, FitsTheFrameWithItsAspectCentred) {
    EXPECT_EQ(Letterbox(1280, 720, 1280, 720), (Placement{.x = 0, .y = 0, .width = 1280, .height = 720}));
    EXPECT_EQ(Letterbox(1280, 720, 1920, 1080), (Placement{.x = 0, .y = 0, .width = 1920, .height = 1080}));
    // A wider window: bars left and right.
    EXPECT_EQ(Letterbox(1280, 720, 2560, 1080), (Placement{.x = 320, .y = 0, .width = 1920, .height = 1080}));
    // A taller one: bars above and below.
    EXPECT_EQ(Letterbox(1920, 1080, 1000, 1000), (Placement{.x = 0, .y = 219, .width = 1000, .height = 562}));
    EXPECT_EQ(Letterbox(1920, 1080, 0, 0), Placement{});
    EXPECT_EQ(Letterbox(16, 9, 1, 100), (Placement{.x = 0, .y = 49, .width = 1, .height = 1}));
}

class PresentTest : public ::testing::Test {
   protected:
    // A device presenting to a headless surface of the size `size_` says, in `mode`; skipped where
    // there is no device or no headless surface.
    void Make(PresentMode mode = PresentMode::kFifo) {
        biwa::gpu::Surface surface = biwa::gpu::HeadlessSurface(0, 0);
        surface.size = [this] { return size_; };
        biwa::Result<std::unique_ptr<Device>> made =
            Device::Create(DeviceOptions{.surface = std::move(surface), .present_mode = mode, .cache_dir = {}});
        if (!made) {
            ASSERT_TRUE(made.error().code() == Errc::kUnsupported || made.error().code() == Errc::kIo) << made.error();
            GTEST_SKIP() << made.error();
        }
        device_ = std::move(*made);
    }
    std::shared_ptr<Texture> Cleared(Format format = Format::kRgba8Unorm) {
        auto texture = std::make_shared<Texture>(TextureDesc{.width = 32, .height = 18, .format = format});
        const std::vector<std::shared_ptr<const CommandList>> lists = {std::make_shared<const CommandList>(
            CommandList{.commands = {SetRenderTargets{.colors = {texture}},
                                     ClearColor{.color = {1.0F, 0.5F, 0.0F, 1.0F}, .mask = 0xF}}})};
        const biwa::Result<std::uint64_t> number = device_->Submit(lists);
        EXPECT_TRUE(number) << number.error();
        return texture;
    }

    std::pair<std::uint32_t, std::uint32_t> size_{64, 64};
    std::unique_ptr<Device> device_;
};

// Frames go to the surface in turn, either way up, letterboxed at the window's size, which may
// change; a minimized window shows nothing, and the frames' count goes on.
TEST_F(PresentTest, PresentsFramesToASurface) {
    Make();
    if (!device_) {
        return;
    }
    const std::shared_ptr<Texture> texture = Cleared();
    for (int i = 0; i < 5; ++i) {
        const biwa::Result<std::uint64_t> number =
            device_->Present(texture, i % 2 == 0 ? Device::Origin::kLowerLeft : Device::Origin::kUpperLeft);
        ASSERT_TRUE(number) << number.error();
        EXPECT_EQ(*number, device_->submitted());
    }
    ASSERT_TRUE(device_->Present(texture, Device::Origin::kLowerLeft, biwa::gpu::Rect{.width = 16, .height = 9}));
    size_ = {100, 30};  // resized
    ASSERT_TRUE(device_->Present(texture, Device::Origin::kLowerLeft));
    const std::uint64_t before = device_->submitted();
    size_ = {0, 0};  // minimized
    const biwa::Result<std::uint64_t> hidden = device_->Present(texture, Device::Origin::kLowerLeft);
    ASSERT_TRUE(hidden) << hidden.error();
    EXPECT_EQ(*hidden, before);
    size_ = {40, 40};
    // An sRGB texture: an sRGB swapchain, so its bytes reach the display as they are.
    const biwa::Result<std::uint64_t> number =
        device_->Present(Cleared(Format::kRgba8Srgb), Device::Origin::kLowerLeft);
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);

    const biwa::Result<Device::Frame> frame = device_->LastFrame();
    ASSERT_TRUE(frame) << frame.error();
    EXPECT_EQ(frame->presents, 9U);
    EXPECT_TRUE(frame->texels.empty());
}

// Mailbox and immediate where the device has them, else FIFO: presenting works either way.
TEST_F(PresentTest, PresentsInEveryMode) {
    for (const PresentMode mode : {PresentMode::kMailbox, PresentMode::kImmediate}) {
        device_.reset();
        Make(mode);
        if (!device_) {
            return;
        }
        const std::shared_ptr<Texture> texture = Cleared();
        for (int i = 0; i < 3; ++i) {
            ASSERT_TRUE(device_->Present(texture, Device::Origin::kLowerLeft));
        }
    }
}

}  // namespace
