// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/window/audio.h"

#include <SDL.h>

#include <cstdint>
#include <memory>
#include <span>

namespace biwa::window {
namespace {

constexpr std::uint32_t kSampleBytes = AudioDevice::kChannels * sizeof(std::int16_t);

}  // namespace

Result<std::unique_ptr<AudioDevice>> AudioDevice::Open() {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        return Failf(Errc::kUnsupported, "no audio output: {}", SDL_GetError());
    }
    SDL_AudioSpec wanted{};
    wanted.freq = static_cast<int>(kRate);
    wanted.format = AUDIO_S16SYS;
    wanted.channels = static_cast<std::uint8_t>(kChannels);
    wanted.samples = 512;  // the device's buffer, about 11 ms
    SDL_AudioSpec got{};
    const SDL_AudioDeviceID id = SDL_OpenAudioDevice(nullptr, 0, &wanted, &got, 0);
    if (id == 0) {
        auto failed = Failf(Errc::kUnsupported, "no audio output: {}", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return failed;
    }
    SDL_PauseAudioDevice(id, 0);
    return std::unique_ptr<AudioDevice>(new AudioDevice(id));
}

AudioDevice::~AudioDevice() {
    SDL_CloseAudioDevice(id_);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

void AudioDevice::Queue(std::span<const std::int16_t> samples) {
    const auto bytes = static_cast<std::uint32_t>(samples.size_bytes());
    if (SDL_GetQueuedAudioSize(id_) + bytes > kMaxQueued * kSampleBytes) {
        dropped_.fetch_add(samples.size() / kChannels, std::memory_order_relaxed);
        return;
    }
    SDL_QueueAudio(id_, samples.data(), bytes);
}

std::uint32_t AudioDevice::queued() const { return SDL_GetQueuedAudioSize(id_) / kSampleBytes; }

std::uint64_t AudioDevice::dropped() const { return dropped_.load(std::memory_order_relaxed); }

}  // namespace biwa::window
