// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Dispatches of translated compute programs, as a game's are: a synthetic Maxwell compute shader
// reaches a storage buffer through the address NVN's driver keeps in constant buffer 0, reads a
// word of it and writes it 4 bytes on; what it writes comes back to the pool. On the machine's
// Vulkan device (skipped without one).

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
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
using biwa::gpu::BindStorageBuffer;
using biwa::gpu::BindUniformBuffer;
using biwa::gpu::CommandList;
using biwa::gpu::Device;
using biwa::gpu::Dispatch;
using biwa::gpu::Pool;
using biwa::gpu::Program;
using biwa::gpu::Stage;
using namespace biwa::test::maxwell;  // NOLINT(google-build-using-namespace): the encoders

constexpr std::uint64_t kForever = ~std::uint64_t{0};
constexpr std::uint64_t kDriver = 0x0;             // constant buffer 0: the storage buffer's address at 0x310
constexpr std::uint64_t kStorage = 0x1000;         // the storage buffer
constexpr std::uint64_t kAddress = 0x7'0000'1000;  // its GPU address, as the game sees it

class ComputeTest : public ::testing::Test {
   protected:
    void SetUp() override {
        biwa::Result<std::unique_ptr<Device>> made = Device::Create();
        if (!made) {
            ASSERT_EQ(made.error().code(), Errc::kUnsupported) << made.error();
            GTEST_SKIP() << made.error();
        }
        device_ = std::move(*made);
        device_->ImportAhead(*pool_, memory_.block());
        const std::vector<std::byte> code =
            StageBytes(0, 0, {MovCbuf(0, 0, 0x310), MovCbuf(1, 0, 0x314), Ldg(2, 0, 0), Stg(2, 0, 4), kExit});
        const biwa::Result<biwa::shader::Translated> translated = biwa::shader::Translate(
            {.stage = biwa::shader::Stage::kCompute, .bytes = code, .code_offset = 0x80, .workgroup = {1, 1, 1}});
        ASSERT_TRUE(translated) << translated.error();
        ASSERT_EQ(translated->storage_buffers.size(), 1U);
        ASSERT_EQ(translated->constant_buffers.size(), 1U);
        program_ = std::make_shared<Program>(biwa::gpu::TranslatedStage{
            .spirv = translated->spirv,
            .uniforms = {{.index = 0, .binding = translated->constant_buffers[0].binding}},
            .storage = {{.index = 0, .binding = translated->storage_buffers[0].binding, .written = true}}});
        // The driver's entry: the address, then the size.
        std::memcpy(storage_.data() + kDriver + 0x310, &kAddress, 8);
        const std::uint32_t size = 0x10;
        std::memcpy(storage_.data() + kDriver + 0x318, &size, 4);
        const std::uint32_t word = 0x1234'5678;
        std::memcpy(storage_.data() + kStorage, &word, 4);
    }

    biwa::Result<std::uint64_t> Submit(std::vector<biwa::gpu::Command> commands) {
        const std::vector<std::shared_ptr<const CommandList>> lists = {
            std::make_shared<const CommandList>(CommandList{.commands = std::move(commands)})};
        return device_->Submit(lists);
    }
    std::uint32_t Word(std::uint64_t offset) const {
        std::uint32_t word = 0;
        std::memcpy(&word, storage_.data() + offset, sizeof word);
        return word;
    }

    std::unique_ptr<Device> device_;
    PageMemory memory_{0x2000};  // the device uses it as its own, where it can
    std::span<std::byte> storage_ = memory_.span();
    std::shared_ptr<Pool> pool_ = std::make_shared<Pool>(std::span(storage_));
    std::shared_ptr<Program> program_;
};

TEST_F(ComputeTest, DispatchesAProgramThatWritesAStorageBuffer) {
    const biwa::Result<std::uint64_t> number = Submit(
        {BindProgram{.program = program_},
         BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = 0x400},
         BindStorageBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kStorage, .size = 0x10},
         Dispatch{}});
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Word(kStorage + 4), 0x1234'5678U);
    EXPECT_EQ(Word(kStorage), 0x1234'5678U);
}

