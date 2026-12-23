// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors
// SPDX-FileCopyrightText: 2022 yuzu Emulator Project (the reverb and the delay are after its
// audio_core's, GPL-2.0-or-later)

#include "audio_dsp.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <span>

namespace biwa::rt::audio {

std::int16_t DecodeAdpcm(std::span<const std::byte> data, std::uint64_t index, const AdpcmCoefficients& coefficients,
                         AdpcmHistory& history) {
    const std::uint64_t frame = (index / kAdpcmFrameSamples) * kAdpcmFrameBytes;
    const std::uint64_t nibble = index % kAdpcmFrameSamples;
    const auto header = std::to_integer<std::uint32_t>(data[frame]);
    const auto byte = std::to_integer<std::uint32_t>(data[frame + 1 + (nibble / 2)]);
    const std::uint32_t bits = nibble % 2 == 0 ? byte >> 4 : byte & 0xF;
    const std::int32_t value = bits >= 8 ? static_cast<std::int32_t>(bits) - 16 : static_cast<std::int32_t>(bits);
    const std::size_t predictor = (header >> 4) & 7;
    const std::int64_t prediction = (std::int64_t{coefficients[predictor * 2]} * history.last) +
                                    (std::int64_t{coefficients[(predictor * 2) + 1]} * history.before);
    const std::int64_t scaled = std::int64_t{value} * (std::int64_t{1} << (header & 0xF));
    const std::int64_t sample = ((scaled * 2048) + 1024 + prediction) >> 11;
    const auto clamped = static_cast<std::int16_t>(std::clamp<std::int64_t>(
        sample, std::numeric_limits<std::int16_t>::min(), std::numeric_limits<std::int16_t>::max()));
    history.before = history.last;
    history.last = clamped;
    return clamped;
}

void Mix(std::span<float> to, std::span<const float> from, float volume) {
    const std::size_t count = std::min(to.size(), from.size());
    for (std::size_t i = 0; i < count; ++i) {
        to[i] += from[i] * volume;
    }
}

void MixRamp(std::span<float> to, std::span<const float> from, float start, float end) {
    const std::size_t count = std::min(to.size(), from.size());
    if (count == 0) {
        return;
    }
    const float step = (end - start) / static_cast<float>(count);
    for (std::size_t i = 0; i < count; ++i) {
        to[i] += from[i] * (start + (step * static_cast<float>(i)));
    }
}

void ScaleRamp(std::span<float> samples, float start, float end) {
    if (samples.empty()) {
        return;
    }
    const float step = (end - start) / static_cast<float>(samples.size());
    for (std::size_t i = 0; i < samples.size(); ++i) {
        samples[i] *= start + (step * static_cast<float>(i));
    }
}

Stereo Downmix(const std::array<float, 6>& surround, const std::array<float, 4>& coefficients) {
    const float shared = (surround[2] * coefficients[1]) + (surround[3] * coefficients[2]);
    return {.left = (surround[0] * coefficients[0]) + shared + (surround[4] * coefficients[3]),
            .right = (surround[1] * coefficients[0]) + shared + (surround[5] * coefficients[3])};
}

void ResampleStereo(std::span<const float> from, Stereo& last, std::span<float> to) {
    const std::size_t in = from.size() / 2;
    const std::size_t out = to.size() / 2;
    if (in == 0 || out == 0) {
        return;
    }
    // Sample i of `from` is at position i + 1; `last` at 0.
    const auto at = [&](std::size_t i, std::size_t channel) {
        return i == 0 ? (channel == 0 ? last.left : last.right) : from[((i - 1) * 2) + channel];
    };
    for (std::size_t k = 0; k < out; ++k) {
        const double position = static_cast<double>(k + 1) * static_cast<double>(in) / static_cast<double>(out);
        const auto whole = std::min(static_cast<std::size_t>(position), in);
        const auto t = static_cast<float>(position - static_cast<double>(whole));
        for (std::size_t c = 0; c < 2; ++c) {
            const float a = at(whole, c);
            const float b = whole < in ? at(whole + 1, c) : a;
            to[(k * 2) + c] += a + ((b - a) * t);
        }
    }
    last = {.left = from[(in - 1) * 2], .right = from[((in - 1) * 2) + 1]};
}

std::int16_t ToPcm16(float sample) {
    if (!(sample == sample)) {  // NaN
        return 0;
    }
    const float rounded = std::nearbyint(std::clamp(sample, -32768.0F, 32767.0F));
    return static_cast<std::int16_t>(rounded);
}

void Delay::SetGains(const DelayParameters& parameters) {
    float spread = parameters.spread;
    feedback_ = parameters.feedback * 0.97998046875F;
    base_ = feedback_ * (1.0F - spread);
    if (parameters.channels == 4 || parameters.channels == 6) {
        spread /= 2;
    }
    cross_ = spread * feedback_;
    lowpass_feedback_ = parameters.lowpass * 0.949951171875F;
    lowpass_gain_ = 1.0F - lowpass_feedback_;
}

void Delay::Initialize(const DelayParameters& parameters) {
    const double rate = std::floor(parameters.sample_rate);
    const auto most = static_cast<std::size_t>(std::max(0.0, 0.064 * rate * parameters.time_max));
    const auto wanted = static_cast<std::size_t>(
        std::max(0.0, static_cast<double>(parameters.time) * static_cast<double>(parameters.sample_rate) / 1000));
    for (std::size_t channel = 0; channel < kMaxChannels; ++channel) {
        lines_[channel].assign(std::max<std::size_t>(std::min(wanted, most), 1), 0.0F);
        positions_[channel] = 0;
        lowpass_[channel] = 0;
    }
    initialized_ = true;
    SetGains(parameters);
}

void Delay::Process(const DelayParameters& parameters, std::span<const std::span<const float>> inputs,
                    std::span<const std::span<float>> outputs) {
    const std::size_t channels = parameters.channels;
    const float b = base_;
    const float x = cross_;
    // matrix[j][c]: line j's output into channel c's input (yuzu's, by channel layout: front, centre,
    // LFE fed back on its own at the raw feedback gain, rear).
    std::array<std::array<float, kMaxChannels>, kMaxChannels> matrix{};
    if (channels == 1) {
        matrix[0][0] = feedback_;
    } else if (channels == 2) {
        matrix[0] = {b, x};
        matrix[1] = {x, b};
    } else if (channels == 4) {
        matrix[0] = {b, x, x, 0};
        matrix[1] = {x, b, 0, x};
        matrix[2] = {x, 0, b, x};
        matrix[3] = {0, x, x, b};
    } else if (channels == 6) {
        matrix[0] = {b, 0, x, 0, x, 0};
        matrix[1] = {0, b, x, 0, 0, x};
        matrix[2] = {x, x, b, 0, 0, 0};
        matrix[3] = {0, 0, 0, parameters.feedback, 0, 0};
        matrix[4] = {x, 0, 0, 0, b, x};
        matrix[5] = {0, x, 0, 0, x, b};
    }
    const std::size_t count = inputs.empty() ? 0 : inputs[0].size();
    std::array<float, kMaxChannels> in{};
    std::array<float, kMaxChannels> delayed{};
    for (std::size_t k = 0; k < count; ++k) {
        for (std::size_t c = 0; c < channels; ++c) {
            in[c] = inputs[c][k];
            delayed[c] = lines_[c][positions_[c]];
        }
        for (std::size_t c = 0; c < channels; ++c) {
            float fed = 0;
            for (std::size_t j = 0; j < channels; ++j) {
                fed += delayed[j] * matrix[j][c];
            }
            lowpass_[c] = ((in[c] * parameters.in_gain) + fed) * lowpass_gain_ + (lowpass_[c] * lowpass_feedback_);
            lines_[c][positions_[c]] = lowpass_[c];
            positions_[c] = (positions_[c] + 1) % lines_[c].size();
        }
        for (std::size_t c = 0; c < channels; ++c) {
            outputs[c][k] = (in[c] * parameters.dry) + (delayed[c] * parameters.wet);
        }
    }
}

namespace {

// What decays towards zero for ever stops there, far below what is heard, before it gets to the
// denormal numbers that processors take many times longer over.
template <class T>
T Settled(T value) {
    constexpr T kSilence = static_cast<T>(1e-12);
    return std::abs(value) < kSilence ? T{0} : value;
}

}  // namespace

void ApplyBiquad(std::span<float> samples, const Biquad& filter, BiquadHistory& history) {
    constexpr double kMin = std::numeric_limits<std::int32_t>::min();
    constexpr double kMax = std::numeric_limits<std::int32_t>::max();
    for (float& sample : samples) {
        const double in = sample;
        const double out =
            std::clamp((filter.b[0] * in) + (filter.b[1] * history.in[0]) + (filter.b[2] * history.in[1]) +
                           (filter.a[0] * history.out[0]) + (filter.a[1] * history.out[1]),
                       kMin, kMax);
        history.in = {in, history.in[0]};
        history.out = {Settled(out), history.out[0]};
        sample = static_cast<float>(out);
    }
}

namespace {

// The reverb's lines, in milliseconds, and gains by mode, as yuzu's audio_core has them.
constexpr std::array<float, Reverb::kLines> kFeedbackMost = {53.9532470703125F, 79.19256591796875F, 116.23876953125F,
                                                             170.61529541015625F};
constexpr std::array<float, Reverb::kLines> kAllPassMost = {7.0F, 9.0F, 13.0F, 17.0F};
// Each early mode's ten taps, and the late reverberation's start after them.
constexpr std::array<std::array<float, Reverb::kTaps + 1>, Reverb::kModes> kEarlyDelays = {{
    {0.0F, 3.5F, 2.799988F, 3.899963F, 2.699951F, 13.399963F, 7.899963F, 8.399963F, 9.899963F, 12.0F, 12.5F},
    {0.0F, 11.799988F, 5.5F, 11.199951F, 10.399963F, 38.099976F, 22.199951F, 29.599976F, 21.199951F, 24.799988F, 40.0F},
    {0.0F, 41.5F, 20.5F, 41.299988F, 0.0F, 29.5F, 33.799988F, 45.199951F, 46.799988F, 0.0F, 50.0F},
    {33.099976F, 43.299988F, 22.799988F, 37.899963F, 14.899963F, 35.299988F, 17.899963F, 34.199951F, 0.0F, 43.299988F,
     50.0F},
    {},
}};
constexpr std::array<std::array<float, Reverb::kTaps>, Reverb::kModes> kEarlyGains = {{
    {0.699951F, 0.679993F, 0.699951F, 0.679993F, 0.699951F, 0.679993F, 0.699951F, 0.679993F, 0.679993F, 0.679993F},
    {0.699951F, 0.679993F, 0.699951F, 0.679993F, 0.699951F, 0.679993F, 0.679993F, 0.679993F, 0.679993F, 0.679993F},
    {0.5F, 0.699951F, 0.699951F, 0.679993F, 0.5F, 0.679993F, 0.679993F, 0.699951F, 0.679993F, 0.0F},
    {0.929993F, 0.919983F, 0.869995F, 0.859985F, 0.939941F, 0.809998F, 0.799988F, 0.769958F, 0.759949F, 0.649963F},
    {},
}};
constexpr std::array<std::array<float, Reverb::kLines>, Reverb::kModes> kFeedbackDelays = {{
    {53.953247F, 79.192566F, 116.238770F, 130.615295F},
    {53.953247F, 79.192566F, 116.238770F, 170.615295F},
    {5.0F, 10.0F, 5.0F, 10.0F},
    {47.029968F, 71.0F, 103.0F, 170.0F},
    {53.953247F, 79.192566F, 116.238770F, 170.615295F},
}};
constexpr std::array<std::array<float, Reverb::kLines>, Reverb::kModes> kAllPassDelays = {{
    {7.0F, 9.0F, 13.0F, 17.0F},
    {7.0F, 9.0F, 13.0F, 17.0F},
    {1.0F, 1.0F, 1.0F, 1.0F},
    {7.0F, 7.0F, 13.0F, 9.0F},
    {7.0F, 9.0F, 13.0F, 17.0F},
}};
constexpr float kCentreDelay = 5.0F;
// The channel each early tap goes to.
constexpr std::array<std::uint8_t, Reverb::kTaps> kTapsOf2 = {0, 0, 1, 1, 0, 1, 0, 0, 1, 1};
constexpr std::array<std::uint8_t, Reverb::kTaps> kTapsOf4 = {0, 0, 1, 1, 0, 1, 2, 2, 3, 3};
constexpr std::array<std::uint8_t, Reverb::kTaps> kTapsOf6 = {0, 0, 1, 1, 2, 2, 4, 4, 5, 5};
constexpr std::size_t kCentre = 2;
constexpr std::size_t kLfe = 3;

// Whole samples of `milliseconds`, to the nearest.
std::size_t SamplesIn(float milliseconds, float rate) {
    return static_cast<std::size_t>(std::max(0.0, std::floor((double{milliseconds} * rate) + 0.5)));
}

}  // namespace

void Reverb::Line::Allocate(std::size_t count) {
    samples.assign(std::max<std::size_t>(count, 1), 0.0F);
    length = samples.size();
    next = 0;
}

void Reverb::Line::SetLength(std::size_t count) {
    length = std::clamp<std::size_t>(count, 1, samples.size());
    next = next < length ? next : 0;
}

void Reverb::Line::Write(float sample) {
    samples[next] = Settled(sample);
    next = next + 1 < length ? next + 1 : 0;
}

float Reverb::Line::Before(std::size_t ago) const {
    const std::size_t back = std::min(ago, length);
    return samples[next >= back ? next - back : next + length - back];
}

void Reverb::Set(const ReverbParameters& parameters) {
    const float rate = parameters.sample_rate;
    const auto& early = kEarlyDelays[std::min(parameters.early_mode, kModes - 1)];
    const auto& early_gains = kEarlyGains[std::min(parameters.early_mode, kModes - 1)];
    const auto& feedback = kFeedbackDelays[std::min(parameters.late_mode, kModes - 1)];
    const auto& all_pass = kAllPassDelays[std::min(parameters.late_mode, kModes - 1)];
    for (std::size_t i = 0; i < kTaps; ++i) {
        early_delays_[i] = SamplesIn(parameters.pre_delay + early[i], rate) + 1;
        early_gains_[i] = parameters.early_gain * early_gains[i];
    }
    if (parameters.channels == 2) {
        early_gains_[4] *= 0.5F;
        early_gains_[5] *= 0.5F;
    }
    late_delay_ = SamplesIn(parameters.pre_delay + early[kTaps], rate);
    all_pass_gain_ = 0.5999755859375F * (1.0F - parameters.colouration);
    for (std::size_t i = 0; i < kLines; ++i) {
        feedback_[i].SetLength(SamplesIn(feedback[i], rate));
        all_pass_[i].SetLength(SamplesIn(all_pass[i], rate));
        // Each time round a line loses its share of 60 dB (a gain of 10^-3) over the decay time; and
        // through a low-pass of one pole, what is over 5 kHz loses more, as if the decay time were
        // that of the high frequencies.
        const double round = static_cast<double>(feedback_[i].length + all_pass_[i].length) / rate / 1000;  // seconds
        const double exponent = -3 * round / parameters.decay_time;
        const auto power_of_10 = [](double value) {
            return value >= 0 ? 1.0 : (value <= -5.3 ? 0.0 : std::pow(10.0, value));
        };
        double pole = 0;
        if (parameters.high_frequency_decay_ratio <= 0.99493408203125F) {
            // The pole that leaves `power` of a 5 kHz wave's: (1 - p)² / (1 - 2 p cos w + p²) = power.
            const double power = power_of_10(2 * exponent * ((1.0 / parameters.high_frequency_decay_ratio) - 1));
            const double lost = 1 - power;
            if (lost > 1e-9) {
                const double g = 2 - (2 * power * std::cos(2 * std::numbers::pi * 5 / rate));
                pole = (g - std::sqrt(std::max(0.0, (g * g) - (4 * lost * lost)))) / (2 * lost);
            }
        }
        lowpass_[i] = static_cast<float>(pole);
        gains_[i] = static_cast<float>(power_of_10(exponent) * (1 - pole) * 0.70709228515625);
        filtered_[i] = 0;
    }
}

void Reverb::Initialize(const ReverbParameters& parameters, bool long_pre_delay) {
    const float rate = parameters.sample_rate;
    for (std::size_t i = 0; i < kLines; ++i) {
        feedback_[i].Allocate(SamplesIn(kFeedbackMost[i], rate));
        all_pass_[i].Allocate(SamplesIn(kAllPassMost[i], rate));
    }
    pre_delay_.Allocate(SamplesIn(long_pre_delay ? 350.0F : 150.0F, rate));
    centre_.Allocate(SamplesIn(kCentreDelay, rate));
    initialized_ = true;
    Set(parameters);
}

void Reverb::Process(const ReverbParameters& parameters, std::span<const std::span<const float>> inputs,
                     std::span<const std::span<float>> outputs) {
    const std::size_t channels = parameters.channels;
    constexpr std::array<std::uint8_t, kTaps> kTapsOf1{};
    const auto& tap_channel =
        channels == 6 ? kTapsOf6 : (channels == 4 ? kTapsOf4 : (channels == 2 ? kTapsOf2 : kTapsOf1));
    const std::size_t count = inputs.empty() ? 0 : inputs[0].size();
    for (std::size_t k = 0; k < count; ++k) {
        std::array<float, kMaxChannels> wet{};
        for (std::size_t tap = 0; tap < kTaps; ++tap) {
            const float sample = pre_delay_.Before(early_delays_[tap]) * early_gains_[tap];
            wet[tap_channel[tap]] += sample;
            if (channels == 6) {
                wet[kLfe] += sample * 0.2F;
            }
        }
        float sum = 0;
        for (std::size_t c = 0; c < channels; ++c) {
            sum += inputs[c][k];
        }
        pre_delay_.Write(sum * parameters.base_gain);
        const float late = pre_delay_.Before(late_delay_ + 1) * parameters.late_gain;

        std::array<float, kLines>& f = filtered_;
        for (std::size_t i = 0; i < kLines; ++i) {
            f[i] = Settled((f[i] * lowpass_[i]) + (feedback_[i].Read() * gains_[i]));
        }
        const std::array<float, kLines> mixed = {f[2] + f[1] + late, -f[0] - f[3] + late, f[0] - f[3] + late,
                                                 f[1] - f[2] + late};
        std::array<float, kLines> out{};
        for (std::size_t i = 0; i < kLines; ++i) {
            const float before = all_pass_[i].Read();
            const float sample = mixed[i] - (before * all_pass_gain_);
            all_pass_[i].Write(sample);
            out[i] = before + (sample * all_pass_gain_);
            feedback_[i].Write(out[i]);
        }
        if (channels == 6) {
            wet[0] += out[0];
            wet[1] += out[1];
            wet[kCentre] += centre_.Read();
            centre_.Write((out[2] - out[3]) * 0.5F);
            wet[kLfe] += out[3];
            wet[4] += out[2];
            wet[5] += out[3];
        } else {
            for (std::size_t c = 0; c < channels; ++c) {
                wet[c] += out[c];
            }
        }
        for (std::size_t c = 0; c < channels; ++c) {
            outputs[c][k] = (inputs[c][k] * parameters.dry) + (wet[c] * parameters.wet);
        }
    }
}

}  // namespace biwa::rt::audio
