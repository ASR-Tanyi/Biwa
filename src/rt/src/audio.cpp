// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/audio.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <utility>

#include "biwa/core/error.h"

namespace biwa::rt {
namespace {

std::mutex g_mutex;
AudioOutput* g_output = nullptr;  // guarded by g_mutex

constexpr std::uint32_t kBytesPerSample = 2;
constexpr std::uint32_t kHeaderSize = 44;

// The WAV header of `data` bytes of samples: RIFF, a PCM format chunk, the data chunk.
std::array<std::byte, kHeaderSize> WavHeader(std::uint32_t data) {
    std::array<std::byte, kHeaderSize> header{};
    std::size_t at = 0;
    const auto put = [&](const auto& value) {
        std::memcpy(header.data() + at, &value, sizeof value);
        at += sizeof value;
    };
    const auto tag = [&](const char (&text)[5]) {
        std::memcpy(header.data() + at, text, 4);
        at += 4;
    };
    tag("RIFF");
    put(std::uint32_t{kHeaderSize - 8 + data});
    tag("WAVE");
    tag("fmt ");
    put(std::uint32_t{16});
    put(std::uint16_t{1});  // PCM
    put(static_cast<std::uint16_t>(kAudioChannels));
    put(kAudioSampleRate);
    put(std::uint32_t{kAudioSampleRate * kAudioChannels * kBytesPerSample});
    put(static_cast<std::uint16_t>(kAudioChannels * kBytesPerSample));
    put(static_cast<std::uint16_t>(kBytesPerSample * 8));
    tag("data");
    put(data);
    return header;
}

}  // namespace

void InstallAudioOutput(AudioOutput* output) {
    const std::scoped_lock lock(g_mutex);
    g_output = output;
}

void WriteAudio(std::span<const std::int16_t> frames) {
    const std::scoped_lock lock(g_mutex);
    if (g_output != nullptr) {
        g_output->Write(frames);
    }
}

Result<std::unique_ptr<WavFile>> WavFile::Create(const std::filesystem::path& path) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    const std::array<std::byte, kHeaderSize> header = WavHeader(0);
    file.write(reinterpret_cast<const char*>(header.data()), header.size());
    file.flush();
    if (!file) {
        return Failf(Errc::kIo, "cannot write the audio dump {}", path.string());
    }
    return std::unique_ptr<WavFile>(new WavFile(std::move(file)));
}

void WavFile::Write(std::span<const std::int16_t> frames) {
    file_.seekp(0, std::ios::end);
    file_.write(reinterpret_cast<const char*>(frames.data()), static_cast<std::streamsize>(frames.size_bytes()));
    data_ += static_cast<std::uint32_t>(frames.size_bytes());
    const std::array<std::byte, kHeaderSize> header = WavHeader(data_);
    file_.seekp(0);
    file_.write(reinterpret_cast<const char*>(header.data()), header.size());
    file_.flush();
}

}  // namespace biwa::rt
