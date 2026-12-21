// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The host's VP9 decoder (libvpx) the movie takeovers use.

#include "biwa/rt/video.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "vp9_frames.h"

namespace {

using biwa::test::Vp9Frame;

std::unique_ptr<biwa::rt::video::Vp9Decoder> Make(unsigned threads) {
    biwa::Result<std::unique_ptr<biwa::rt::video::Vp9Decoder>> made = biwa::rt::video::Vp9Decoder::Create(threads);
    EXPECT_TRUE(made) << made.error();
    return made ? std::move(*made) : nullptr;
}

// Each frame comes out as NV12, the planes' values as encoded.
TEST(Vp9DecoderTest, DecodesFramesToNv12) {
    for (const unsigned threads : {1U, 4U}) {
        const std::unique_ptr<biwa::rt::video::Vp9Decoder> decoder = Make(threads);
        ASSERT_NE(decoder, nullptr);
        for (std::size_t f = 0; f < 3; ++f) {
            ASSERT_TRUE(decoder->Decode(Vp9Frame(f)));
            std::optional<biwa::rt::video::Frame> next = decoder->Next();
            if (!next) {
                FAIL() << "no frame " << f;
            }
            const biwa::rt::video::Frame frame = std::move(*next);
            EXPECT_FALSE(decoder->Next());
            ASSERT_EQ(frame.width, 64U);
            ASSERT_EQ(frame.height, 48U);
            ASSERT_EQ(frame.stride, 64U);
            ASSERT_EQ(frame.nv12.size(), 64U * (48 + 24));
            const auto at = [&](std::size_t x, std::size_t y) {
                return static_cast<unsigned>(frame.nv12[(y * frame.stride) + x]);
            };
            EXPECT_EQ(at(0, 0), 60 + (20 * f)) << f;
            EXPECT_EQ(at(31, 47), 60 + (20 * f)) << f;
            EXPECT_EQ(at(32, 0), 200 - (10 * f)) << f;
            EXPECT_EQ(at(63, 47), 200 - (10 * f)) << f;
            EXPECT_EQ(at(0, 48), 90 + f) << f;  // U, V interleaved below the luma
            EXPECT_EQ(at(1, 48), 160 - f) << f;
            EXPECT_EQ(at(62, 71), 90 + f) << f;
            EXPECT_EQ(at(63, 71), 160 - f) << f;
        }
    }
}

// After a reset the decoder starts again at a key frame; a frame it cannot decode is an error.
TEST(Vp9DecoderTest, ResetsAndRefusesWhatItCannotDecode) {
    const std::unique_ptr<biwa::rt::video::Vp9Decoder> decoder = Make(1);
    ASSERT_NE(decoder, nullptr);
    ASSERT_TRUE(decoder->Decode(Vp9Frame(0)));
    ASSERT_TRUE(decoder->Decode(Vp9Frame(1)));
    ASSERT_TRUE(decoder->Reset());
    EXPECT_FALSE(decoder->Next());
    // Without the key frame before it, the second frame has nothing to refer to.
    const biwa::Status inter = decoder->Decode(Vp9Frame(1));
    ASSERT_FALSE(inter);
    EXPECT_EQ(inter.error().code(), biwa::Errc::kCorrupt);
    ASSERT_TRUE(decoder->Decode(Vp9Frame(0)));
    const std::optional<biwa::rt::video::Frame> frame = decoder->Next();
    if (!frame) {
        FAIL() << "no frame";
    }
    EXPECT_EQ(static_cast<unsigned>(frame->nv12[0]), 60U);
    const std::array<std::byte, 4> junk = {std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF}};
    EXPECT_FALSE(decoder->Decode(junk));
}

}  // namespace
