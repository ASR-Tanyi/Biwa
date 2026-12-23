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

// A biquad filter, as voices have two of: out = b0 in + b1 in' + b2 in'' + a0 out' + a1 out'' (the
// feedback added), each prime a sample before.
struct Biquad {
    bool enabled = false;
    std::array<float, 3> b{};
    std::array<float, 2> a{};
};
struct BiquadHistory {
    std::array<double, 2> in{};  // the last sample, then the one before
    std::array<double, 2> out{};
};
// `samples` filtered in place, from the history and into it. Its output stays within 32 bits, as the
// console's does, whatever an unstable filter would make of it.
void ApplyBiquad(std::span<float> samples, const Biquad& filter, BiquadHistory& history);

// The renderer's reverb effect (ReverbInfo), after yuzu's audio_core: the channels summed into a
// pre-delay line, whose ten taps are the early reflections and whose end feeds the late
// reverberation, four delay lines fed back into one another through a matrix, each with a low-pass
// (the high frequencies decay faster) and an all-pass. Its output is the input at the dry gain plus
// both at the wet gain.
struct ReverbParameters {
    std::uint32_t channels = 0;  // 1, 2, 4 or 6
    float sample_rate = 0;       // samples a millisecond
    std::uint32_t early_mode = 0;
    float early_gain = 0;
    float pre_delay = 0;  // milliseconds
    std::uint32_t late_mode = 0;
    float late_gain = 0;
    float decay_time = 0;  // seconds, to -60 dB
    float high_frequency_decay_ratio = 0;
    float colouration = 0;
    float base_gain = 0;
    float wet = 0;
    float dry = 0;
};

class Reverb {
   public:
    static constexpr std::size_t kMaxChannels = 6;
    static constexpr std::size_t kTaps = 10;
    static constexpr std::size_t kLines = 4;
    static constexpr std::uint32_t kModes = 5;  // of early reflections, and of late reverberation

    // Silent lines for the parameters' rate, a pre-delay of up to 350 ms (`long_pre_delay`) or 150;
    // then the rest of the parameters.
    void Initialize(const ReverbParameters& parameters, bool long_pre_delay);
    // The delays within the lines and the gains, the lines' samples as they are.
    void Set(const ReverbParameters& parameters);
    [[nodiscard]] bool initialized() const { return initialized_; }

    // Each sample of the channels' inputs into their outputs, which may be the same buffers.
    void Process(const ReverbParameters& parameters, std::span<const std::span<const float>> inputs,
                 std::span<const std::span<float>> outputs);

   private:
    // The last samples written, up to `length` of them kept.
    struct Line {
        std::vector<float> samples;
        std::size_t length = 1;
        std::size_t next = 0;

        void Allocate(std::size_t count);
        void SetLength(std::size_t count);
        // The oldest sample kept, which the next one written replaces.
        [[nodiscard]] float Read() const { return samples[next]; }
        void Write(float sample);
        // The sample written `ago` writes ago, 1 the last.
        [[nodiscard]] float Before(std::size_t ago) const;
    };

    bool initialized_ = false;
    Line pre_delay_{};
    Line centre_{};  // 5.1's centre is 5 ms late
    std::array<std::size_t, kTaps> early_delays_{};
    std::array<float, kTaps> early_gains_{};
    std::size_t late_delay_ = 0;
    std::array<Line, kLines> feedback_{};
    std::array<Line, kLines> all_pass_{};
    float all_pass_gain_ = 0;
    std::array<float, kLines> gains_{};     // a line's decay
    std::array<float, kLines> lowpass_{};   // and its low-pass's feedback
    std::array<float, kLines> filtered_{};  // whose last output this is
};

}  // namespace biwa::rt::audio
