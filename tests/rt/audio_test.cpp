// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The audio services' sample arithmetic (DSP-ADPCM decoding, ramped mixing, the 5.1 down-mix,
// resampling, 16-bit conversion), the audio clock that sums the sources each frame, and the WAV
// file the audio output can go to. The renderer and audio outs are tested end to end by
// guest.services (tests/guest/services_main.c), whose output is checked sample by sample.

#include "biwa/rt/audio.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <numbers>
#include <span>
#include <string>
#include <thread>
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

TEST(ResampleTest, InterpolatesStereoSamplesFromTheOneBefore) {
    const std::vector<float> from = {10, 20, 30, 40};  // two samples
    audio::Stereo last{};
    std::vector<float> to(8, 1.0F);  // four, added into
    audio::ResampleStereo(from, last, to);
    EXPECT_EQ(to, (std::vector<float>{6, 11, 11, 21, 21, 31, 31, 41}));
    EXPECT_EQ(last.left, 30);
    EXPECT_EQ(last.right, 40);
    std::vector<float> steady(std::size_t{240} * 2);  // 160 samples of 32 kHz as 240 of 48 kHz
    last = {.left = 7, .right = 7};
    audio::ResampleStereo(std::vector<float>(std::size_t{160} * 2, 7.0F), last, steady);
    EXPECT_EQ(steady, std::vector<float>(std::size_t{240} * 2, 7.0F));
}

// A stereo delay of 1 ms (48 samples) over one frame of 240 samples, an impulse on the left.
std::array<std::vector<float>, 2> DelayImpulse(const audio::DelayParameters& parameters, bool in_place) {
    audio::Delay delay;
    delay.Initialize(parameters);
    std::array<std::vector<float>, 2> in = {std::vector<float>(240), std::vector<float>(240)};
    in[0][0] = 1000;
    std::array<std::vector<float>, 2> out = {std::vector<float>(240, -1.0F), std::vector<float>(240, -1.0F)};
    std::array<std::vector<float>, 2>& to = in_place ? in : out;
    const std::array<std::span<const float>, 2> inputs = {in[0], in[1]};
    const std::array<std::span<float>, 2> outputs = {to[0], to[1]};
    delay.Process(parameters, inputs, outputs);
    return to;
}

constexpr audio::DelayParameters kStereoDelay = {
    .channels = 2, .time = 1, .time_max = 1000, .sample_rate = 48000, .in_gain = 1, .feedback = 0.5F, .wet = 1};

TEST(DelayTest, DelaysByItsTimeAndFeedsBackEachLineIntoItself) {
    audio::Delay delay;
    delay.Initialize(kStereoDelay);
    EXPECT_EQ(delay.length(0), 48U);
    const std::array<std::vector<float>, 2> out = DelayImpulse(kStereoDelay, false);
    const float feedback = 0.5F * 0.97998046875F;
    for (std::size_t k = 0; k < 240; ++k) {
        const float expected = k == 48    ? 1000
                               : k == 96  ? 1000 * feedback
                               : k == 144 ? 1000 * feedback * feedback
                               : k == 192 ? 1000 * feedback * feedback * feedback
                                          : 0;
        EXPECT_FLOAT_EQ(out[0][k], expected) << k;
        EXPECT_EQ(out[1][k], 0) << k;
    }
    // In place, as a mix's buffers usually are: the same.
    EXPECT_EQ(DelayImpulse(kStereoDelay, true), out);
}

