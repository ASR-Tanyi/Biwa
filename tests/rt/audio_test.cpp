// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// audren:u's sample arithmetic (DSP-ADPCM decoding, ramped mixing, the 5.1 down-mix, 16-bit
// conversion) and the WAV file the audio output can go to. The whole renderer is tested end to end
// by guest.services (tests/guest/services_main.c), whose output is checked sample by sample.

#include "biwa/rt/audio.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

#include "services/audio_dsp.h"

namespace {

namespace audio = biwa::rt::audio;

// Coefficients whose predictor 1 adds the last sample (1.0 in Q11): each sample is the last one
// plus its nibble, scaled.
constexpr audio::AdpcmCoefficients kAccumulate = {0, 0, 2048, 0};

std::vector<std::int16_t> DecodeAll(const std::vector<std::uint8_t>& bytes, std::uint64_t samples,
                                    const audio::AdpcmCoefficients& coefficients, audio::AdpcmHistory history = {}) {
    std::vector<std::byte> data(bytes.size());
    std::memcpy(data.data(), bytes.data(), bytes.size());
    std::vector<std::int16_t> out(samples);
    for (std::uint64_t i = 0; i < samples; ++i) {
        out[i] = audio::DecodeAdpcm(data, i, coefficients, history);
    }
    return out;
}

TEST(AdpcmTest, TakesEightBytesForEachFrameOfFourteenSamples) {
    EXPECT_EQ(audio::AdpcmBytes(0), 0U);
    EXPECT_EQ(audio::AdpcmBytes(1), 8U);
    EXPECT_EQ(audio::AdpcmBytes(14), 8U);
    EXPECT_EQ(audio::AdpcmBytes(15), 16U);
}

TEST(AdpcmTest, DecodesSignedNibblesHighFirstByTheFramesPredictorAndScale) {
    // Predictor 1, scale 2^0: 1, 2, -1, 7, -8, 0, ...
    const std::vector<std::uint8_t> frame = {0x10, 0x12, 0xF7, 0x80, 0, 0, 0, 0};
    EXPECT_EQ(DecodeAll(frame, 6, kAccumulate), (std::vector<std::int16_t>{1, 3, 2, 9, 1, 1}));
}

TEST(AdpcmTest, ScalesAndRoundsAndKeepsTheSamplesInSixteenBits) {
    // Predictor 0 (no prediction), scale 2^12: 7 → 28672, -8 → -32768. Then predictor 1 from there.
    const std::vector<std::uint8_t> frames = {0x0C, 0x78, 0,    0,    0, 0, 0, 0,  // the next frame:
                                              0x1C, 0x77, 0x88, 0x88, 0, 0, 0, 0};
    const std::vector<std::int16_t> samples = DecodeAll(frames, 18, kAccumulate);
    EXPECT_EQ(samples[0], 28672);
    EXPECT_EQ(samples[1], -32768);
    EXPECT_EQ(samples[13], 0);
    EXPECT_EQ(samples[14], 28672);
    EXPECT_EQ(samples[15], std::numeric_limits<std::int16_t>::max());  // 28672 + 28672, clamped
    EXPECT_EQ(samples[16], 32767 - 32768);
    EXPECT_EQ(samples[17], std::numeric_limits<std::int16_t>::min());
}

TEST(AdpcmTest, PredictsFromBothSamplesBefore) {
    // Predictor 2: 2.0 × last - 1.0 × before (a straight line), from a history of 10 then 20.
    const audio::AdpcmCoefficients line = {0, 0, 0, 0, 4096, -2048};
    const std::vector<std::uint8_t> frame = {0x20, 0, 0, 0, 0, 0, 0, 0};
    EXPECT_EQ(DecodeAll(frame, 3, line, {.last = 20, .before = 10}), (std::vector<std::int16_t>{30, 40, 50}));
}

TEST(MixTest, AddsScaledSamples) {
    std::vector<float> to = {1, 2, 3};
    const std::vector<float> from = {10, 20, 30};
    audio::Mix(to, from, 0.5F);
    EXPECT_EQ(to, (std::vector<float>{6, 12, 18}));
}

TEST(MixTest, RampsTheVolumeFromTheLastFramesTowardsThisOnes) {
    std::vector<float> to(4, 0.0F);
    const std::vector<float> from(4, 100.0F);
    audio::MixRamp(to, from, 0.0F, 1.0F);  // 0, 1/4, 2/4, 3/4: the next frame starts at 1
    EXPECT_EQ(to, (std::vector<float>{0, 25, 50, 75}));
    std::vector<float> samples(2, 8.0F);
    audio::ScaleRamp(samples, 1.0F, 0.0F);
    EXPECT_EQ(samples, (std::vector<float>{8, 4}));
}

TEST(DownmixTest, FoldsFivePointOneToStereoByItsCoefficients) {
    // Front left and right, center, LFE, rear left and right.
    const audio::Stereo out = audio::Downmix({1000, 2000, 100, 10, 300, 400}, audio::kDownmixCoefficients);
    EXPECT_FLOAT_EQ(out.left, 1000 + (100 * 0.707F) + (10 * 0.251F) + (300 * 0.707F));
    EXPECT_FLOAT_EQ(out.right, 2000 + (100 * 0.707F) + (10 * 0.251F) + (400 * 0.707F));
    const audio::Stereo front = audio::Downmix({1, 2, 3, 4, 5, 6}, {1, 0, 0, 0});
    EXPECT_FLOAT_EQ(front.left, 1);
    EXPECT_FLOAT_EQ(front.right, 2);
}

TEST(Pcm16Test, RoundsAndClampsAndSilencesNotANumber) {
    EXPECT_EQ(audio::ToPcm16(1.4F), 1);
    EXPECT_EQ(audio::ToPcm16(-2.6F), -3);
    EXPECT_EQ(audio::ToPcm16(40000.0F), 32767);
    EXPECT_EQ(audio::ToPcm16(-40000.0F), -32768);
    EXPECT_EQ(audio::ToPcm16(std::numeric_limits<float>::infinity()), 32767);
    EXPECT_EQ(audio::ToPcm16(std::numeric_limits<float>::quiet_NaN()), 0);
}

template <class T>
T At(const std::string& bytes, std::size_t offset) {
    T value{};
    std::memcpy(&value, bytes.data() + offset, sizeof value);
    return value;
}

TEST(WavFileTest, KeepsAPlayableFileOfFortyEightKilohertzStereoAsItGrows) {
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("biwa_audio_test_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + ".wav");
    auto file = biwa::rt::WavFile::Create(path);
    ASSERT_TRUE(file.has_value()) << file.error().message();
    const auto read = [&] {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    EXPECT_EQ(read().size(), 44U);
    const std::array<std::int16_t, 4> first = {1, -1, 2, -2};
    (*file)->Write(first);
    const std::array<std::int16_t, 2> second = {300, -300};
    (*file)->Write(second);
    const std::string bytes = read();
    ASSERT_EQ(bytes.size(), 44U + 12U);
    EXPECT_EQ(bytes.substr(0, 4), "RIFF");
    EXPECT_EQ(At<std::uint32_t>(bytes, 4), 36U + 12U);
    EXPECT_EQ(bytes.substr(8, 8), "WAVEfmt ");
    EXPECT_EQ(At<std::uint16_t>(bytes, 20), 1U);  // PCM
    EXPECT_EQ(At<std::uint16_t>(bytes, 22), 2U);
    EXPECT_EQ(At<std::uint32_t>(bytes, 24), 48000U);
    EXPECT_EQ(At<std::uint32_t>(bytes, 28), 48000U * 4);
    EXPECT_EQ(At<std::uint16_t>(bytes, 32), 4U);
    EXPECT_EQ(At<std::uint16_t>(bytes, 34), 16U);
    EXPECT_EQ(bytes.substr(36, 4), "data");
    EXPECT_EQ(At<std::uint32_t>(bytes, 40), 12U);
    EXPECT_EQ(At<std::int16_t>(bytes, 44 + 10), -300);
    file->reset();
    std::filesystem::remove(path);
}

TEST(WavFileTest, FailsWhereItCannotBeWritten) {
    EXPECT_FALSE(biwa::rt::WavFile::Create(std::filesystem::temp_directory_path() / "no such folder" / "a.wav"));
}

}  // namespace
