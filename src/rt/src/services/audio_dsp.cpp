// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "audio_dsp.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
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

}  // namespace biwa::rt::audio
