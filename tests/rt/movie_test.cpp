// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The SDK movie decoder's takeover (docs/notes/sdk-movie.md): a VP9 decoder into the game's textures
// decodes; any other decoder ends each stream at once.

#include "biwa/rt/movie.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/rt/dispatch.h"
#include "biwa/rt/report.h"
#include "guest_memory.h"
#include "vp9_frames.h"

namespace {

constexpr std::uint64_t kSignalEvent = 0x3000;  // where nn::os::SignalEvent is, for the symbol
constexpr std::uint64_t kSetInt32 = 0x3100;     // where movie::MediaData::SetInt32 is
constexpr std::uint64_t kDecoder = 0x5000;      // a DecoderImpl's guest address (only its key)
constexpr std::uint64_t kRet = 0x7FFF'FFF0;
constexpr std::uint32_t kTryAgain = 0x100E;
constexpr std::uint32_t kBadParameter = 0x100B;
constexpr std::uint32_t kEndOfStream = 4;
constexpr std::uint64_t kInputSize = 4ULL << 20;

std::vector<std::uint64_t> g_signalled;  // the events SignalEvent was called with
void SignalEvent(BiwaCpu* BIWA_RESTRICT c, uint64_t /*ret*/) { g_signalled.push_back(c->x[0]); }

// What SetInt32 was called with, by MediaData and key.
std::map<std::pair<std::uint64_t, std::string>, std::int32_t> g_ints;
void SetInt32(BiwaCpu* BIWA_RESTRICT c, uint64_t /*ret*/) {
    g_ints[{c->x[0], static_cast<const char*>(sem_host(c->x[1]))}] = static_cast<std::int32_t>(c->x[2]);
}

class MovieTest : public testing::Test {
   protected:
    void SetUp() override {
        g_signalled.clear();
        g_ints.clear();
        biwa::rt::SetCode({.functions = functions_, .hooks = {}, .strict_fp = false});
        biwa::rt::SetReportGame({}, {}, symbols_);
        biwa::rt::movie::SetHost(
            {.map_data = [this](std::uint64_t size) -> biwa::Result<std::uint64_t> {
                 const std::uint64_t address = At(mapped_);
                 mapped_ += (size + 0xFFF) & ~std::uint64_t{0xFFF};
                 EXPECT_LE(mapped_, kMemory);
                 return address;
             },
             .show = [this](std::uint64_t texture, const biwa::rt::video::Frame& frame) -> biwa::Result<std::uint32_t> {
                 shown_.emplace_back(texture, frame);
                 return std::uint32_t{128};  // a texture's pitch
             }});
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
    [[nodiscard]] std::uint64_t At(std::uint64_t offset) const { return memory_.base() + offset; }
    template <class T>
    T Load(std::uint64_t offset) const {
        T value{};
        std::memcpy(&value, sem_host(At(offset)), sizeof value);
        return value;
    }
    // A decoder of `type`, `format` and `mode` with its events at 0x100 (input, output, format
    // changed, error: 0xE0, 0xE8, 0xF0, 0xF8).
    void Create(std::uint64_t type, std::uint64_t format, std::uint64_t mode) {
        Call(biwa_movie_decoder_create, {type, format, mode, 0});
        const std::array<std::uint64_t, 4> pointers = {0xE0, 0xE8, 0xF0, 0xF8};
        std::memcpy(sem_host(At(0x100)), pointers.data(), sizeof pointers);
        EXPECT_EQ(Call(biwa_movie_decoder_register_client_events, {At(0x100)}), 0U);
        EXPECT_EQ(Call(biwa_movie_decoder_ok), 0U);  // Configure
    }
    // AcquireOutputBufferIndex into 0..0x1C: the status.
    std::uint64_t AcquireOutput() {
        return Call(biwa_movie_decoder_acquire_output, {At(0), At(8), At(0x10), At(0x18)});
    }
    // AcquireInputBufferIndex: the index, or -1.
    std::int32_t AcquireInput() {
        const std::uint64_t status = Call(biwa_movie_decoder_acquire_input, {At(0x20), At(0x24)});
        EXPECT_EQ(status == 0, Load<std::int32_t>(0x20) >= 0);
        return Load<std::int32_t>(0x20);
    }
    // Fills input buffer `index` with VP9 frame `f` (the game's movie::Buffer at 0x40) and sends it.
    void Send(std::int32_t index, std::size_t f, std::int64_t time) {
        ASSERT_EQ(Call(biwa_movie_decoder_get_input_buffer, {static_cast<std::uint64_t>(index), At(0x40)}), 0U);
        EXPECT_EQ(Load<std::int32_t>(0x40), 0);            // offset
        EXPECT_EQ(Load<std::int32_t>(0x44), 0);            // size
        EXPECT_EQ(Load<std::uint64_t>(0x58), kInputSize);  // capacity
        const auto data = Load<std::uint64_t>(0x68);
        const std::vector<std::byte> frame = biwa::test::Vp9Frame(f);
        std::memcpy(sem_host(data + 8), frame.data(), frame.size());
        EXPECT_EQ(Call(biwa_movie_decoder_send_input,
                       {static_cast<std::uint64_t>(index), 8, frame.size(), static_cast<std::uint64_t>(time), 0}),
                  0U);
    }

    static constexpr std::size_t kMemory = 20U << 20;
    biwa::test::GuestMemory memory_{kMemory};
    std::uint64_t mapped_ = 0x10000;  // the host's guest memory from here on
    std::vector<std::pair<std::uint64_t, biwa::rt::video::Frame>> shown_;
    const std::array<BiwaLiftedFunction, 2> functions_ = {{{kSignalEvent, SignalEvent}, {kSetInt32, SetInt32}}};
    const std::array<BiwaSymbol, 2> symbols_ = {{{kSignalEvent, 4, "_ZN2nn2os11SignalEventEPNS0_9EventTypeE"},
                                                 {kSetInt32, 4, "_ZN5movie9MediaData8SetInt32EPKci"}}};
};

// A VP9 decoder into textures takes the game's compressed frames in its input buffers, and shows
// each frame in the texture the game's output buffer names; the end of the stream comes after.
TEST_F(MovieTest, DecodesVp9IntoTheGamesTextures) {
    Create(3, 3, 2);
    EXPECT_EQ(AcquireInput(), -1);  // not started
    EXPECT_EQ(Call(biwa_movie_decoder_start), 0U);
    EXPECT_EQ(g_signalled, std::vector<std::uint64_t>{0xE0});  // input
    for (std::size_t f = 0; f < 3; ++f) {
        g_signalled.clear();
        const std::int32_t input = AcquireInput();
        ASSERT_GE(input, 0);
        Send(input, f, static_cast<std::int64_t>(1000 * f));
        EXPECT_EQ(g_signalled, (std::vector<std::uint64_t>{0xE8, 0xE0}));  // output, then input again

        ASSERT_EQ(AcquireOutput(), 0U);
        const auto output = static_cast<std::uint64_t>(Load<std::int32_t>(0));
        EXPECT_EQ(Load<std::int64_t>(8), static_cast<std::int64_t>(1000 * f));
        EXPECT_EQ(Load<std::uint32_t>(0x10), 0U);
        EXPECT_EQ(AcquireOutput(), kTryAgain);  // nothing more

        // The game's buffer holds its texture's address.
        const std::uint64_t buffer = At(0x80);
        std::memcpy(sem_host(buffer + 0x28), &kRet, sizeof kRet);
        EXPECT_EQ(Call(biwa_movie_decoder_get_output_buffer, {output, buffer}), 0U);
        ASSERT_EQ(shown_.size(), f + 1);
        EXPECT_EQ(shown_.back().first, kRet);
        EXPECT_EQ(shown_.back().second.width, 64U);
        EXPECT_EQ(static_cast<unsigned>(shown_.back().second.nv12[0]), 60 + (20 * f));

        EXPECT_EQ(Call(biwa_movie_decoder_get_output_buffer_format, {output, At(0xC0)}), 0U);
        EXPECT_EQ((g_ints[{At(0xC0), "width"}]), 64);
        EXPECT_EQ((g_ints[{At(0xC0), "height"}]), 48);
        EXPECT_EQ((g_ints[{At(0xC0), "nv12-y-stride"}]), 128);  // the texture's
        EXPECT_EQ((g_ints[{At(0xC0), "nv12-uv-offset"}]), 128 * 48);
        EXPECT_EQ(Call(biwa_movie_decoder_release_output, {output}), 0U);
        EXPECT_EQ(Call(biwa_movie_decoder_release_output, {output}), kBadParameter);  // once
    }
    EXPECT_EQ(Call(biwa_movie_decoder_get_output_format, {At(0xD0)}), 0U);
    EXPECT_EQ((g_ints[{At(0xD0), "width"}]), 64);

    // The end of the stream: an empty buffer with the flag.
    const std::int32_t input = AcquireInput();
    ASSERT_GE(input, 0);
    ASSERT_EQ(Call(biwa_movie_decoder_get_input_buffer, {static_cast<std::uint64_t>(input), At(0x40)}), 0U);
    EXPECT_EQ(Call(biwa_movie_decoder_send_input, {static_cast<std::uint64_t>(input), 0, 0, 3000, kEndOfStream}), 0U);
    ASSERT_EQ(AcquireOutput(), 0U);
    EXPECT_EQ(Load<std::uint32_t>(0x10), kEndOfStream);
    EXPECT_EQ(Call(biwa_movie_decoder_get_output_buffer, {static_cast<std::uint64_t>(Load<std::int32_t>(0)), At(0x80)}),
              kBadParameter);       // nothing to show
    EXPECT_EQ(AcquireInput(), -1);  // nothing more is wanted
    Call(biwa_movie_decoder_destroy);
}

// At most four frames wait to be taken: until the game releases one, no input buffer is given; the
// release then signals that input is wanted. A flush starts again from a key frame.
TEST_F(MovieTest, WaitsForTheGameToTakeItsFrames) {
    Create(3, 3, 2);
    EXPECT_EQ(Call(biwa_movie_decoder_start), 0U);
    Send(AcquireInput(), 0, 0);
    for (int i = 1; i < 4; ++i) {
        Send(AcquireInput(), static_cast<std::size_t>(i % 3), i);
    }
    // Frame 3 is frame 0 again, a key frame: four frames wait.
    EXPECT_EQ(AcquireInput(), -1);
    g_signalled.clear();
    ASSERT_EQ(AcquireOutput(), 0U);
    EXPECT_EQ(Call(biwa_movie_decoder_release_output, {static_cast<std::uint64_t>(Load<std::int32_t>(0))}), 0U);
    EXPECT_EQ(g_signalled, std::vector<std::uint64_t>{0xE0});
    EXPECT_GE(AcquireInput(), 0);

    g_signalled.clear();
    EXPECT_EQ(Call(biwa_movie_decoder_flush), 0U);
    EXPECT_EQ(g_signalled, std::vector<std::uint64_t>{0xE0});
    EXPECT_EQ(AcquireOutput(), kTryAgain);  // what waited is gone
    Send(AcquireInput(), 0, 50);
    ASSERT_EQ(AcquireOutput(), 0U);
    EXPECT_EQ(Load<std::int64_t>(8), 50);
}

// A game's player: when the input event is signalled it takes every input buffer there is (the one it
// asks for and as many more as the decoder says remain), sends them, and asks again only when the
// event is signalled again; its renderer shows one frame at a time. The movie must play to its end.
TEST_F(MovieTest, PlaysOnForAPlayerThatTakesEveryInputBuffer) {
    Create(3, 3, 2);
    constexpr int kFrames = 30;
    int sent = 0;
    int shown = 0;
    g_signalled.clear();
    EXPECT_EQ(Call(biwa_movie_decoder_start), 0U);
    while (shown < kFrames) {
        const std::vector<std::uint64_t> signals = std::exchange(g_signalled, {});
        if (std::ranges::contains(signals, 0xE0U)) {
            std::vector<std::int32_t> given;
            if (Call(biwa_movie_decoder_acquire_input, {At(0x20), At(0x24)}) == 0) {
                given.push_back(Load<std::int32_t>(0x20));
                for (std::int32_t more = Load<std::int32_t>(0x24); more > 0; --more) {
                    if (const std::int32_t input = AcquireInput(); input >= 0) {
                        given.push_back(input);
                    }
                }
            }
            for (const std::int32_t input : given) {
                Send(input, static_cast<std::size_t>(sent % 3), sent);  // every third a key frame
                ++sent;
            }
        }
        ASSERT_EQ(AcquireOutput(), 0U) << "stalled after " << shown << " frames of " << sent << " sent";
        EXPECT_EQ(Load<std::int64_t>(8), shown);
        EXPECT_EQ(Call(biwa_movie_decoder_release_output, {static_cast<std::uint64_t>(Load<std::int32_t>(0))}), 0U);
        ++shown;
    }
}

// The game's threads at once: one feeds the decoder, the other takes and shows its frames and
// flushes it now and then, as a seek does. Each frame comes out whole and in order after a flush.
TEST_F(MovieTest, ServesTheGamesThreadsAtOnce) {
    Call(biwa_movie_decoder_create, {3, 3, 2, 0});  // without events: the threads poll
    EXPECT_EQ(Call(biwa_movie_decoder_start), 0U);
    std::atomic<bool> done{false};
    std::thread feeder([&] {
        // Its own part of the guest's memory: 0x400.
        for (std::int64_t sent = 0; !done; ++sent) {
            if (Call(biwa_movie_decoder_acquire_input, {At(0x400), At(0x404)}) != 0) {
                std::this_thread::yield();
                continue;
            }
            const auto input = static_cast<std::uint64_t>(Load<std::int32_t>(0x400));
            if (Call(biwa_movie_decoder_get_input_buffer, {input, At(0x440)}) != 0) {
                continue;  // flushed meanwhile
            }
            const std::vector<std::byte> frame = biwa::test::Vp9Frame(0);  // a key frame each time
            std::memcpy(sem_host(Load<std::uint64_t>(0x468)), frame.data(), frame.size());
            Call(biwa_movie_decoder_send_input, {input, 0, frame.size(), static_cast<std::uint64_t>(sent), 0});
        }
    });
    int shown = 0;
    std::int64_t last = -1;
    while (shown < 60) {
        if (AcquireOutput() != 0) {
            std::this_thread::yield();
            continue;
        }
        const auto output = static_cast<std::uint64_t>(Load<std::int32_t>(0));
        EXPECT_GT(Load<std::int64_t>(8), last);
        last = Load<std::int64_t>(8);
        if (Call(biwa_movie_decoder_get_output_buffer, {output, At(0x80)}) == 0) {
            EXPECT_EQ(static_cast<unsigned>(shown_.back().second.nv12[0]), 60U);
        }
        Call(biwa_movie_decoder_release_output, {output});
        if (++shown % 20 == 0) {
            EXPECT_EQ(Call(biwa_movie_decoder_flush), 0U);
        }
    }
    done = true;
    feeder.join();
    Call(biwa_movie_decoder_destroy);
}

// A frame libvpx cannot decode ends the stream, rather than leaving the game waiting.
TEST_F(MovieTest, EndsAStreamItCannotDecode) {
    Create(3, 3, 2);
    EXPECT_EQ(Call(biwa_movie_decoder_start), 0U);
    Send(AcquireInput(), 1, 0);  // an inter frame with no key frame before it
    ASSERT_EQ(AcquireOutput(), 0U);
    EXPECT_EQ(Load<std::uint32_t>(0x10), kEndOfStream);
    EXPECT_EQ(AcquireInput(), -1);
}

// A decoder buffers come from: the host's guest memory, kept for the next decoder when one goes.
TEST_F(MovieTest, KeepsInputBuffersForTheNextDecoder) {
    Create(3, 3, 2);
    const std::uint64_t mapped = mapped_;
    Call(biwa_movie_decoder_destroy);
    Create(3, 3, 2);
    EXPECT_EQ(mapped_, mapped);
}

// Any other decoder, started, signals the game's output event, and its one output buffer is the end
// of its stream; it never takes input.
TEST_F(MovieTest, EndsOtherStreamsAtOnce) {
    Create(4, 1, 1);               // audio
    EXPECT_EQ(mapped_, 0x10000U);  // no input buffers

    // Before Start: no output.
    EXPECT_EQ(AcquireOutput(), kTryAgain);
    EXPECT_EQ(Load<std::int32_t>(0), -1);
    EXPECT_TRUE(g_signalled.empty());

    EXPECT_EQ(Call(biwa_movie_decoder_start), 0U);
    EXPECT_EQ(g_signalled, std::vector<std::uint64_t>{0xE8});
    EXPECT_EQ(AcquireOutput(), 0U);
    EXPECT_EQ(Load<std::int32_t>(0), 0);       // buffer 0
    EXPECT_EQ(Load<std::int64_t>(8), 0);       // at time 0
    EXPECT_EQ(Load<std::uint32_t>(0x10), 4U);  // the end of the stream
    EXPECT_EQ(Load<std::int32_t>(0x18), 0);    // nothing after it
    EXPECT_EQ(AcquireOutput(), kTryAgain);     // once
    EXPECT_EQ(Call(biwa_movie_decoder_release_output, {0}), 0U);
    EXPECT_EQ(Call(biwa_movie_decoder_get_output_buffer, {0, At(0x40)}), kBadParameter);

    EXPECT_EQ(AcquireInput(), -1);
    EXPECT_EQ(Call(biwa_movie_decoder_acquire_input, {0, At(0x24)}), kBadParameter);

    // Stopped after a start: the end is not given.
    EXPECT_EQ(Call(biwa_movie_decoder_start), 0U);
    EXPECT_EQ(Call(biwa_movie_decoder_stop), 0U);
    EXPECT_EQ(AcquireOutput(), kTryAgain);

    Call(biwa_movie_decoder_destroy);
    EXPECT_EQ(Call(biwa_movie_decoder_start), kBadParameter);  // no such decoder now
    EXPECT_EQ(g_signalled.size(), 2U);
}

// A frame as a texture's texels: RGBA8 from BT.709's limited range, R8 the NV12 bytes as far as the
// texture reaches; nothing else.
TEST(MovieTexelsTest, ConvertsFramesForTheTexturesFormat) {
    // 2 x 2: white, black, red (BT.709: Y 63, U 102, V 240), and Y 16 with the same chroma.
    biwa::rt::video::Frame frame{.width = 2, .height = 2, .stride = 2};
    for (const int value : {235, 16, 63, 16, 102, 240}) {
        frame.nv12.push_back(static_cast<std::byte>(value));
    }
    std::uint32_t rows = 0;
    const biwa::Result<std::vector<std::byte>> rgba =
        biwa::rt::movie::FrameTexels(frame, {.width = 4, .height = 4, .format = biwa::gpu::Format::kRgba8Unorm}, rows);
    ASSERT_TRUE(rgba) << rgba.error();
    EXPECT_EQ(rows, 2U);
    ASSERT_EQ(rgba->size(), 16U);
    const auto texel = [&](std::size_t i) {
        std::array<int, 4> rgba_texel{};
        for (std::size_t k = 0; k < 4; ++k) {
            rgba_texel[k] = static_cast<int>((*rgba)[(4 * i) + k]);
        }
        return rgba_texel;
    };
    // The chroma is shared by all four: Y 235 and 16 with red's chroma are bright and dark reds.
    EXPECT_EQ(texel(0)[3], 255);
    EXPECT_NEAR(texel(2)[0], 255, 2);  // red
    EXPECT_NEAR(texel(2)[1], 0, 2);
    EXPECT_NEAR(texel(2)[2], 0, 2);
    EXPECT_EQ(texel(1)[1], 0);  // Y 16 with red's chroma: no green, no blue
    EXPECT_EQ(texel(1)[2], 0);

    // Grey chroma: white and black exactly.
    frame.nv12[4] = std::byte{128};
    frame.nv12[5] = std::byte{128};
    const biwa::Result<std::vector<std::byte>> grey =
        biwa::rt::movie::FrameTexels(frame, {.width = 2, .height = 2, .format = biwa::gpu::Format::kRgba8Srgb}, rows);
    ASSERT_TRUE(grey) << grey.error();
    EXPECT_EQ(static_cast<int>((*grey)[0]), 255);
    EXPECT_EQ(static_cast<int>((*grey)[5]), 0);

    // R8: the NV12 bytes, three rows; two when the texture has two.
    const biwa::Result<std::vector<std::byte>> r8 =
        biwa::rt::movie::FrameTexels(frame, {.width = 2, .height = 8, .format = biwa::gpu::Format::kR8Unorm}, rows);
    ASSERT_TRUE(r8) << r8.error();
    EXPECT_EQ(rows, 3U);
    EXPECT_EQ(*r8, frame.nv12);
    ASSERT_TRUE(
        biwa::rt::movie::FrameTexels(frame, {.width = 2, .height = 2, .format = biwa::gpu::Format::kR8Unorm}, rows));
    EXPECT_EQ(rows, 2U);

    const biwa::Result<std::vector<std::byte>> other = biwa::rt::movie::FrameTexels(
        frame, {.width = 2, .height = 2, .format = biwa::gpu::Format::kBc1RgbaUnorm}, rows);
    ASSERT_FALSE(other);
    EXPECT_EQ(other.error().code(), biwa::Errc::kUnsupported);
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