// A compute program's pipeline is made before its first dispatch.
TEST_F(ComputeTest, HasItsPipelineMadeAhead) {
    const auto dispatched = [&] {
        const biwa::Result<std::uint64_t> number = Submit(
            {BindProgram{.program = program_},
             BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = 0x400},
             BindStorageBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kStorage, .size = 0x10},
             Dispatch{}});
        ASSERT_TRUE(number) << number.error();
        ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
        EXPECT_EQ(Word(kStorage + 4), 0x1234'5678U);
    };
    device_->MakeAhead(*program_);
    device_->WaitForPipelinesAhead();
    EXPECT_EQ(device_->stats().stages_ahead, 1U);
    dispatched();
    EXPECT_EQ(device_->stats().pipelines_at_draws, 0U);
}

// What a dispatch reads that an update or a dispatch before it wrote comes after a barrier: one
// before the update, one before each dispatch, and at the end one for the submissions after and one
// for the host.
TEST_F(ComputeTest, WaitsForWhatWasWrittenBeforeEachDispatch) {
    const std::uint64_t before = device_->stats().barriers;
    const biwa::Result<std::uint64_t> number = Submit(
        {BindProgram{.program = program_},
         BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = 0x400},
         BindStorageBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kStorage, .size = 0x10},
         biwa::gpu::UpdateBuffer{.pool = pool_, .offset = kStorage, .data = std::vector<std::byte>(4, std::byte{0x5A})},
         Dispatch{}, Dispatch{}});
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Word(kStorage + 4), 0x5A5A'5A5AU);
    EXPECT_EQ(device_->stats().barriers - before, 5U);
}

// An indirect draw whose arguments the GPU wrote: a dispatch copies the count of indices, 3, over the
// 0 instances the game left there, and the corner triangle is drawn; without it nothing is. Its
// indices start at the second, and the base vertex takes 1 from each.
TEST_F(ComputeTest, DrawsWithArgumentsADispatchWrote) {
    constexpr std::uint64_t kIndices = 0x1100;
    constexpr std::uint64_t kColor = 0x1200;
    constexpr std::uint64_t kReadback = 0x1800;
    constexpr std::uint32_t kSize = 16;
    const auto target = std::make_shared<biwa::gpu::Texture>(biwa::gpu::TextureDesc{.width = kSize, .height = kSize});
    const std::array<std::uint32_t, 5> arguments = {3, 0, 1, 0xFFFF'FFFF, 0};
    std::memcpy(storage_.data() + kStorage, arguments.data(), sizeof arguments);
    const std::array<std::uint16_t, 4> indices = {9, 1, 2, 3};
    std::memcpy(storage_.data() + kIndices, indices.data(), sizeof indices);
    const std::array<float, 4> red = {1.0F, 0.0F, 0.0F, 1.0F};
    std::memcpy(storage_.data() + kColor, red.data(), sizeof red);
    const auto pixel = [&](bool dispatch) {
        std::vector<biwa::gpu::Command> commands = {
            BindProgram{.program = program_},
            BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = 0x400},
            BindStorageBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kStorage, .size = 0x20}};
        if (dispatch) {
            commands.emplace_back(Dispatch{});
        }
        const std::vector<biwa::gpu::Command> draw = {
            biwa::gpu::SetRenderTargets{.colors = {target}},
            biwa::gpu::ClearColor{.mask = 0xF},
            BindProgram{.program = std::make_shared<Program>(biwa::gpu::Shader::kCornerTriangle,
                                                             biwa::gpu::Shader::kUniformColor)},
            BindUniformBuffer{.stage = Stage::kFragment, .index = 0, .pool = pool_, .offset = kColor, .size = 16},
            biwa::gpu::SetViewport{.width = kSize, .height = kSize},
            biwa::gpu::SetScissor{.width = kSize, .height = kSize},
            biwa::gpu::DrawIndexedIndirect{.type = biwa::gpu::IndexType::kU16,
                                           .pool = pool_,
                                           .offset = kIndices,
                                           .arguments_pool = pool_,
                                           .arguments = kStorage},
            biwa::gpu::CopyTextureToBuffer{
                .texture = target, .width = kSize, .height = kSize, .pool = pool_, .offset = kReadback}};
        commands.insert(commands.end(), draw.begin(), draw.end());
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        EXPECT_TRUE(number) << number.error();
        EXPECT_EQ(device_->WaitFor(number.value_or(0), kForever).value_or(Device::Wait::kTimedOut),
                  Device::Wait::kDone);
        return Word(kReadback);
    };
    EXPECT_EQ(pixel(false), 0U);
    EXPECT_EQ(pixel(true), 0xFF00'00FFU);
    const biwa::Result<std::uint64_t> past =
        Submit({biwa::gpu::DrawIndexedIndirect{.pool = pool_, .arguments_pool = pool_, .arguments = 0x1FF0}});
    ASSERT_FALSE(past);
    EXPECT_EQ(past.error().message(),
              "an indirect draw of indices of 4 bytes at 0x0 of a pool of 0x2000, its arguments at 0x1ff0 of a pool "
              "of 0x2000");
}

