// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

// The audio renderer's signal processing (docs/design/08-audio-input-media.md): a voice's samples
// decoded, volumes ramped across a frame, buffers mixed, and what a device sink outputs. Samples
// are floats on the scale of 16-bit PCM until the sink converts them.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace biwa::rt::audio {

// DSP-ADPCM, as the console's renderer decodes it: frames of 8 bytes, a header (the predictor in its
// high nibble, the scale's log2 in its low one) and 14 samples of 4 signed bits, high nibble first.
// Each sample adds the prediction of the two before it (the history) by the predictor's pair of
// coefficients, in 1/2048ths.
inline constexpr std::uint32_t kAdpcmFrameSamples = 14;
inline constexpr std::uint32_t kAdpcmFrameBytes = 8;
using AdpcmCoefficients = std::array<std::int16_t, 16>;  // 8 predictors, a pair each
struct AdpcmHistory {
    std::int16_t last = 0;    // the sample before
    std::int16_t before = 0;  // and the one before that
};

// The bytes ADPCM data needs for samples up to `end`.
constexpr std::uint64_t AdpcmBytes(std::uint64_t end) {
    return (end + kAdpcmFrameSamples - 1) / kAdpcmFrameSamples * kAdpcmFrameBytes;
}

// Sample `index` of ADPCM data that holds its frame, from the history of the two samples before it,
// which it then joins.
std::int16_t DecodeAdpcm(std::span<const std::byte> data, std::uint64_t index, const AdpcmCoefficients& coefficients,
                         AdpcmHistory& history);

// `from` added into `to`, scaled by `volume`.
void Mix(std::span<float> to, std::span<const float> from, float volume);
// `from` added into `to`, scaled by a volume that goes from `start` towards `end` across the
// samples, by (end - start) / count a sample, as the console ramps a frame's volume changes.
void MixRamp(std::span<float> to, std::span<const float> from, float start, float end);
// `samples` scaled in place by such a ramp.
void ScaleRamp(std::span<float> samples, float start, float end);

// 5.1 (front left and right, centre, LFE, rear left and right) to stereo: each side its front, the
// centre and the LFE, and its rear, by the coefficients of the front, centre, LFE and rear.
inline constexpr std::array<float, 4> kDownmixCoefficients = {1.0F, 0.707F, 0.251F, 0.707F};
struct Stereo {
    float left = 0;
    float right = 0;
};
Stereo Downmix(const std::array<float, 6>& surround, const std::array<float, 4>& coefficients);

// A sample as 16-bit PCM: rounded to the nearest, clamped.
// Stereo samples (left, right) resampled linearly to as many as `to` holds and added into it, a
// sample behind: between `last` (the sample before them, updated to their last) and them.
void ResampleStereo(std::span<const float> from, Stereo& last, std::span<float> to);

std::int16_t ToPcm16(float sample);

// The renderer's delay effect (DelayInfo), as yuzu's audio_core renders it: each channel's input
// goes into a delay line of `time` milliseconds through a one-pole low-pass, with the lines'
// outputs fed back across the channels (a matrix by the channel spread); its output is the input
// at the dry gain plus the line's output at the wet gain.
struct DelayParameters {
    std::uint32_t channels = 0;  // 1, 2, 4 or 6
    std::uint32_t time = 0;      // milliseconds
    std::uint32_t time_max = 0;
    float sample_rate = 0;
    float in_gain = 0;
    float feedback = 0;
    float wet = 0;
    float dry = 0;
    float spread = 0;
    float lowpass = 0;
};

class Delay {
   public:
    static constexpr std::size_t kMaxChannels = 6;
    static bool ValidChannels(std::uint32_t channels) {
        return channels == 1 || channels == 2 || channels == 4 || channels == 6;
    }

    // Lines of the parameters' length, silent; then the gains.
    void Initialize(const DelayParameters& parameters);
    // The gains alone, the lines as they are.
    void SetGains(const DelayParameters& parameters);
    [[nodiscard]] bool initialized() const { return initialized_; }
    [[nodiscard]] std::size_t length(std::size_t channel) const { return lines_[channel].size(); }

    // Each sample of the channels' inputs into their outputs, which may be the same buffers.
    void Process(const DelayParameters& parameters, std::span<const std::span<const float>> inputs,
                 std::span<const std::span<float>> outputs);

   private:
    bool initialized_ = false;
    std::array<std::vector<float>, kMaxChannels> lines_{};
    std::array<std::size_t, kMaxChannels> positions_{};
    std::array<float, kMaxChannels> lowpass_{};
    float feedback_ = 0;
    float base_ = 0;   // a line's own feedback
    float cross_ = 0;  // into its neighbours
    float lowpass_gain_ = 0;
    float lowpass_feedback_ = 0;
};

}  // namespace biwa::rt::audio
