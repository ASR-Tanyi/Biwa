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

}  // namespace biwa::rt::audio