// A dispatch of many workgroups works on copies of its buffers in the device's memory: what it
// writes is in the pool at the end, the draws after it read it (as a colour: the first word of the
// buffer, red, copied over the second), and an update of the buffer is seen by the draws and the
// dispatches after that.
TEST_F(ComputeTest, WorksOnCopiesOfBuffersInALargeDispatch) {
    constexpr std::uint64_t kReadback = 0x1C00;
    constexpr std::uint32_t kSize = 8;
    constexpr std::uint64_t kUniforms = 0x400;
    constexpr std::uint64_t kStored = 0x800;
    const auto target = std::make_shared<biwa::gpu::Texture>(biwa::gpu::TextureDesc{.width = kSize, .height = kSize});
    const std::array<float, 4> red = {1.0F, 0.0F, 0.0F, 1.0F};
    std::memcpy(storage_.data() + kStorage, red.data(), sizeof red);
    const std::array<float, 1> dimmer = {0.5F};
    const auto half = std::as_bytes(std::span(dimmer));
    std::vector<biwa::gpu::Command> commands = {
        BindProgram{.program = program_},
        BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = kUniforms},
        BindStorageBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kStorage, .size = kStored},
        biwa::gpu::SetRenderTargets{.colors = {target}},
        BindProgram{
            .program = std::make_shared<Program>(biwa::gpu::Shader::kCornerTriangle, biwa::gpu::Shader::kUniformColor)},
        BindUniformBuffer{.stage = Stage::kFragment, .index = 0, .pool = pool_, .offset = kStorage, .size = 16},
        biwa::gpu::SetViewport{.width = kSize, .height = kSize},
        biwa::gpu::SetScissor{.width = kSize, .height = kSize}};
    const auto draw = [&](std::uint64_t readback) {
        commands.emplace_back(biwa::gpu::Draw{.first = 0, .count = 3});
        commands.emplace_back(biwa::gpu::CopyTextureToBuffer{
            .texture = target, .width = 1, .height = 1, .pool = pool_, .offset = readback});
    };
    commands.emplace_back(Dispatch{.x = 8, .y = 8});
    draw(kReadback);
    commands.emplace_back(
        biwa::gpu::UpdateBuffer{.pool = pool_, .offset = kStorage, .data = {half.begin(), half.end()}});
    draw(kReadback + 4);
    commands.emplace_back(Dispatch{.x = 64});
    draw(kReadback + 8);
    ASSERT_TRUE(device_->TimePasses());
    const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Word(kReadback), 0xFF00'FFFFU);      // red and green: 1, 1
    EXPECT_EQ(Word(kReadback + 4), 0xFF00'FF80U);  // 0.5, 1
    EXPECT_EQ(Word(kReadback + 8), 0xFF00'8080U);  // 0.5, 0.5
    EXPECT_EQ(Word(kStorage + 4), std::bit_cast<std::uint32_t>(0.5F));
    std::uint64_t copied = 0;
    for (const Device::Pass& pass : device_->TakePasses()) {
        copied += pass.copied;
    }
    // The uniform buffer once, the storage buffer there and back for each dispatch.
    EXPECT_EQ(copied, kUniforms + (4 * kStored));
}

// So do a buffer of a few bytes that it writes (a counter) and its constants in a pool that only
// updates write; a read of a few bytes does not.
TEST_F(ComputeTest, WorksOnCopiesOfCountersAndConstants) {
    const auto constants = std::make_shared<Pool>(0x1000, true);
    const std::span<const std::byte> driver = std::span(storage_).subspan(kDriver, 0x400);
    ASSERT_TRUE(device_->TimePasses());
    const biwa::Result<std::uint64_t> number = Submit(
        {BindProgram{.program = program_},
         biwa::gpu::UpdateBuffer{.pool = constants, .offset = 0, .data = {driver.begin(), driver.end()}},
         BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = constants, .offset = 0, .size = 0x400},
         BindStorageBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kStorage, .size = 0x10},
         Dispatch{.x = 64},
         BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = 0x3F0},
         Dispatch{.x = 64}});
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Word(kStorage + 4), 0x1234'5678U);
    Device::Pass total;
    for (const Device::Pass& pass : device_->TakePasses()) {
        total.copied += pass.copied;
        total.workgroups += pass.workgroups;
        total.left += pass.left;
    }
    EXPECT_EQ(total.copied, 0x400U + (4 * 0x10U));
    EXPECT_EQ(total.workgroups, 128U);
    EXPECT_EQ(total.left, 0U);
}

