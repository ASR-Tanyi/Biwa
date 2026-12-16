// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// audout:u, plain PCM output streams (docs/design/08-audio-input-media.md, "Other audio
// services"): one output, "DeviceOut", at 48 kHz, of 16-bit samples in 2 or 6 channels. An audio
// out plays the buffers appended to it in order, an audio frame (240 samples) each audio frame on
// the audio clock (biwa/rt/audio.h) while it is started, 6 channels down-mixed to stereo, scaled by
// its volume; each buffer, once played, is released (its tag the game gave reported by
// GetReleasedAudioOutBuffers) and the buffer event signalled. A started audio out with nothing
// queued plays silence.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "audio_dsp.h"
#include "biwa/a64/a64_sem.h"
#include "biwa/rt/audio.h"
#include "biwa/rt/kernel.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

constexpr std::string_view kDeviceName = "DeviceOut";
constexpr std::size_t kNameSize = 0x100;
constexpr std::size_t kMaxBuffers = 32;  // appended and not yet released
constexpr std::uint32_t kSampleFormatPcm16 = 2;
constexpr std::uint32_t kStarted = 0;  // states
constexpr std::uint32_t kStopped = 1;

// AudioOutBuffer as the game appends it: where its samples are and how many bytes of them (its
// first and last fields, the next buffer and the data's offset, are not used).
struct AppendedBuffer {
    std::uint64_t next;
    std::uint64_t samples;
    std::uint64_t capacity;
    std::uint64_t size;
    std::uint64_t offset;
};
static_assert(sizeof(AppendedBuffer) == 0x28);

struct QueuedBuffer {
    std::uint64_t tag = 0;      // the game's: the address of its AudioOutBuffer
    std::uint64_t samples = 0;  // the guest address of its samples
    std::uint64_t count = 0;    // samples (of every channel) it holds
    std::uint64_t played = 0;
};

class AudioOut final : public ServiceObject, public AudioSource {
   public:
    AudioOut(Kernel& kernel, std::uint32_t channels) : kernel_(kernel), channels_(channels) {}
    ~AudioOut() override {
        if (on_clock_) {
            RemoveAudioSource(this);
        }
    }
    AudioOut(const AudioOut&) = delete;
    AudioOut& operator=(const AudioOut&) = delete;
    AudioOut(AudioOut&&) = delete;
    AudioOut& operator=(AudioOut&&) = delete;

