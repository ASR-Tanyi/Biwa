// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

// Where the audio renderer's device sinks send what they mix (docs/design/08-audio-input-media.md):
// frames of 48 kHz stereo 16-bit PCM, left then right, an audio frame (5 ms) at a time.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <utility>

#include "biwa/core/error.h"

namespace biwa::rt {

inline constexpr std::uint32_t kAudioSampleRate = 48000;
inline constexpr std::uint32_t kAudioChannels = 2;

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