// The storage buffer in a pool of its own, which only the binding names: its bytes reach the GPU.
TEST_F(ComputeTest, UploadsAStorageBufferInAPoolOfItsOwn) {
    std::vector<std::byte> own(0x100);
    const std::uint32_t word = 0xCAFE'F00D;
    std::memcpy(own.data(), &word, 4);
    const auto pool = std::make_shared<Pool>(std::span(own));
    const biwa::Result<std::uint64_t> number = Submit(
        {BindProgram{.program = program_},
         BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = 0x400},
         BindStorageBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool, .offset = 0, .size = 0x10}, Dispatch{}});
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    std::uint32_t written = 0;
    std::memcpy(&written, own.data() + 4, 4);
    EXPECT_EQ(written, 0xCAFE'F00DU);
}

// An indirect branch through a jump table in the compiler's constants (constant buffer 1), as NVN's
// compiler writes a switch: the recompiler reads the table while translating, and the shader takes
// the branch its uniform buffer (constant buffer 3) selects, storing 10 or 20.
TEST_F(ComputeTest, BranchesThroughAJumpTableInItsConstants) {
    constexpr std::uint64_t kTable = 0x1800;   // the compiler's constants: the jump table
    constexpr std::uint64_t kSelect = 0x1900;  // the uniform buffer: which entry
    const std::vector<std::uint64_t> code = {MovCbuf(4, 0, 0x310),
                                             MovCbuf(5, 0, 0x314),
                                             MovCbuf(0, 3, 0),
                                             Imnmx(0, 0, 1),
                                             Shl(0, 0, 2),
                                             Ldc(1, 0, 1, 0),
                                             Brx(1),
                                             Mov32i(2, 10),
                                             Stg(2, 4, 0),
                                             kExit,
                                             Mov32i(2, 20),
                                             Stg(2, 4, 0),
                                             kExit};
    const std::array<std::uint32_t, 2> table = {InstructionAt(7) - InstructionAt(6) - 8,
                                                InstructionAt(10) - InstructionAt(6) - 8};
    std::memcpy(storage_.data() + kTable, table.data(), sizeof table);
    const std::vector<std::byte> bytes = StageBytes(0, 0, code);
    const std::span<const std::byte> constants = std::span(storage_).subspan(kTable, sizeof table);
    const biwa::Result<biwa::shader::Translated> translated = biwa::shader::Translate(
        {.stage = biwa::shader::Stage::kCompute, .bytes = bytes, .code_offset = 0x80, .constants = constants});
    ASSERT_TRUE(translated) << translated.error();
    ASSERT_EQ(translated->constant_buffers.size(), 3U);  // 0, 1 and 3
    ASSERT_EQ(translated->storage_buffers.size(), 1U);
    const auto program = std::make_shared<Program>(biwa::gpu::TranslatedStage{
        .spirv = translated->spirv,
        .uniforms = {{.index = 0, .binding = translated->constant_buffers[0].binding},
                     {.index = 1, .binding = translated->constant_buffers[2].binding}},
        .storage = {{.index = 0, .binding = translated->storage_buffers[0].binding, .written = true}},
        .constants = {{.binding = translated->constant_buffers[1].binding,
                       .pool = pool_,
                       .offset = kTable,
                       .size = sizeof table}}});
    for (const std::uint32_t select : {0U, 1U}) {
        std::memcpy(storage_.data() + kSelect, &select, sizeof select);
        const biwa::Result<std::uint64_t> number = Submit(
            {BindProgram{.program = program},
             BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = 0x400},
             BindUniformBuffer{.stage = Stage::kCompute, .index = 1, .pool = pool_, .offset = kSelect, .size = 0x10},
             BindStorageBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kStorage, .size = 0x10},
             Dispatch{}});
        ASSERT_TRUE(number) << number.error();
        ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
        EXPECT_EQ(Word(kStorage), select == 0 ? 10U : 20U);
    }
    // Without the constants the table is in, the program does not translate.
    const biwa::Result<biwa::shader::Translated> without =
        biwa::shader::Translate({.stage = biwa::shader::Stage::kCompute, .bytes = bytes, .code_offset = 0x80});
    ASSERT_FALSE(without);
    EXPECT_NE(without.error().message().find("the compiler's constants at 0x0, past their 0x0 bytes"),
              std::string::npos)
        << without.error().message();
}

