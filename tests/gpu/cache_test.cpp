// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The device's caches between runs (skipped without a Vulkan device): Vulkan's pipeline cache
// written when the device ends and read by the next one with the same Biwa, device and driver, and
// what draws with it renders the same.

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/core/file.h"
#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"
#include "page_memory.h"
#include "support/temp_dir.h"

namespace {

using biwa::gpu::Device;
using biwa::gpu::DeviceOptions;

constexpr std::uint64_t kForever = ~std::uint64_t{0};
constexpr std::uint32_t kSize = 16;
constexpr std::uint64_t kUniforms = 0x100;
constexpr std::uint64_t kReadback = 0x400;

// A device on the machine, or none (the test is then skipped).
std::unique_ptr<Device> MakeDevice(const std::filesystem::path& dir) {
    DeviceOptions options;
    options.cache_dir = dir;
    biwa::Result<std::unique_ptr<Device>> made = Device::Create(options);
    if (!made) {
        EXPECT_EQ(made.error().code(), biwa::Errc::kUnsupported) << made.error();
        return nullptr;
    }
    return std::move(*made);
}

// Draws the corner triangle in red on blue with Biwa's own shaders, and gives the texels.
std::vector<std::uint32_t> DrawTriangle(Device& device) {
    PageMemory memory(0x1000);
    const std::span<std::byte> storage = memory.span();
    auto pool = std::make_shared<biwa::gpu::Pool>(storage);
    auto texture = std::make_shared<biwa::gpu::Texture>(biwa::gpu::TextureDesc{.width = kSize, .height = kSize});
    auto program =
        std::make_shared<biwa::gpu::Program>(biwa::gpu::Shader::kCornerTriangle, biwa::gpu::Shader::kUniformColor);
    std::vector<std::byte> red(16);
    const std::array<float, 4> color = {1.0F, 0.0F, 0.0F, 1.0F};
    std::memcpy(red.data(), color.data(), red.size());
    const std::vector<std::shared_ptr<const biwa::gpu::CommandList>> lists = {
        std::make_shared<const biwa::gpu::CommandList>(biwa::gpu::CommandList{
            .commands = {
                biwa::gpu::SetRenderTargets{.colors = {texture}},
                biwa::gpu::ClearColor{.color = {0.0F, 0.0F, 1.0F, 1.0F}, .mask = 0xF},
                biwa::gpu::UpdateBuffer{.pool = pool, .offset = kUniforms, .data = red},
                biwa::gpu::BindProgram{.program = program},
                biwa::gpu::BindUniformBuffer{
                    .stage = biwa::gpu::Stage::kFragment, .index = 0, .pool = pool, .offset = kUniforms, .size = 16},
                biwa::gpu::SetViewport{.width = kSize, .height = kSize},
                biwa::gpu::SetScissor{.width = kSize, .height = kSize}, biwa::gpu::Draw{.first = 0, .count = 3},
                biwa::gpu::CopyTextureToBuffer{
                    .texture = texture, .width = kSize, .height = kSize, .pool = pool, .offset = kReadback}}})};
    const biwa::Result<std::uint64_t> number = device.Submit(lists);
    EXPECT_TRUE(number) << (number ? "" : number.error().message());
    if (!number) {
        return {};
    }
    EXPECT_EQ(device.WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    std::vector<std::uint32_t> texels(std::size_t{kSize} * kSize);
    std::memcpy(texels.data(), storage.data() + kReadback, texels.size() * sizeof(std::uint32_t));
    return texels;
}

TEST(PipelineCacheTest, KeepsVulkansPipelineCacheForTheNextDevice) {
    const biwa::test::TempDir dir;
    std::vector<std::uint32_t> first;
    {
        std::unique_ptr<Device> device = MakeDevice(dir.path());
        if (!device) {
            GTEST_SKIP() << "no Vulkan device";
        }
        EXPECT_EQ(device->stats().pipeline_cache_loaded, 0U);
        EXPECT_EQ(device->cache_problem(), "");
        first = DrawTriangle(*device);
        ASSERT_FALSE(first.empty());
        EXPECT_EQ(first.front(), 0xFF00'00FFU);  // red at the corner
        EXPECT_EQ(first.back(), 0xFFFF'0000U);   // blue past the triangle
    }  // written as the device ends
    const std::filesystem::path file = dir.path() / "pipeline_cache.bin";
    ASSERT_TRUE(std::filesystem::exists(file));
    {
        std::unique_ptr<Device> device = MakeDevice(dir.path());
        ASSERT_NE(device, nullptr);
        EXPECT_GT(device->stats().pipeline_cache_loaded, 0U);
        EXPECT_EQ(device->cache_problem(), "");
        EXPECT_EQ(DrawTriangle(*device), first);
        device->SaveCaches();  // at any time, as a run about to end does
        EXPECT_EQ(device->cache_problem(), "");
    }
    // Another device's or driver's (here: its header changed): not given to the driver.
    biwa::Result<std::vector<std::byte>> bytes = biwa::ReadFileBytes(file);
    ASSERT_TRUE(bytes);
    (*bytes)[30] ^= std::byte{1};
    ASSERT_TRUE(biwa::WriteFileAtomic(file, *bytes));
    {
        std::unique_ptr<Device> device = MakeDevice(dir.path());
        ASSERT_NE(device, nullptr);
        EXPECT_EQ(device->stats().pipeline_cache_loaded, 0U);
        EXPECT_NE(device->cache_problem().find("started again"), std::string::npos) << device->cache_problem();
        EXPECT_EQ(DrawTriangle(*device), first);
    }
    // Written whole again by that device.
    std::unique_ptr<Device> device = MakeDevice(dir.path());
    ASSERT_NE(device, nullptr);
    EXPECT_GT(device->stats().pipeline_cache_loaded, 0U);
}

}  // namespace
