// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>

#include "biwa/core/error.h"

// The host's audio device (SDL 2's default output: WASAPI on Windows), which plays what the
// game's audio renderer outputs (docs/design/08-audio-input-media.md).

namespace biwa::window {

class AudioDevice {
   public:
    // What it is given: 48 kHz, stereo, 16-bit (SDL converts it to what the device runs at).
    static constexpr std::uint32_t kRate = 48000;
    static constexpr std::uint32_t kChannels = 2;
    // The most samples (stereo pairs) it keeps waiting, about 85 ms: what comes while the device
    // is that far behind (the game's clock ahead of the device's) is dropped, so the delay before a
    // sound is heard stays below it.
    static constexpr std::uint32_t kMaxQueued = 4096;

    // Opens the host's default output and starts playing (silence until something is queued).
    // Errc::kUnsupported when the host has none.
    static Result<std::unique_ptr<AudioDevice>> Open();
    ~AudioDevice();
    AudioDevice(const AudioDevice&) = delete;
    AudioDevice& operator=(const AudioDevice&) = delete;
    AudioDevice(AudioDevice&&) = delete;
    AudioDevice& operator=(AudioDevice&&) = delete;

    // Interleaved samples, left then right, to play after those queued before; dropped whole if
    // they would make more than kMaxQueued wait. From any thread.
    void Queue(std::span<const std::int16_t> samples);
    // The samples waiting to be played now, and those dropped so far.
    [[nodiscard]] std::uint32_t queued() const;
    [[nodiscard]] std::uint64_t dropped() const;

   private:
    explicit AudioDevice(std::uint32_t id) : id_(id) {}
    std::uint32_t id_;
    std::atomic<std::uint64_t> dropped_ = 0;
};

}  // namespace biwa::window