// A uniform buffer past the stage's constant buffers, read as global memory through its address at
// 0x210 + 16n of constant buffer 0 (uniform buffer 11 here): bound as a uniform buffer, read as a
// storage buffer.
TEST_F(ComputeTest, ReadsAUniformBufferAsGlobalMemory) {
    constexpr std::uint64_t kUniform = 0x1A00;
    constexpr std::uint64_t kUniformAddress = 0x7'0000'1A00;
    const std::vector<std::byte> code = StageBytes(0, 0,
                                                   {MovCbuf(0, 0, 0x2C0), MovCbuf(1, 0, 0x2C4), Ldg(2, 0, 8),
                                                    MovCbuf(0, 0, 0x310), MovCbuf(1, 0, 0x314), Stg(2, 0, 0), kExit});
    const biwa::Result<biwa::shader::Translated> translated =
        biwa::shader::Translate({.stage = biwa::shader::Stage::kCompute, .bytes = code, .code_offset = 0x80});
    ASSERT_TRUE(translated) << translated.error();
    ASSERT_EQ(translated->storage_buffers.size(), 2U);
    ASSERT_TRUE(translated->storage_buffers[0].uniform);
    const auto program = std::make_shared<Program>(biwa::gpu::TranslatedStage{
        .spirv = translated->spirv,
        .uniforms = {{.index = 0, .binding = translated->constant_buffers[0].binding}},
        .storage = {{.index = 11, .binding = translated->storage_buffers[0].binding, .uniform = true},
                    {.index = 0, .binding = translated->storage_buffers[1].binding, .written = true}}});
    // None bound (no entry of the driver's either): zeros.
    const std::uint32_t before = 0xFFFF'FFFF;
    std::memcpy(storage_.data() + kStorage, &before, 4);
    const biwa::Result<std::uint64_t> unbound = Submit(
        {BindProgram{.program = program},
         BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = 0x400},
         BindStorageBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kStorage, .size = 0x10},
         Dispatch{}});
    ASSERT_TRUE(unbound) << unbound.error();
    ASSERT_EQ(device_->WaitFor(*unbound, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Word(kStorage), 0U);

    std::memcpy(storage_.data() + kDriver + 0x2C0, &kUniformAddress, 8);  // as the driver's entry
    const std::uint32_t size = 0x100;
    std::memcpy(storage_.data() + kDriver + 0x2C8, &size, 4);
    const std::uint32_t word = 0x0BAD'CAFE;
    std::memcpy(storage_.data() + kUniform + 8, &word, 4);
    const biwa::Result<std::uint64_t> number = Submit(
        {BindProgram{.program = program},
         BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = 0x400},
         BindUniformBuffer{.stage = Stage::kCompute, .index = 11, .pool = pool_, .offset = kUniform, .size = size},
         BindStorageBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kStorage, .size = 0x10},
         Dispatch{}});
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Word(kStorage), 0x0BAD'CAFEU);
    EXPECT_EQ(Word(kUniform + 8), 0x0BAD'CAFEU);  // read, not written back
}