TEST(DelayTest, SpreadsFeedbackAcrossChannelsAndMixesDryLowPassedAndWet) {
    audio::DelayParameters crossed = kStereoDelay;
    crossed.spread = 1;  // all feedback into the other channel
    const float feedback = 0.5F * 0.97998046875F;
    std::array<std::vector<float>, 2> out = DelayImpulse(crossed, false);
    EXPECT_FLOAT_EQ(out[0][48], 1000);
    EXPECT_EQ(out[0][96], 0);
    EXPECT_FLOAT_EQ(out[1][96], 1000 * feedback);
    EXPECT_FLOAT_EQ(out[0][144], 1000 * feedback * feedback);

    audio::DelayParameters filtered = kStereoDelay;
    filtered.dry = 0.5F;
    filtered.lowpass = 0.5F;  // the line's input: 0.525 of it, plus 0.475 of the last
    out = DelayImpulse(filtered, false);
    const float kept = 0.5F * 0.949951171875F;
    EXPECT_FLOAT_EQ(out[0][0], 500);  // dry
    EXPECT_FLOAT_EQ(out[0][48], 1000 * (1 - kept));
    EXPECT_FLOAT_EQ(out[0][49], 1000 * (1 - kept) * kept);

    audio::DelayParameters none = kStereoDelay;
    none.time = 0;
    audio::Delay delay;
    delay.Initialize(none);
    EXPECT_EQ(delay.length(0), 1U);  // a line of one sample: the input a sample later
    EXPECT_FALSE(audio::Delay::ValidChannels(3));
}

// A biquad filter's answer to an impulse, worked out by hand; the same however its samples are cut
// into frames, as its history goes from one to the next.
TEST(BiquadTest, FiltersAnImpulseAcrossFrames) {
    const audio::Biquad filter{.enabled = true, .b = {0.5F, 0.25F, -0.125F}, .a = {0.5F, -0.25F}};
    // y0 = 0.5; y1 = 0.25 + 0.5 y0; y2 = -0.125 + 0.5 y1 - 0.25 y0; then y = 0.5 y' - 0.25 y''.
    const std::vector<float> expected = {512, 512, 0, -128, -64, 0, 16, 8};
    std::vector<float> whole = {1024, 0, 0, 0, 0, 0, 0, 0};
    std::vector<float> cut = whole;
    audio::BiquadHistory history;
    audio::ApplyBiquad(whole, filter, history);
    EXPECT_EQ(whole, expected);
    history = {};
    audio::ApplyBiquad(std::span(cut).first(3), filter, history);
    audio::ApplyBiquad(std::span(cut).subspan(3), filter, history);
    EXPECT_EQ(cut, expected);
}

// A second-order low-pass (Butterworth, 1 kHz at 48 kHz): its -3 dB at 1 kHz, all of a low tone and
// little of a high one; and an unstable filter stays within 32 bits.
TEST(BiquadTest, PassesLowTonesAndStaysBounded) {
    const audio::Biquad low{
        .enabled = true, .b = {0.00391613F, 0.00783225F, 0.00391613F}, .a = {1.8153410F, -0.8310055F}};
    const auto gain = [&](double frequency) {
        std::vector<float> tone(9600);
        for (std::size_t k = 0; k < tone.size(); ++k) {
            tone[k] =
                static_cast<float>(10000 * std::sin(2 * std::numbers::pi * frequency * static_cast<double>(k) / 48000));
        }
        audio::BiquadHistory history;
        audio::ApplyBiquad(tone, low, history);
        return *std::ranges::max_element(std::span(tone).subspan(4800)) / 10000;
    };
    EXPECT_NEAR(gain(50), 1, 0.01);
    EXPECT_NEAR(gain(1000), std::sqrt(0.5), 0.01);
    EXPECT_LT(gain(10000), 0.01);

    std::vector<float> samples(480, 1000.0F);
    audio::BiquadHistory history;
    audio::ApplyBiquad(samples, {.enabled = true, .b = {1, 0, 0}, .a = {1.9F, 1.9F}}, history);
    EXPECT_EQ(samples.back(), 2147483648.0F);
}

