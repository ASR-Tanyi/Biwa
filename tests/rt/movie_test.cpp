// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The SDK movie decoder's takeover (docs/notes/sdk-movie.md): each decoder ends at once.

#include "biwa/rt/movie.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/rt/dispatch.h"
#include "biwa/rt/report.h"
#include "guest_memory.h"

namespace {

constexpr std::uint64_t kSignalEvent = 0x3000;  // where nn::os::SignalEvent is, for the symbol
constexpr std::uint64_t kDecoder = 0x5000;      // a DecoderImpl's guest address (only its key)
constexpr std::uint64_t kRet = 0x7FFF'FFF0;
constexpr std::uint32_t kTryAgain = 0x100E;
constexpr std::uint32_t kBadParameter = 0x100B;

std::vector<std::uint64_t> g_signalled;  // the events SignalEvent was called with
void SignalEvent(BiwaCpu* BIWA_RESTRICT c, uint64_t /*ret*/) { g_signalled.push_back(c->x[0]); }

class MovieTest : public testing::Test {
   protected:
    void SetUp() override {
        g_signalled.clear();
        biwa::rt::SetCode({.functions = functions_, .hooks = {}, .strict_fp = false});
        biwa::rt::SetReportGame({}, {}, symbols_);
    }
    void TearDown() override {
        biwa::rt::movie::Forget();
        biwa::rt::SetCode({});
        biwa::rt::SetReportGame({}, {}, {});
    }

    // Calls `takeover` as the guest's call of the DecoderImpl function would: this, then `arguments`.
    std::uint64_t Call(BiwaLifted* takeover, std::initializer_list<std::uint64_t> arguments = {}) {
        BiwaCpu c{};
        c.x[0] = kDecoder;
        std::ranges::copy(arguments, std::begin(c.x) + 1);
        c.x[30] = kRet;
        c.sp = 0x8000;
        takeover(&c, kRet);
        EXPECT_EQ(c.sp, 0x8000U);
        return c.x[0];
    }
    std::uint64_t At(std::uint64_t offset) const { return memory_.base() + offset; }
    template <class T>
    T Load(std::uint64_t offset) const {
        T value{};
        std::memcpy(&value, sem_host(At(offset)), sizeof value);
        return value;
    }

    biwa::test::GuestMemory memory_;
    const std::array<BiwaLiftedFunction, 1> functions_ = {{{kSignalEvent, SignalEvent}}};
    const std::array<BiwaSymbol, 1> symbols_ = {{{kSignalEvent, 4, "_ZN2nn2os11SignalEventEPNS0_9EventTypeE"}}};
};

// Started, a decoder signals the game's output event, and its one output buffer is the end of its
// stream; it never takes input.
TEST_F(MovieTest, EndsEachStreamAtOnce) {
    Call(biwa_movie_decoder_create, {1, 3, 2, 0});
    const std::uint64_t events = At(0x100);  // input, output, format changed, error
    const std::array<std::uint64_t, 4> pointers = {0xE0, 0xE8, 0xF0, 0xF8};
    std::memcpy(sem_host(events), pointers.data(), sizeof pointers);
    EXPECT_EQ(Call(biwa_movie_decoder_register_client_events, {events}), 0U);
    EXPECT_EQ(Call(biwa_movie_decoder_ok), 0U);  // Configure

    // Before Start: no output.
    const auto acquire = [&] { return Call(biwa_movie_decoder_acquire_output, {At(0), At(8), At(0x10), At(0x18)}); };
    EXPECT_EQ(acquire(), kTryAgain);
    EXPECT_EQ(Load<std::int32_t>(0), -1);
    EXPECT_TRUE(g_signalled.empty());

    EXPECT_EQ(Call(biwa_movie_decoder_start), 0U);
    EXPECT_EQ(g_signalled, std::vector<std::uint64_t>{0xE8});
    EXPECT_EQ(acquire(), 0U);
    EXPECT_EQ(Load<std::int32_t>(0), 0);                                          // buffer 0
    EXPECT_EQ(Load<std::int64_t>(8), 0);                                          // at time 0
    EXPECT_EQ(Load<std::uint32_t>(0x10), 4U);                                     // the end of the stream
    EXPECT_EQ(Load<std::int32_t>(0x18), 0);                                       // nothing after it
    EXPECT_EQ(acquire(), kTryAgain);                                              // once
    EXPECT_EQ(Call(biwa_movie_decoder_ok, {0}), 0U);                              // ReleaseOutputBufferIndex
    EXPECT_EQ(Call(biwa_movie_decoder_no_buffer, {0, At(0x40)}), kBadParameter);  // GetOutputBuffer

    EXPECT_EQ(Call(biwa_movie_decoder_acquire_input, {At(0x20), At(0x24)}), kTryAgain);
    EXPECT_EQ(Load<std::int32_t>(0x20), -1);
    EXPECT_EQ(Call(biwa_movie_decoder_acquire_input, {0, At(0x24)}), kBadParameter);

    // Stopped after a start: the end is not given.
    EXPECT_EQ(Call(biwa_movie_decoder_start), 0U);
    EXPECT_EQ(Call(biwa_movie_decoder_stop), 0U);
    EXPECT_EQ(acquire(), kTryAgain);

    Call(biwa_movie_decoder_destroy);
    EXPECT_EQ(Call(biwa_movie_decoder_start), kBadParameter);  // no such decoder now
    EXPECT_EQ(g_signalled.size(), 2U);
}

// A decoder whose events are not registered starts all the same, signalling nothing.
TEST_F(MovieTest, StartsWithoutEvents) {
    Call(biwa_movie_decoder_create, {4, 1, 1, 0});
    EXPECT_EQ(Call(biwa_movie_decoder_start), 0U);
    EXPECT_TRUE(g_signalled.empty());
    EXPECT_EQ(Call(biwa_movie_decoder_output_buffer_size, {At(0x30), At(0x34)}), 0U);
    EXPECT_EQ(Load<std::int32_t>(0x30), 0);
}

}  // namespace