// Bytes and halves of words stored leave the rest of their words, and a byte is loaded alone.
TEST_F(ComputeTest, StoresPartsOfWords) {
    const std::vector<std::byte> code =
        StageBytes(0, 0,
                   {MovCbuf(0, 0, 0x310), MovCbuf(1, 0, 0x314), Mov32i(2, 0xAB), OfSize(Stg(2, 0, 1), kUnsignedByte),
                    Mov32i(2, 0xCDEF), OfSize(Stg(2, 0, 6), kUnsignedShort), OfSize(Ldg(2, 0, 3), kUnsignedByte),
                    OfSize(Stg(2, 0, 8), kUnsignedByte), kExit});
    const biwa::Result<biwa::shader::Translated> translated =
        biwa::shader::Translate({.stage = biwa::shader::Stage::kCompute, .bytes = code, .code_offset = 0x80});
    ASSERT_TRUE(translated) << translated.error();
    const auto program = std::make_shared<Program>(biwa::gpu::TranslatedStage{
        .spirv = translated->spirv,
        .uniforms = {{.index = 0, .binding = translated->constant_buffers[0].binding}},
        .storage = {{.index = 0, .binding = translated->storage_buffers[0].binding, .written = true}}});
    std::memcpy(storage_.data() + kDriver + 0x310, &kAddress, 8);
    const std::uint32_t size = 0x10;
    std::memcpy(storage_.data() + kDriver + 0x318, &size, 4);
    const std::array<std::uint32_t, 3> words = {0x1122'3344, 0x5566'7788, 0};
    std::memcpy(storage_.data() + kStorage, words.data(), sizeof words);
    const biwa::Result<std::uint64_t> number = Submit(
        {BindProgram{.program = program},
         BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = 0x400},
         BindStorageBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kStorage, .size = size},
         Dispatch{}});
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Word(kStorage), 0x1122'AB44U);
    EXPECT_EQ(Word(kStorage + 4), 0xCDEF'7788U);
    EXPECT_EQ(Word(kStorage + 8), 0x11U);
}

// A storage buffer the program reads where none is bound reads zeros (as the console's driver leaves
// its entry with no address): storage buffer 0, unbound, copied into storage buffer 1.
TEST_F(ComputeTest, ReadsZerosWhereNoStorageBufferIsBound) {
    const std::vector<std::byte> code = StageBytes(0, 0,
                                                   {MovCbuf(0, 0, 0x310), MovCbuf(1, 0, 0x314), Ldg(2, 0, 0),
                                                    MovCbuf(0, 0, 0x320), MovCbuf(1, 0, 0x324), Stg(2, 0, 0), kExit});
    const biwa::Result<biwa::shader::Translated> translated =
        biwa::shader::Translate({.stage = biwa::shader::Stage::kCompute, .bytes = code, .code_offset = 0x80});
    ASSERT_TRUE(translated) << translated.error();
    ASSERT_EQ(translated->storage_buffers.size(), 2U);
    const auto program = std::make_shared<Program>(biwa::gpu::TranslatedStage{
        .spirv = translated->spirv,
        .uniforms = {{.index = 0, .binding = translated->constant_buffers[0].binding}},
        .storage = {{.index = 0, .binding = translated->storage_buffers[0].binding},
                    {.index = 1, .binding = translated->storage_buffers[1].binding, .written = true}}});
    std::memset(storage_.data() + kDriver + 0x310, 0, 0x10);  // no entry for storage buffer 0
    std::memcpy(storage_.data() + kDriver + 0x320, &kAddress, 8);
    const std::uint32_t size = 0x10;
    std::memcpy(storage_.data() + kDriver + 0x328, &size, 4);
    const std::uint32_t word = 0xFFFF'FFFF;
    std::memcpy(storage_.data() + kStorage, &word, 4);
    const biwa::Result<std::uint64_t> number = Submit(
        {BindProgram{.program = program},
         BindUniformBuffer{.stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = 0x400},
         BindStorageBuffer{.stage = Stage::kCompute, .index = 1, .pool = pool_, .offset = kStorage, .size = 0x10},
         Dispatch{}});
    ASSERT_TRUE(number) << number.error();
    ASSERT_EQ(device_->WaitFor(*number, kForever).value_or(Device::Wait::kTimedOut), Device::Wait::kDone);
    EXPECT_EQ(Word(kStorage), 0U);
}

TEST_F(ComputeTest, RefusesDispatchesWithoutWhatTheProgramReads) {
    const auto refused = [&](std::vector<biwa::gpu::Command> commands) {
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        return number ? std::string("submitted") : number.error().message();
    };
    EXPECT_EQ(refused({Dispatch{}}), "a dispatch with no compute program bound");
    EXPECT_EQ(refused({BindStorageBuffer{.stage = Stage::kCompute, .index = 16, .pool = pool_, .size = 0x10}}),
              "storage buffer 16: 0x10 bytes at 0x0 of a pool of 0x2000");
}

}  // namespace