// A reverb's channels, run over `frames` frames of 240 samples from an impulse of 1000 in the first
// channel.
std::vector<std::vector<float>> ReverbImpulse(const audio::ReverbParameters& parameters, std::size_t frames,
                                              bool in_place = false) {
    audio::Reverb reverb;
    reverb.Initialize(parameters, true);
    std::vector<std::vector<float>> all(parameters.channels);
    for (std::size_t frame = 0; frame < frames; ++frame) {
        std::vector<std::vector<float>> in(parameters.channels, std::vector<float>(240));
        in[0][0] = frame == 0 ? 1000.0F : 0.0F;
        std::vector<std::vector<float>> out(parameters.channels, std::vector<float>(240, -1.0F));
        std::vector<std::vector<float>>& to = in_place ? in : out;
        const std::vector<std::span<const float>> inputs(in.begin(), in.end());
        const std::vector<std::span<float>> outputs(to.begin(), to.end());
        reverb.Process(parameters, inputs, outputs);
        for (std::size_t c = 0; c < all.size(); ++c) {
            all[c].insert(all[c].end(), to[c].begin(), to[c].end());
        }
    }
    return all;
}

constexpr audio::ReverbParameters kReverb = {.channels = 2,
                                             .sample_rate = 48,
                                             .pre_delay = 10,
                                             .decay_time = 1,
                                             .high_frequency_decay_ratio = 1,
                                             .base_gain = 1,
                                             .wet = 1};

// The early reflections alone: ten taps of the impulse, each a mode's milliseconds after the
// pre-delay (and a sample), on the channel it goes to at the gain it has, and nothing else.
TEST(ReverbTest, ReflectsEarlyAtItsModesTapsAndGains) {
    audio::ReverbParameters early = kReverb;
    early.early_gain = 0.5F;
    const std::vector<std::vector<float>> out = ReverbImpulse(early, 10);
    struct Tap {
        float milliseconds;
        float gain;
        std::size_t channel;
    };
    // Mode 0; the fifth and sixth are halved in stereo.
    constexpr std::array<Tap, 10> kTaps = {{{0.0F, 0.7F, 0},
                                            {3.5F, 0.68F, 0},
                                            {2.8F, 0.7F, 1},
                                            {3.9F, 0.68F, 1},
                                            {2.7F, 0.35F, 0},
                                            {13.4F, 0.34F, 1},
                                            {7.9F, 0.7F, 0},
                                            {8.4F, 0.68F, 0},
                                            {9.9F, 0.68F, 1},
                                            {12.0F, 0.68F, 1}}};
    std::vector<std::vector<float>> expected(2, std::vector<float>(2400));
    for (const Tap& tap : kTaps) {
        expected[tap.channel][static_cast<std::size_t>(std::lround((10 + tap.milliseconds) * 48)) + 1] +=
            1000 * tap.gain * 0.5F;
    }
    for (std::size_t c = 0; c < 2; ++c) {
        for (std::size_t k = 0; k < 2400; ++k) {
            EXPECT_NEAR(out[c][k], expected[c][k], 0.05) << c << ", " << k;
        }
    }
}

// The power of what comes in a window of time, in dB.
double Decibels(const std::vector<float>& samples, std::size_t from, std::size_t count) {
    double power = 0;
    for (std::size_t k = from; k < from + count; ++k) {
        power += double{samples[k]} * double{samples[k]};
    }
    return 10 * std::log10(power / static_cast<double>(count));
}

