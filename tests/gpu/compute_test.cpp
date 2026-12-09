// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Dispatches of translated compute programs, as a game's are: a synthetic Maxwell compute shader
// reaches a storage buffer through the address NVN's driver keeps in constant buffer 0, reads a
// word of it and writes it 4 bytes on; what it writes comes back to the pool. On the machine's
// Vulkan device (skipped without one).

#include <gtest/gtest.h>

#include <array>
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
    std::vector<std::byte> storage_ = std::vector<std::byte>(0x2000);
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

TEST_F(ComputeTest, RefusesDispatchesWithoutWhatTheProgramReads) {
    const auto refused = [&](std::vector<biwa::gpu::Command> commands) {
        const biwa::Result<std::uint64_t> number = Submit(std::move(commands));
        return number ? std::string("submitted") : number.error().message();
    };
    EXPECT_EQ(refused({Dispatch{}}), "a dispatch with no compute program bound");
    EXPECT_EQ(refused({BindProgram{.program = program_},
                       BindUniformBuffer{
                           .stage = Stage::kCompute, .index = 0, .pool = pool_, .offset = kDriver, .size = 0x400},
                       Dispatch{}}),
              "no storage buffer at index 0 of stage 2");
    EXPECT_EQ(refused({BindStorageBuffer{.stage = Stage::kCompute, .index = 16, .pool = pool_, .size = 0x10}}),
              "storage buffer 16: 0x10 bytes at 0x0 of a pool of 0x2000");
}

}  // namespace
