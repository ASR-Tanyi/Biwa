// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

// The game's audio on the host (docs/design/08-audio-input-media.md): the audio clock, which every
// audio frame (5 ms, 240 samples at 48 kHz) has each audio source (an audio renderer, an audio
// out) render its part and sums them, and the output their sum goes to, as 48 kHz stereo 16-bit
// PCM, left then right.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <span>
#include <utility>

#include "biwa/core/error.h"

namespace biwa::rt {

inline constexpr std::uint32_t kAudioSampleRate = 48000;
inline constexpr std::uint32_t kAudioChannels = 2;
inline constexpr std::uint32_t kAudioFrameSamples = 240;  // an audio frame's, 5 ms

// What a source did in an audio frame: whether it output anything (a frame that no source outputs
// is not written), and what to do once the frame is done, outside the clock's lock (signal an
// event: the kernel's lock is never taken inside the clock's).
struct AudioFrame {
    bool output = false;
    std::function<void()> after;
};

class AudioSource {
   public:
    AudioSource() = default;
    virtual ~AudioSource() = default;
    AudioSource(const AudioSource&) = delete;
    AudioSource& operator=(const AudioSource&) = delete;
    AudioSource(AudioSource&&) = delete;
    AudioSource& operator=(AudioSource&&) = delete;

    // This frame: kAudioFrameSamples stereo samples (left, right) added into `mix`, on the clock's
    // thread.
    virtual AudioFrame RenderAudioFrame(std::span<float> mix) = 0;
};

// The audio clock runs while it has sources: from the first added, each audio frame every source
// renders, in the order added, and the sum goes to the installed output, frames behind time
// rendered at once. A source removed renders no more frames once this returns.
void AddAudioSource(AudioSource* source);
void RemoveAudioSource(AudioSource* source);
// The audio frames the clock has rendered so far, for a run's statistics.
std::uint64_t AudioFramesRendered();

class AudioOutput {
   public:
    AudioOutput() = default;
    virtual ~AudioOutput() = default;
    AudioOutput(const AudioOutput&) = delete;
    AudioOutput& operator=(const AudioOutput&) = delete;
    AudioOutput(AudioOutput&&) = delete;
    AudioOutput& operator=(AudioOutput&&) = delete;

    // Interleaved samples, left then right.
    virtual void Write(std::span<const std::int16_t> frames) = 0;
};

// The output the renderer writes to (none: nullptr, what is mixed goes nowhere). Each write and
// installation is under one lock, so an output can be removed while the renderer runs.
void InstallAudioOutput(AudioOutput* output);
void WriteAudio(std::span<const std::int16_t> frames);

// A WAV file of the output (48 kHz, stereo, 16-bit), its header's sizes kept up to date after each
// write, so a run that is killed leaves a whole file.
class WavFile final : public AudioOutput {
   public:
    static Result<std::unique_ptr<WavFile>> Create(const std::filesystem::path& path);
    void Write(std::span<const std::int16_t> frames) override;

   private:
    explicit WavFile(std::ofstream file) : file_(std::move(file)) {}
    std::ofstream file_;
    std::uint32_t data_ = 0;  // bytes of samples so far
};

}  // namespace biwa::rt