// The late reverberation starts after its pre-delay and its mode's time, and falls by 60 dB in the
// decay time: 1 s of it here, from 0.5 s to 1.5 s. Louder nowhere than the impulse, and silent,
// exactly, in the end. (With full colouration, where the all-passes are plain delays: they hold some
// frequencies back longer than others otherwise, which then fall slower.)
TEST(ReverbTest, DecaysLateBySixtyDecibelsInItsDecayTime) {
    for (const std::uint32_t mode : {0U, 1U, 2U, 3U}) {
        audio::ReverbParameters late = kReverb;
        late.late_mode = mode;
        late.late_gain = 1;
        late.colouration = 1;
        const std::vector<float> out = ReverbImpulse(late, 2000)[0];
        const std::size_t start = static_cast<std::size_t>((10 + 12.5 + (mode == 2 ? 1 : 7)) * 48);
        EXPECT_EQ(Decibels(out, 0, start), -std::numeric_limits<double>::infinity()) << mode;
        EXPECT_FLOAT_EQ(out[start], 1000) << mode;
        const double fell = Decibels(out, 24000, 9600) - Decibels(out, 72000, 9600);
        EXPECT_NEAR(fell, 60, 1.5) << mode;
        EXPECT_LE(*std::ranges::max_element(out, {}, [](float x) { return std::abs(x); }), 1000) << mode;
        EXPECT_EQ(std::ranges::count(std::span(out).last(4800), 0.0F), 4800) << mode;
    }
}

// The high frequencies' ratio: what is at 5 kHz falls by 60 dB in that much of the decay time, what
// is low in all of it. The tail of the impulse, filtered to each.
TEST(ReverbTest, DecaysHighFrequenciesFasterByTheirRatio) {
    audio::ReverbParameters late = kReverb;
    late.late_mode = 1;
    late.late_gain = 1;
    late.high_frequency_decay_ratio = 0.5F;
    const std::vector<float> out = ReverbImpulse(late, 300)[0];
    const auto fell = [&](double frequency) {
        // A band-pass around the frequency, twice.
        const double r = 0.995;
        const double turn = 2 * std::numbers::pi * frequency / 48000;
        const audio::Biquad band{.enabled = true,
                                 .b = {1 - static_cast<float>(r), 0, 0},
                                 .a = {static_cast<float>(2 * r * std::cos(turn)), static_cast<float>(-r * r)}};
        std::vector<float> tone = out;
        for (int time = 0; time < 2; ++time) {
            audio::BiquadHistory history;
            audio::ApplyBiquad(tone, band, history);
        }
        return Decibels(tone, 14400, 9600) - Decibels(tone, 38400, 9600);  // over half a second
    };
    EXPECT_NEAR(fell(200), 30, 3);
    EXPECT_NEAR(fell(5000), 60, 4);
}

TEST(ReverbTest, KeepsTheDryInputAndWorksInPlaceForEveryLayout) {
    audio::ReverbParameters full = kReverb;
    full.pre_delay = 0;
    full.early_gain = 0.5F;
    full.late_gain = 0.5F;
    full.high_frequency_decay_ratio = 0.7F;
    full.colouration = 0.3F;
    full.wet = 0.5F;
    full.dry = 0.75F;
    for (const std::uint32_t channels : {1U, 2U, 4U, 6U}) {
        full.channels = channels;
        const std::vector<std::vector<float>> out = ReverbImpulse(full, 40);
        EXPECT_EQ(ReverbImpulse(full, 40, true), out) << channels;
        EXPECT_FLOAT_EQ(out[0][0], 750) << channels;
        for (std::size_t c = 0; c < channels; ++c) {
            EXPECT_TRUE(std::ranges::any_of(std::span(out[c]).subspan(1), [](float x) { return x != 0; })) << c;
        }
    }
    full.wet = 0;
    const std::vector<std::vector<float>> dry = ReverbImpulse(full, 40);
    EXPECT_EQ(std::ranges::count(dry[0], 0.0F), (40 * 240) - 1);
}