    [[nodiscard]] std::string_view Name() const override { return "audout:u IAudioOut"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0: {  // GetAudioOutState -> u32: 0 started, 1 stopped
                const std::scoped_lock lock(mutex_);
                ctx.Out(0, started_ ? kStarted : kStopped);
                return;
            }
            case 1:  // Start
                Start();
                return;
            case 2: {  // Stop: playing ends; what is queued stays, for the next Start
                const std::scoped_lock lock(mutex_);
                started_ = false;
                return;
            }
            case 3:  // AppendAudioOutBuffer(u64 tag), the AudioOutBuffer in a send buffer
                Append(ctx, ctx.Send(0));
                return;
            case 7:  // AppendAudioOutBufferAuto
                Append(ctx, ctx.InAutoSelect(0));
                return;
            case 4:  // RegisterBufferEvent -> the event signalled when a buffer is released
                ctx.OutCopyHandle(event_->readable);
                return;
            case 5:  // GetReleasedAudioOutBuffers, the tags into a receive buffer -> u32 count
                Released(ctx, ctx.Receive(0));
                return;
            case 8:  // GetReleasedAudioOutBuffersAuto
                Released(ctx, ctx.OutAutoSelect(0));
                return;
            case 6: {  // ContainsAudioOutBuffer(u64 tag) -> bool: queued, not yet released
                const auto tag = ctx.In<std::uint64_t>(0);
                const std::scoped_lock lock(mutex_);
                const bool queued = std::ranges::any_of(queued_, [&](const QueuedBuffer& b) { return b.tag == tag; });
                ctx.Out(0, static_cast<std::uint8_t>(queued ? 1 : 0));
                return;
            }
            case 9: {  // GetAudioOutBufferCount -> u32: those appended and not yet released
                const std::scoped_lock lock(mutex_);
                ctx.Out(0, static_cast<std::uint32_t>(queued_.size()));
                return;
            }
            case 10: {  // GetAudioOutPlayedSampleCount -> u64
                const std::scoped_lock lock(mutex_);
                ctx.Out(0, played_);
                return;
            }
            case 11: {  // FlushAudioOutBuffers -> bool: whether any was queued; all are released
                bool any = false;
                {
                    const std::scoped_lock lock(mutex_);
                    any = !queued_.empty();
                    for (const QueuedBuffer& buffer : queued_) {
                        released_.push_back(buffer.tag);
                    }
                    queued_.clear();
                }
                if (any) {
                    ctx.kernel().Signal(*event_);
                }
                ctx.Out(0, static_cast<std::uint8_t>(any ? 1 : 0));
                return;
            }
            case 12: {  // SetAudioOutVolume(f32)
                const std::scoped_lock lock(mutex_);
                volume_ = ctx.In<float>(0);
                return;
            }
            case 13: {  // GetAudioOutVolume -> f32
                const std::scoped_lock lock(mutex_);
                ctx.Out(0, volume_);
                return;
            }
            default:
                ctx.NotImplemented(Name());
        }
    }

    AudioFrame RenderAudioFrame(std::span<float> mix) override {
        const std::scoped_lock lock(mutex_);
        if (!started_) {
            return {};
        }
        bool released = false;
        std::array<float, 6> sample{};
        for (std::size_t k = 0; k < mix.size() / kAudioChannels; ++k) {
            while (!queued_.empty() && queued_.front().played == queued_.front().count) {
                released_.push_back(queued_.front().tag);
                queued_.pop_front();
                released = true;
            }
            if (queued_.empty()) {
                break;  // the rest of the frame is silent
            }
            QueuedBuffer& buffer = queued_.front();
            const auto* from = static_cast<const std::int16_t*>(sem_host(buffer.samples)) + buffer.played;
            for (std::uint32_t c = 0; c < channels_; ++c) {
                std::int16_t value = 0;
                std::memcpy(&value, from + c, sizeof value);
                sample[c] = static_cast<float>(value);
            }
            buffer.played += channels_;
            ++played_;
            audio::Stereo out{.left = sample[0], .right = sample[1]};
            if (channels_ == 6) {
                out = audio::Downmix(sample, audio::kDownmixCoefficients);
            }
            mix[k * 2] += out.left * volume_;
            mix[(k * 2) + 1] += out.right * volume_;
        }
        while (!queued_.empty() && queued_.front().played == queued_.front().count) {
            released_.push_back(queued_.front().tag);
            queued_.pop_front();
            released = true;
        }
        AudioFrame frame{.output = true, .after = {}};
        if (released) {
            frame.after = [&kernel = kernel_, event = event_] { kernel.Signal(*event); };
        }
        return frame;
    }

   private:
    void Start() {
        {
            const std::scoped_lock lock(mutex_);
            started_ = true;
            if (on_clock_) {
                return;
            }
            on_clock_ = true;
        }
        AddAudioSource(this);
    }

    void Append(IpcContext& ctx, const GuestBuffer& in) {
        const auto tag = ctx.In<std::uint64_t>(0);
        const std::vector<std::byte> bytes = ctx.Read(in);
        if (bytes.size() < sizeof(AppendedBuffer)) {
            StopRequest(std::format("audout:u AppendAudioOutBuffer: an AudioOutBuffer of {:#x} bytes", bytes.size()));
        }
        AppendedBuffer appended{};
        std::memcpy(&appended, bytes.data(), sizeof appended);
        const std::uint64_t frame_bytes = std::uint64_t{channels_} * sizeof(std::int16_t);
        if (appended.size > appended.capacity || appended.size % frame_bytes != 0 ||
            (appended.size != 0 && appended.samples == 0)) {
            StopRequest(
                std::format("audout:u AppendAudioOutBuffer: {:#x} bytes of samples at {:#x} in {:#x}, {} channels",
                            appended.size, appended.samples, appended.capacity, channels_));
        }
        const std::scoped_lock lock(mutex_);
        if (queued_.size() >= kMaxBuffers) {
            StopRequest(std::format("audout:u AppendAudioOutBuffer: more than {} buffers queued", kMaxBuffers));
        }
        queued_.push_back({.tag = tag, .samples = appended.samples, .count = appended.size / sizeof(std::int16_t)});
    }

    // As many released tags as the buffer holds, oldest first.
    void Released(IpcContext& ctx, const GuestBuffer& out) {
        const std::scoped_lock lock(mutex_);
        const std::size_t count = std::min<std::size_t>(released_.size(), out.size / sizeof(std::uint64_t));
        std::vector<std::byte> bytes(count * sizeof(std::uint64_t));
        for (std::size_t i = 0; i < count; ++i) {
            std::memcpy(bytes.data() + (i * sizeof(std::uint64_t)), &released_[i], sizeof(std::uint64_t));
        }
        released_.erase(released_.begin(), released_.begin() + static_cast<std::ptrdiff_t>(count));
        IpcContext::Write(out, bytes);
        ctx.Out(0, static_cast<std::uint32_t>(count));
    }

    Kernel& kernel_;
    const std::uint32_t channels_;
    const std::shared_ptr<Event> event_ = std::make_shared<Event>();

    std::mutex mutex_;  // guards the fields below; the audio clock takes it for each frame
    bool on_clock_ = false;
    bool started_ = false;
    float volume_ = 1.0F;
    std::uint64_t played_ = 0;  // samples (of all channels at once) played
    std::deque<QueuedBuffer> queued_;
    std::deque<std::uint64_t> released_;
};

