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

}  // namespace biwa::rt::audio