// New parameters with the lines as they are: the tail of what went in goes on, at the new gains. And
// parameters past what the lines hold, or of modes there are none of, are taken as the most there is.
TEST(ReverbTest, TakesNewParametersAndBoundsThem) {
    audio::ReverbParameters parameters = kReverb;
    parameters.late_gain = 1;
    audio::Reverb reverb;
    reverb.Initialize(parameters, false);
    std::vector<float> left(240);
    std::vector<float> right(240);
    const std::array<std::span<const float>, 2> inputs = {left, right};
    const std::array<std::span<float>, 2> outputs = {left, right};
    const auto run = [&](std::size_t frames) {
        float most = 0;
        for (std::size_t i = 0; i < frames; ++i) {
            reverb.Process(parameters, inputs, outputs);
            most = std::max(most, std::abs(*std::ranges::max_element(left, {}, [](float x) { return std::abs(x); })));
            std::ranges::fill(left, 0.0F);
            std::ranges::fill(right, 0.0F);
        }
        return most;
    };
    left[0] = 1000;
    EXPECT_GT(run(20), 100);
    parameters.base_gain = 0;
    parameters.decay_time = 0.1F;
    reverb.Set(parameters);
    EXPECT_GT(run(2), 0);
    EXPECT_LT(run(200), 1000);
    EXPECT_LT(run(20), 0.001);

    parameters = {.channels = 2,
                  .sample_rate = 48,
                  .early_mode = 99,
                  .early_gain = 1,
                  .pre_delay = 100000,
                  .late_mode = 99,
                  .late_gain = 1,
                  .base_gain = 1,
                  .wet = 1};  // no decay time, and none of its high frequencies'
    reverb.Set(parameters);
    left[0] = 1000;
    EXPECT_LE(run(200), 1000);
    EXPECT_EQ(run(200), 0);
}

// A reverb and then a delay on the same buffers, as a mix's effects go, in 5.1 with the parameters a
// retail game uses: a second of loud noise in the front channels stays within 16 bits all the way
// through both, goes on past the noise's end, and dies away to nothing.
TEST(EffectsTest, StayWithinSixteenBitsOneAfterAnother) {
    const audio::ReverbParameters reverb_parameters = {.channels = 6,
                                                       .sample_rate = 48,
                                                       .early_mode = 1,
                                                       .early_gain = 0.7F,
                                                       .pre_delay = 60,
                                                       .late_mode = 3,
                                                       .late_gain = 0.8F,
                                                       .decay_time = 2,
                                                       .high_frequency_decay_ratio = 0.4F,
                                                       .colouration = 0.8F,
                                                       .base_gain = 0.8F,
                                                       .wet = 0.8F,
                                                       .dry = 0.5F};
    const audio::DelayParameters delay_parameters = {.channels = 6,
                                                     .time = 160,
                                                     .time_max = 2500,
                                                     .sample_rate = 48000,
                                                     .in_gain = 0.6F,
                                                     .feedback = 0.6F,
                                                     .wet = 1,
                                                     .dry = 0.4F,
                                                     .lowpass = 0.7F};
    audio::Reverb reverb;
    reverb.Initialize(reverb_parameters, true);
    audio::Delay delay;
    delay.Initialize(delay_parameters);
    std::uint32_t noise = 1;
    const auto run = [&](std::size_t frames, bool loud) {
        float most = 0;
        for (std::size_t frame = 0; frame < frames; ++frame) {
            std::vector<std::vector<float>> buffers(6, std::vector<float>(240));
            for (std::size_t c = 0; loud && c < 2; ++c) {
                for (float& sample : buffers[c]) {
                    noise = (noise * 1664525U) + 1013904223U;
                    sample = static_cast<float>(static_cast<std::int32_t>(noise)) / 131072.0F;  // ±16384
                }
            }
            const std::vector<std::span<const float>> inputs(buffers.begin(), buffers.end());
            const std::vector<std::span<float>> outputs(buffers.begin(), buffers.end());
            reverb.Process(reverb_parameters, inputs, outputs);
            delay.Process(delay_parameters, inputs, outputs);
            for (const std::vector<float>& buffer : buffers) {
                for (const float sample : buffer) {
                    most = std::max(most, std::abs(sample));
                }
            }
        }
        return most;
    };
    const float during = run(200, true);
    EXPECT_GT(during, 5000);
    EXPECT_LT(during, 32767);
    const float tail = run(100, false);
    EXPECT_GT(tail, 100);
    EXPECT_LT(tail, during);
    run(3000, false);
    EXPECT_LT(run(200, false), 0.001F);
}