// A name the game passes: "DeviceOut" or empty (the default); stops for another.
void CheckName(const IpcContext& ctx, const GuestBuffer& in, std::string_view command) {
    const std::vector<std::byte> bytes = ctx.Read(in);
    std::string name(reinterpret_cast<const char*>(bytes.data()), std::min(bytes.size(), kNameSize));
    name.resize(std::strlen(name.c_str()));
    if (!name.empty() && name != kDeviceName) {
        StopRequest(std::format("audout:u {}: the output \"{}\"", command, name));
    }
}

std::vector<std::byte> NameBytes() {
    std::vector<std::byte> bytes(kNameSize);
    std::memcpy(bytes.data(), kDeviceName.data(), kDeviceName.size());
    return bytes;
}

class AudioOutManager final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "audout:u"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // ListAudioOuts, the names into a receive buffer -> u32 count
                List(ctx, ctx.Receive(0));
                return;
            case 2:  // ListAudioOutsAuto
                List(ctx, ctx.OutAutoSelect(0));
                return;
            case 1:  // OpenAudioOut(AudioOutParameter, u64 ARUID), the pid, the process copied, the name in a
                     // send buffer -> its name into a receive buffer, AudioOutParameterInternal, IAudioOut
                Open(ctx, ctx.Send(0), ctx.Receive(0), "OpenAudioOut");
                return;
            case 3:  // OpenAudioOutAuto
                Open(ctx, ctx.InAutoSelect(0), ctx.OutAutoSelect(0), "OpenAudioOutAuto");
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    static void List(IpcContext& ctx, const GuestBuffer& out) {
        const std::uint32_t count = out.size >= kNameSize ? 1 : 0;
        if (count != 0) {
            IpcContext::Write(out, NameBytes());
        }
        ctx.Out(0, count);
    }

    // 48 kHz (0: the default); 1 or 2 channels play as 2 (0: the default), 6 as 6.
    static void Open(IpcContext& ctx, const GuestBuffer& in, const GuestBuffer& out, std::string_view command) {
        CheckName(ctx, in, command);
        const auto sample_rate = ctx.In<std::uint32_t>(0);
        const auto requested = ctx.In<std::uint16_t>(4);
        if ((sample_rate != 0 && sample_rate != kAudioSampleRate) || (requested > 2 && requested != 6)) {
            StopRequest(std::format("audout:u {}: {} Hz, {} channels", command, sample_rate, requested));
        }
        const std::uint32_t channels = requested == 6 ? 6 : 2;
        IpcContext::Write(out, NameBytes());
        ctx.Out(0, kAudioSampleRate);
        ctx.Out(4, channels);
        ctx.Out(8, kSampleFormatPcm16);
        ctx.Out(12, kStopped);
        ctx.OutObject(std::make_shared<AudioOut>(ctx.kernel(), channels));
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeAudioOutManager() { return std::make_shared<AudioOutManager>(); }

}  // namespace biwa::rt::services
