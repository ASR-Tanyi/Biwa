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

namespace {

// Three lossless VP9 frames of 64 x 48 (libvpx's encoder): luma `60 + 20f` in the left half and
// `200 - 10f` in the right, chroma U `90 + f` and V `160 - f` everywhere, for frame f.
constexpr std::array<std::uint8_t, 46> kFrame0 = {
    0x82, 0x49, 0x83, 0x42, 0x00, 0x03, 0xF0, 0x02, 0xF6, 0x00, 0x38, 0x24, 0x1C, 0x18, 0x00, 0x00,
    0x00, 0x90, 0x7D, 0x8E, 0xBD, 0xA3, 0xA0, 0xEB, 0xDA, 0x00, 0x00, 0x78, 0xB3, 0x9A, 0xE9, 0xB1,
    0xEC, 0x61, 0xEB, 0xC1, 0x5A, 0xAA, 0x3E, 0xE5, 0x00, 0x99, 0x70, 0xA4, 0xEC, 0x40};
constexpr std::array<std::uint8_t, 53> kFrame1 = {
    0x86, 0x00, 0x40, 0x92, 0xF0, 0x01, 0x00, 0x00, 0x00, 0x14, 0x7A, 0x8C, 0x00, 0x00, 0x00, 0x7D, 0xA3, 0xAB,
    0x86, 0x0E, 0xFE, 0xD5, 0x0B, 0x0D, 0x84, 0x56, 0xEC, 0x59, 0x80, 0x40, 0x3D, 0xC9, 0x35, 0x85, 0x08, 0xD8,
    0xE4, 0x8C, 0x9F, 0x34, 0x8B, 0x3F, 0xD6, 0xD6, 0xB4, 0x20, 0x1E, 0xE4, 0x9A, 0xD3, 0x79, 0x53, 0xE8};
constexpr std::array<std::uint8_t, 48> kFrame2 = {
    0x86, 0x00, 0x40, 0x92, 0xF0, 0x01, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x7D, 0xA3, 0x81, 0xB4,
    0x47, 0xF4, 0x4F, 0x37, 0x18, 0xC4, 0x41, 0xBA, 0x98, 0x50, 0x56, 0xCB, 0xAE, 0xD3, 0x45, 0x62,
    0x47, 0x35, 0x14, 0x00, 0x19, 0x6A, 0x27, 0xBC, 0x71, 0xC7, 0xDA, 0x85, 0x38, 0xFA, 0xCD, 0x00};

std::vector<std::byte> Frame(std::size_t f) {
    const std::span<const std::uint8_t> data = f == 0   ? std::span<const std::uint8_t>(kFrame0)
                                               : f == 1 ? std::span<const std::uint8_t>(kFrame1)
                                                        : std::span<const std::uint8_t>(kFrame2);
    std::vector<std::byte> bytes(data.size());
    for (std::size_t i = 0; i < data.size(); ++i) {
        bytes[i] = static_cast<std::byte>(data[i]);
    }
    return bytes;
}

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
            ASSERT_TRUE(decoder->Decode(Frame(f)));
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
    ASSERT_TRUE(decoder->Decode(Frame(0)));
    ASSERT_TRUE(decoder->Decode(Frame(1)));
    ASSERT_TRUE(decoder->Reset());
    EXPECT_FALSE(decoder->Next());
    // Without the key frame before it, the second frame has nothing to refer to.
    const biwa::Status inter = decoder->Decode(Frame(1));
    ASSERT_FALSE(inter);
    EXPECT_EQ(inter.error().code(), biwa::Errc::kCorrupt);
    ASSERT_TRUE(decoder->Decode(Frame(0)));
    const std::optional<biwa::rt::video::Frame> frame = decoder->Next();
    if (!frame) {
        FAIL() << "no frame";
    }
    EXPECT_EQ(static_cast<unsigned>(frame->nv12[0]), 60U);
    const std::array<std::byte, 4> junk = {std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF}};
    EXPECT_FALSE(decoder->Decode(junk));
}

}  // namespace