TEST(Pcm16Test, RoundsAndClampsAndSilencesNotANumber) {
    EXPECT_EQ(audio::ToPcm16(1.4F), 1);
    EXPECT_EQ(audio::ToPcm16(-2.6F), -3);
    EXPECT_EQ(audio::ToPcm16(40000.0F), 32767);
    EXPECT_EQ(audio::ToPcm16(-40000.0F), -32768);
    EXPECT_EQ(audio::ToPcm16(std::numeric_limits<float>::infinity()), 32767);
    EXPECT_EQ(audio::ToPcm16(std::numeric_limits<float>::quiet_NaN()), 0);
}

class Capture final : public biwa::rt::AudioOutput {
   public:
    void Write(std::span<const std::int16_t> frames) override {
        const std::scoped_lock lock(mutex_);
        frames_.emplace_back(frames.begin(), frames.end());
    }
    std::vector<std::vector<std::int16_t>> frames() {
        const std::scoped_lock lock(mutex_);
        return frames_;
    }

   private:
    std::mutex mutex_;
    std::vector<std::vector<std::int16_t>> frames_;
};

class Constant final : public biwa::rt::AudioSource {
   public:
    Constant(float left, float right, bool output) : left_(left), right_(right), output_(output) {}
    biwa::rt::AudioFrame RenderAudioFrame(std::span<float> mix) override {
        rendered.fetch_add(1);
        if (output_) {
            for (std::size_t k = 0; k < mix.size(); k += 2) {
                mix[k] += left_;
                mix[k + 1] += right_;
            }
        }
        return {.output = output_, .after = [this] { after.fetch_add(1); }};
    }
    std::atomic<int> rendered = 0;
    std::atomic<int> after = 0;

   private:
    float left_;
    float right_;
    bool output_;
};

TEST(AudioClockTest, SumsItsSourcesEveryFiveMillisecondsAndWritesFramesSomeSourceOutputs) {
    Capture capture;
    biwa::rt::InstallAudioOutput(&capture);
    Constant silent(5, 5, false);  // renders, outputs nothing
    Constant a(100, -200, true);
    Constant b(1000, 1000, true);
    const std::uint64_t frames_before = biwa::rt::AudioFramesRendered();
    const auto start = std::chrono::steady_clock::now();
    biwa::rt::AddAudioSource(&silent);
    biwa::rt::AddAudioSource(&a);
    biwa::rt::AddAudioSource(&b);
    while (capture.frames().size() < 3 && std::chrono::steady_clock::now() - start < std::chrono::seconds(10)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    biwa::rt::RemoveAudioSource(&b);
    biwa::rt::RemoveAudioSource(&a);
    biwa::rt::RemoveAudioSource(&silent);
    biwa::rt::InstallAudioOutput(nullptr);
    const std::vector<std::vector<std::int16_t>> frames = capture.frames();
    ASSERT_GE(frames.size(), 3U);
    EXPECT_GE(elapsed, std::chrono::milliseconds(14));  // the third frame comes 15 ms after the start
    for (const std::vector<std::int16_t>& frame : frames) {
        ASSERT_EQ(frame.size(), std::size_t{biwa::rt::kAudioFrameSamples} * 2);
    }
    EXPECT_EQ(frames.back().front(), 1100);
    EXPECT_EQ(frames.back().back(), 800);
    EXPECT_EQ(silent.after.load(), silent.rendered.load());  // each frame's after ran, once
    EXPECT_EQ(biwa::rt::AudioFramesRendered() - frames_before, static_cast<std::uint64_t>(silent.rendered.load()));
    // Removed: no more frames.
    const int rendered = a.rendered.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(a.rendered.load(), rendered);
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
