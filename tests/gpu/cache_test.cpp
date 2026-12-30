// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The device's caches between runs (skipped without a Vulkan device): Vulkan's pipeline cache
// written when the device ends and read by the next one with the same Biwa, device and driver; the
// record of pipelines made, which the next device makes on its workers before its draws need them;
// and what draws with them render the same.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/core/file.h"
#include "biwa/core/record_file.h"
#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"
#include "page_memory.h"
#include "pipelines.h"
#include "support/temp_dir.h"

namespace {

using biwa::gpu::Device;
using biwa::gpu::DeviceOptions;

constexpr std::uint64_t kForever = ~std::uint64_t{0};
constexpr std::uint32_t kSize = 16;
constexpr std::uint64_t kUniforms = 0x100;
constexpr std::uint64_t kReadback = 0x400;

// A device on the machine, or none (the test is then skipped).
std::unique_ptr<Device> MakeDevice(const std::optional<std::filesystem::path>& dir, unsigned threads = 0,
                                   bool link_pipelines = true) {
    DeviceOptions options;
    options.cache_dir = dir;
    options.compile_threads = threads;
    options.link_pipelines = link_pipelines;
    biwa::Result<std::unique_ptr<Device>> made = Device::Create(options);
    if (!made) {
        EXPECT_EQ(made.error().code(), biwa::Errc::kUnsupported) << made.error();
        return nullptr;
    }
    return std::move(*made);
}

// Draws the corner triangle in red on blue with Biwa's own shaders (as a list of triangles, or as a
// strip: another pipeline), and gives the texels.
std::vector<std::uint32_t> DrawTriangle(Device& device,
                                        biwa::gpu::Primitive primitive = biwa::gpu::Primitive::kTriangles) {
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
                biwa::gpu::SetScissor{.width = kSize, .height = kSize},
                biwa::gpu::Draw{.primitive = primitive, .first = 0, .count = 3},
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

// A pipeline's key as the record holds it: read back as it was written, whatever of it is set, and
// each part of it told apart; bytes that are not a whole key are none.
TEST(PipelineCacheTest, RecordsEveryPartOfAPipelinesKey) {
    using biwa::gpu::PipelineKey;
    const PipelineKey plain{.formats = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB},
                            .depth_stencil = VK_FORMAT_D24_UNORM_S8_UINT,
                            .vertex = {.attributes = {{.location = 1, .stream = 2, .offset = 3}},
                                       .streams = {{2, {.stride = 16, .divisor = 1}}}},
                            .blends = {std::nullopt, biwa::gpu::BlendFunction{}},
                            .masks = {0xF, 0xF}};
    std::vector<PipelineKey> keys(8, plain);
    keys[1].masks[1] = 0x7;
    keys[2].logic_op = biwa::gpu::LogicOp::kXor;
    keys[3].logic_op = biwa::gpu::LogicOp::kCopy;  // not the same as none: it turns blending off
    keys[4].samples = 4;
    keys[4].sample_mask = 0xF;
    keys[5] = keys[4];
    keys[5].sample_mask = 0x5;
    keys[6] = keys[4];
    keys[6].alpha_to_coverage = true;
    keys[7].vertex.attributes[0].format = biwa::gpu::VertexFormat::kRgba32Uint;  // the last format
    for (const PipelineKey& key : keys) {
        const std::vector<std::byte> bytes = biwa::gpu::SerializeKey(key);
        EXPECT_EQ(biwa::gpu::DeserializeKey(bytes), key);
        EXPECT_EQ(std::ranges::count(keys, bytes, biwa::gpu::SerializeKey), 1);
        EXPECT_FALSE(biwa::gpu::DeserializeKey(std::span(bytes).first(bytes.size() - 1)));
    }
    PipelineKey wrong = plain;
    wrong.masks = {0xF};  // one mask for two targets
    EXPECT_FALSE(biwa::gpu::DeserializeKey(biwa::gpu::SerializeKey(wrong)));
    wrong.masks = {0xF, 0x10};
    EXPECT_FALSE(biwa::gpu::DeserializeKey(biwa::gpu::SerializeKey(wrong)));
    wrong = plain;
    wrong.samples = 3;
    EXPECT_FALSE(biwa::gpu::DeserializeKey(biwa::gpu::SerializeKey(wrong)));
    wrong.samples = 4;
    wrong.sample_mask = 0x10;  // a fifth sample
    EXPECT_FALSE(biwa::gpu::DeserializeKey(biwa::gpu::SerializeKey(wrong)));
}

// The record of pipelines: what one device made, the next makes on its workers from its start, and
// its draws make none; records it cannot use are dropped.
TEST(PipelineCacheTest, MakesRecordedPipelinesAheadOfTheDraws) {
    const biwa::test::TempDir dir;
    std::vector<std::uint32_t> listed;
    std::vector<std::uint32_t> strip;
    {
        std::unique_ptr<Device> device = MakeDevice(dir.path());
        if (!device) {
            GTEST_SKIP() << "no Vulkan device";
        }
        listed = DrawTriangle(*device);
        strip = DrawTriangle(*device, biwa::gpu::Primitive::kTriangleStrip);
        listed = DrawTriangle(*device);  // made already
        const Device::Stats stats = device->stats();
        EXPECT_EQ(stats.pipelines_recorded, 0U);
        EXPECT_EQ(stats.pipelines_at_draws, 2U);
        EXPECT_GT(stats.pipeline_compile_ns, 0U);
    }
    EXPECT_EQ(strip, listed);  // the same triangle
    {
        std::unique_ptr<Device> device = MakeDevice(dir.path(), 2);
        ASSERT_NE(device, nullptr);
        EXPECT_EQ(device->cache_problem(), "");
        device->WaitForPipelinesAhead();
        Device::Stats stats = device->stats();
        EXPECT_EQ(stats.pipelines_recorded, 2U);
        EXPECT_EQ(stats.pipelines_ahead, 2U);
        EXPECT_EQ(stats.pipelines_ahead_failed, 0U);
        EXPECT_EQ(device->pipelines_ahead().made, 2U);
        EXPECT_EQ(device->pipelines_ahead().recorded, 2U);
        EXPECT_EQ(DrawTriangle(*device), listed);
        EXPECT_EQ(DrawTriangle(*device, biwa::gpu::Primitive::kTriangleStrip), strip);
        stats = device->stats();
        EXPECT_EQ(stats.pipelines_at_draws, 0U);
    }
    // Draws at once, while the worker may still be making them: they wait, and still make none.
    {
        std::unique_ptr<Device> device = MakeDevice(dir.path(), 1);
        ASSERT_NE(device, nullptr);
        EXPECT_EQ(DrawTriangle(*device, biwa::gpu::Primitive::kTriangleStrip), strip);
        EXPECT_EQ(DrawTriangle(*device), listed);
        EXPECT_EQ(device->stats().pipelines_at_draws, 0U);
    }
    // A pipeline of a shape the record does not have: dropped, and the file written without it.
    const std::filesystem::path file = dir.path() / "pipelines.bin";
    biwa::Result<std::vector<std::byte>> bytes = biwa::ReadFileBytes(file);
    ASSERT_TRUE(bytes);
    // Another driver makes them again (Vulkan's own cache is one driver's): none is named.
    const auto names_a_driver = [](std::span<const std::byte> of) {
        const std::string_view text(reinterpret_cast<const char*>(of.data()), of.size());
        return text.substr(0, 256).contains("driver");
    };
    EXPECT_FALSE(names_a_driver(*bytes));
    const biwa::Result<std::vector<std::byte>> vulkans = biwa::ReadFileBytes(dir.path() / "pipeline_cache.bin");
    ASSERT_TRUE(vulkans);
    EXPECT_TRUE(names_a_driver(*vulkans));
    std::vector<std::byte> stray(1 + 32 + 8, std::byte{0});
    stray.front() = static_cast<std::byte>('P');
    const std::vector<std::byte> framed = biwa::RecordFile::Framed(stray);
    bytes->insert(bytes->end(), framed.begin(), framed.end());
    ASSERT_TRUE(biwa::WriteFileAtomic(file, *bytes));
    {
        std::unique_ptr<Device> device = MakeDevice(dir.path());
        ASSERT_NE(device, nullptr);
        EXPECT_NE(device->cache_problem().find("could not be used"), std::string::npos) << device->cache_problem();
        device->WaitForPipelinesAhead();
        EXPECT_EQ(device->stats().pipelines_ahead, 2U);
    }
    std::unique_ptr<Device> device = MakeDevice(dir.path());
    ASSERT_NE(device, nullptr);
    EXPECT_EQ(device->cache_problem(), "");
    EXPECT_EQ(device->stats().pipelines_recorded, 2U);
}

// The corner triangle drawn with each part of a pipeline's key changed in turn, each into a texture of
// its own: the texels of all.
constexpr std::uint64_t kDrawnStates = 8;
std::vector<std::uint32_t> DrawStates(Device& device, const std::shared_ptr<biwa::gpu::Program>& program) {
    using biwa::gpu::Command;
    constexpr std::uint64_t kTexels = std::uint64_t{kSize} * kSize * 4;
    auto pool = std::make_shared<biwa::gpu::Pool>(0x400 + (kDrawnStates * kTexels));
    const std::array<float, 4> color = {1.0F, 0.5F, 0.0F, 0.5F};
    std::memcpy(pool->storage().data() + kUniforms, color.data(), sizeof color);
    std::vector<Command> commands = {
        biwa::gpu::BindProgram{.program = program},
        biwa::gpu::BindUniformBuffer{
            .stage = biwa::gpu::Stage::kFragment, .index = 0, .pool = pool, .offset = kUniforms, .size = 16},
        biwa::gpu::SetViewport{.width = kSize, .height = kSize},
        biwa::gpu::SetScissor{.width = kSize, .height = kSize}};
    std::uint64_t drawn = 0;
    const auto draw = [&](const std::vector<Command>& state, bool depth = false, std::uint32_t samples = 1,
                          biwa::gpu::Primitive primitive = biwa::gpu::Primitive::kTriangles) {
        const biwa::gpu::TextureDesc desc{.width = kSize, .height = kSize};
        biwa::gpu::TextureDesc drawn_to = desc;
        drawn_to.samples = samples;
        biwa::gpu::TextureDesc deep = drawn_to;
        deep.format = biwa::gpu::Format::kDepth24Stencil8;
        const auto target = std::make_shared<biwa::gpu::Texture>(drawn_to);
        const auto read = samples == 1 ? target : std::make_shared<biwa::gpu::Texture>(desc);
        commands.emplace_back(biwa::gpu::SetRenderTargets{
            .colors = {target}, .depth_stencil = depth ? std::make_shared<biwa::gpu::Texture>(deep) : nullptr});
        commands.emplace_back(biwa::gpu::ClearColor{.color = {0.25F, 0.5F, 1.0F, 1.0F}, .mask = 0xF});
        if (depth) {
            commands.emplace_back(biwa::gpu::ClearDepthStencil{});
        }
        commands.insert(commands.end(), state.begin(), state.end());
        commands.emplace_back(biwa::gpu::Draw{.primitive = primitive, .first = 0, .count = 3});
        if (samples != 1) {
            commands.emplace_back(biwa::gpu::BlitTexture{.source = target,
                                                         .from = {.width = kSize, .height = kSize},
                                                         .destination = read,
                                                         .to = {.width = kSize, .height = kSize}});
        }
        commands.emplace_back(biwa::gpu::CopyTextureToBuffer{
            .texture = read, .width = kSize, .height = kSize, .pool = pool, .offset = 0x400 + (drawn++ * kTexels)});
    };
    draw({});
    draw({}, false, 1, biwa::gpu::Primitive::kTriangleStrip);
    draw({}, true);
    draw({biwa::gpu::SetDepthClamp{.clamp = true}}, true);
    draw({biwa::gpu::SetDepthClamp{}, biwa::gpu::SetSampleMask{.mask = 0b0011}}, false, 4);
    draw({biwa::gpu::SetChannelMasks{.masks = {0b0101}}});
    draw({biwa::gpu::SetChannelMasks{}, biwa::gpu::SetColorState{.logic_op = biwa::gpu::LogicOp::kXor}});
    draw({biwa::gpu::SetColorState{.blended = 1},
          biwa::gpu::SetBlendFunction{.function = {.src_color = biwa::gpu::BlendFactor::kSrcAlpha,
                                                   .dst_color = biwa::gpu::BlendFactor::kOneMinusSrcAlpha}}});
    EXPECT_EQ(drawn, kDrawnStates);
    const std::vector<std::shared_ptr<const biwa::gpu::CommandList>> lists = {
        std::make_shared<const biwa::gpu::CommandList>(biwa::gpu::CommandList{.commands = std::move(commands)})};
    const biwa::Result<std::uint64_t> number = device.Submit(lists);
    EXPECT_TRUE(number) << (number ? "" : number.error().message());
    if (!number) {
        return {};
    }
    EXPECT_EQ(device.WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    std::vector<std::uint32_t> texels(kDrawnStates * kTexels / 4);
    std::memcpy(texels.data(), pool->storage().data() + 0x400, texels.size() * 4);
    return texels;
}
std::shared_ptr<biwa::gpu::Program> MakeProgram() {
    return std::make_shared<biwa::gpu::Program>(biwa::gpu::Shader::kCornerTriangle, biwa::gpu::Shader::kUniformColor);
}

// Pipelines linked from a program's stages, compiled before its first draw, draw what whole ones do,
// whatever the state; and the next device makes those whole, ahead of the draws, and no stages.
TEST(PipelineCacheTest, LinksPipelinesFromStagesCompiledAhead) {
    const biwa::test::TempDir dir;
    std::vector<std::uint32_t> whole;
    {
        std::unique_ptr<Device> device = MakeDevice(std::nullopt, 2, false);
        if (!device) {
            GTEST_SKIP() << "no Vulkan device";
        }
        const std::shared_ptr<biwa::gpu::Program> program = MakeProgram();
        device->MakeAhead(*program);
        device->WaitForPipelinesAhead();
        whole = DrawStates(*device, program);
        EXPECT_EQ(device->stats().stages_ahead, 0U);
        EXPECT_EQ(device->stats().pipelines_at_draws, kDrawnStates);
        EXPECT_EQ(device->stats().pipelines_linked, 0U);
    }
    const auto differ = [&](std::uint64_t a, std::uint64_t b) {
        constexpr std::size_t kTexels = std::size_t{kSize} * kSize;
        return !std::equal(whole.begin() + static_cast<std::ptrdiff_t>(a * kTexels),
                           whole.begin() + static_cast<std::ptrdiff_t>((a + 1) * kTexels),
                           whole.begin() + static_cast<std::ptrdiff_t>(b * kTexels));
    };
    ASSERT_EQ(whole.size(), kDrawnStates * kSize * kSize);
    for (const std::uint64_t state : {4U, 5U, 6U, 7U}) {
        EXPECT_TRUE(differ(0, state)) << state;  // the state is seen
    }
    {
        std::unique_ptr<Device> device = MakeDevice(dir.path(), 2);
        ASSERT_NE(device, nullptr);
        const std::shared_ptr<biwa::gpu::Program> program = MakeProgram();
        device->MakeAhead(*program);
        device->MakeAhead(*MakeProgram());  // the same shaders: once
        device->WaitForPipelinesAhead();
        const Device::Stats made = device->stats();
        if (made.stages_ahead == 0) {
            GTEST_SKIP() << "the device does not link pipelines";
        }
        EXPECT_EQ(made.stages_ahead, 2U);
        EXPECT_EQ(made.stages_left, 0U);
        EXPECT_GT(made.stages_ahead_ns, 0U);
        EXPECT_EQ(made.pipelines_at_draws, 0U);
        EXPECT_EQ(DrawStates(*device, program), whole);
        const Device::Stats drawn = device->stats();
        EXPECT_EQ(drawn.pipelines_at_draws, kDrawnStates);
        EXPECT_EQ(drawn.pipelines_linked, kDrawnStates);
        EXPECT_EQ(drawn.stages_ahead, 3U);  // the vertex stage again, where depth is clamped
    }
    {
        std::unique_ptr<Device> device = MakeDevice(dir.path(), 2);
        ASSERT_NE(device, nullptr);
        const std::shared_ptr<biwa::gpu::Program> program = MakeProgram();
        device->MakeAhead(*program);
        device->WaitForPipelinesAhead();
        EXPECT_EQ(DrawStates(*device, program), whole);
        const Device::Stats stats = device->stats();
        EXPECT_EQ(stats.pipelines_ahead, kDrawnStates);
        EXPECT_EQ(stats.pipelines_at_draws, 0U);
        EXPECT_EQ(stats.stages_ahead, 0U);
    }
}

// A draw does not wait for the workers to come to its program's stages: it makes those not begun.
// And a program never drawn with is not in the record, though its stages were compiled.
TEST(PipelineCacheTest, LinksAtOnceAndRecordsOnlyWhatIsDrawn) {
    const biwa::test::TempDir dir;
    std::vector<std::uint32_t> whole;
    {
        std::unique_ptr<Device> device = MakeDevice(std::nullopt, 1);  // nothing made ahead
        if (!device) {
            GTEST_SKIP() << "no Vulkan device";
        }
        whole = DrawStates(*device, MakeProgram());
        EXPECT_EQ(device->stats().pipelines_linked, 0U);
    }
    for (int i = 0; i < 4; ++i) {
        std::unique_ptr<Device> device = MakeDevice(std::nullopt, 1);
        ASSERT_NE(device, nullptr);
        const std::shared_ptr<biwa::gpu::Program> program = MakeProgram();
        device->MakeAhead(*program);
        EXPECT_EQ(DrawStates(*device, program), whole);
        device->WaitForPipelinesAhead();
        EXPECT_EQ(device->stats().stages_left, 0U);
    }
    {
        std::unique_ptr<Device> device = MakeDevice(dir.path(), 1);
        ASSERT_NE(device, nullptr);
        device->MakeAhead(*MakeProgram());
        device->WaitForPipelinesAhead();
    }
    const biwa::Result<std::vector<std::byte>> record = biwa::ReadFileBytes(dir.path() / "pipelines.bin");
    ASSERT_TRUE(record);
    EXPECT_LT(record->size(), 512U);  // its header alone: the shaders are more
    // Ended before the workers are done.
    std::unique_ptr<Device> device = MakeDevice(dir.path(), 1);
    ASSERT_NE(device, nullptr);
    device->MakeAhead(*MakeProgram());
}

}  // namespace
