// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/audio.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "services/audio_dsp.h"

namespace biwa::rt {
namespace {

std::mutex g_mutex;
AudioOutput* g_output = nullptr;  // guarded by g_mutex

// The audio clock. Adding and removing sources one at a time (g_sources_changing) starts and stops
// its thread; g_clock_mutex guards the sources and is held while they render a frame.
std::mutex g_sources_changing;
std::mutex g_clock_mutex;
std::condition_variable g_clock_wake;
std::vector<AudioSource*> g_sources;
std::atomic<std::uint64_t> g_frames_rendered = 0;
bool g_clock_stopping = false;
std::thread g_clock;

// Stops the clock at exit if sources are left (a run that ends without closing them).
struct ClockAtExit {
    ClockAtExit() = default;
    ClockAtExit(const ClockAtExit&) = delete;
    ClockAtExit& operator=(const ClockAtExit&) = delete;
    ClockAtExit(ClockAtExit&&) = delete;
    ClockAtExit& operator=(ClockAtExit&&) = delete;
    ~ClockAtExit() {
        {
            const std::scoped_lock lock(g_clock_mutex);
            g_clock_stopping = true;
        }
        g_clock_wake.notify_all();
        if (g_clock.joinable()) {
            g_clock.join();
        }
    }
} g_clock_at_exit;

void Clock() {
    constexpr auto kFrame =
        std::chrono::nanoseconds(std::uint64_t{kAudioFrameSamples} * 1'000'000'000 / kAudioSampleRate);
    auto next = std::chrono::steady_clock::now() + kFrame;
    std::vector<float> mix(std::size_t{kAudioFrameSamples} * kAudioChannels);
    std::vector<std::int16_t> pcm(mix.size());
    std::vector<std::function<void()>> after;
    std::unique_lock lock(g_clock_mutex);
    while (true) {
        g_clock_wake.wait_until(lock, next, [] { return g_clock_stopping; });
        if (g_clock_stopping) {
            return;
        }
        next += kFrame;
        g_frames_rendered.fetch_add(1, std::memory_order_relaxed);
        std::ranges::fill(mix, 0.0F);
        bool output = false;
        for (AudioSource* source : g_sources) {
            AudioFrame frame = source->RenderAudioFrame(mix);
            output = output || frame.output;
            if (frame.after) {
                after.push_back(std::move(frame.after));
            }
        }
        lock.unlock();
        if (output) {
            std::ranges::transform(mix, pcm.begin(), audio::ToPcm16);
            WriteAudio(pcm);
        }
        for (const std::function<void()>& done : after) {
            done();
        }
        after.clear();
        lock.lock();
    }
}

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

std::uint64_t AudioFramesRendered() { return g_frames_rendered.load(std::memory_order_relaxed); }

void AddAudioSource(AudioSource* source) {
    const std::scoped_lock changing(g_sources_changing);
    {
        const std::scoped_lock lock(g_clock_mutex);
        g_sources.push_back(source);
        g_clock_stopping = false;
    }
    if (!g_clock.joinable()) {
        g_clock = std::thread(Clock);
    }
}

void RemoveAudioSource(AudioSource* source) {
    const std::scoped_lock changing(g_sources_changing);
    bool last = false;
    {
        const std::scoped_lock lock(g_clock_mutex);
        std::erase(g_sources, source);
        last = g_sources.empty();
        g_clock_stopping = last;
    }
    if (last && g_clock.joinable()) {
        g_clock_wake.notify_all();
        g_clock.join();
    }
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
