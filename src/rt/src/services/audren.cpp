// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// audren:u, the audio renderer (docs/design/08-audio-input-media.md, "Audio renderer"), silent for
// now: it takes the game's updates as the console's renderer does and answers them as it would
// (memory pools attached and detached, effects' and sinks' states, no errors, the frames rendered),
// and while it is started it renders a frame each audio frame (5 ms at 240 samples of 48 kHz)
// without mixing anything: the voices that play go through their wave buffers as fast as they
// would be heard, so the counts the game reads (samples played, wave buffers consumed) move as on
// the console, and the renderer's event is signalled after each frame. Its update's layout is
// checked against the game's revision; a section of a size Biwa does not know stops. Its audio
// devices are the console's outputs, the TV's the active one.

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "biwa/rt/kernel.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

template <class T>
T Get(std::span<const std::byte> bytes, std::size_t offset) {
    T value{};
    std::memcpy(&value, bytes.data() + offset, sizeof value);
    return value;
}
template <class T>
void Put(std::span<std::byte> bytes, std::size_t offset, const T& value) {
    std::memcpy(bytes.data() + offset, &value, sizeof value);
}

// AudioRendererParameterInternal (0x34 bytes), as the game's SDK fills it.
struct RendererParameter {
    std::uint32_t sample_rate = 0;
    std::uint32_t sample_count = 0;  // per audio frame
    std::uint32_t mixes = 0;         // mix buffers
    std::uint32_t sub_mixes = 0;
    std::uint32_t voices = 0;
    std::uint32_t sinks = 0;
    std::uint32_t effects = 0;
    std::uint32_t performance_frames = 0;
    std::uint8_t voice_drop_enabled = 0;
    std::uint8_t unknown21 = 0;
    std::uint8_t rendering_device = 0;
    std::uint8_t execution_mode = 0;  // 0 auto: the renderer renders on its own; 1 manual
    std::uint32_t splitters = 0;
    std::int32_t splitter_destinations = 0;
    std::uint32_t external_context_size = 0;
    std::uint32_t revision = 0;  // "REV" and the revision's digit, from '0'
};
static_assert(sizeof(RendererParameter) == 0x34);

// The revisions Biwa takes, each laid out as below: 1 to 11, and 15, which a retail game uses; 12 to
// 14 stop until a game shows what they change. Features come in at a revision: the splitters at 2,
// the frames-elapsed output at 5, the mixes' dirty-only update at 7, effects' second version (a
// result state in their output) at 9, voices' float biquad coefficients by 15.
constexpr std::uint32_t kMaxRevision = 15;
constexpr bool KnownRevision(std::uint32_t revision) {
    return (revision >= 1 && revision <= 11) || revision == kMaxRevision;
}
constexpr std::uint32_t kRevisionMagic = 0x30564552;  // "REV0"
std::uint32_t RevisionNumber(std::uint32_t revision) {
    return revision >= 0x100 ? (revision - kRevisionMagic) >> 24 : revision;
}

// Biwa's choice: the renderer keeps its state in its own memory, so the work buffer the game lends
// it is a page, which the SDK's transfer memory needs to be.
constexpr std::uint64_t kWorkBufferSize = 0x1000;
constexpr std::uint32_t kWaveBuffers = 4;
constexpr std::uint32_t kMaxChannels = 6;

// The update's sections: what the game sends of each, per item, and what the renderer answers.
constexpr std::size_t kHeaderSize = 0x40;
constexpr std::size_t kBehaviorIn = 0x10;
constexpr std::size_t kBehaviorOut = 0xB0;  // up to 10 errors and their count
constexpr std::size_t kPoolIn = 0x20;
constexpr std::size_t kPoolOut = 0x10;
constexpr std::size_t kChannelResourceIn = 0x70;
// A voice: up to revision 11, its biquad filters' coefficients are fixed-point (0x170 bytes); at
// revision 15 they are floats, 0x18 bytes more, and what follows them moves by as much.
constexpr std::size_t kVoiceIn = 0x170;
constexpr std::size_t kVoiceInFloatBiquads = 0x188;
constexpr std::size_t kVoiceOut = 0x10;
constexpr std::size_t kEffectIn = 0xC0;
constexpr std::size_t kEffectOut = 0x10;
constexpr std::size_t kEffectOutWithResult = 0x90;  // revision 9 on
constexpr std::size_t kMixIn = 0x930;
constexpr std::size_t kMixDirtyHeader = 0x20;  // revision 7 on: the count of mixes that follow
constexpr std::size_t kSinkIn = 0x140;
constexpr std::size_t kSinkOut = 0x20;
constexpr std::size_t kPerformanceIn = 0x10;
constexpr std::size_t kPerformanceOut = 0x10;
constexpr std::size_t kRenderInfoOut = 0x10;  // revision 5 on: the frames rendered

// The update's header: the revision, the sections' sizes in their order, the total size.
struct UpdateHeader {
    std::uint32_t revision = 0;
    std::uint32_t behavior = 0;
    std::uint32_t memory_pools = 0;
    std::uint32_t voices = 0;
    std::uint32_t channel_resources = 0;
    std::uint32_t effects = 0;
    std::uint32_t mixes = 0;
    std::uint32_t sinks = 0;
    std::uint32_t performance = 0;
    std::uint32_t unknown24 = 0;
    std::uint32_t render_info = 0;
    std::array<std::uint32_t, 4> unknown2c{};
    std::uint32_t size = 0;
};
static_assert(sizeof(UpdateHeader) == kHeaderSize);

// MemoryPoolInfo's states.
constexpr std::uint32_t kPoolRequestDetach = 2;
constexpr std::uint32_t kPoolDetached = 3;
constexpr std::uint32_t kPoolRequestAttach = 4;
constexpr std::uint32_t kPoolAttached = 5;
// A voice's play state as the game sets it, and as the renderer keeps it.
enum : std::uint8_t { kPlayStarted = 0, kPlayStopped = 1, kPlayPaused = 2 };
enum class Play : std::uint8_t { kStarted, kStopped, kRequestStop, kPaused };
// Effects: the type Invalid, the usage the renderer keeps, and the state it reports.
enum class Usage : std::uint8_t { kInvalid, kNew, kEnabled, kDisabled };
enum : std::uint8_t { kEffectUsed = 3, kEffectRemoved = 4 };
// Sinks' types.
enum : std::uint8_t { kSinkInvalid = 0, kSinkDevice = 1, kSinkCircularBuffer = 2 };

struct Pool {
    std::uint64_t address = 0;
    std::uint64_t size = 0;
};

struct WaveBuffer {
    std::int32_t start = 0;  // in samples
    std::int32_t end = 0;
    bool loop = false;
    bool stream_ended = false;
    bool sent = true;  // handed to the renderer's frames
    std::int32_t loop_count = 0;
    std::uint32_t loop_start = 0;
    std::uint32_t loop_end = 0;
};

// A voice as the game set it last.
struct Voice {
    bool is_new = false;  // until the next frame
    Play play = Play::kStopped;
    std::uint32_t sample_rate = 0;
    float pitch = 1.0F;
    std::uint32_t channel_count = 0;
    std::uint32_t resource = 0;  // its first channel's resource, whose state the game reads
    std::uint32_t flush = 0;     // wave buffers to flush at the next frame
    bool reset_at_loop = false;  // the played count goes back to 0 at a loop point
    std::array<WaveBuffer, kWaveBuffers> buffers{};
};

// What the renderer's frames do to a voice's channel: Horizon's VoiceState, what the game reads.
struct VoiceState {
    std::array<bool, kWaveBuffers> valid{};
    std::uint32_t index = 0;
    std::uint32_t offset = 0;
    std::uint64_t played = 0;
    std::uint32_t consumed = 0;
    std::int32_t loop_count = 0;
    double fraction = 0;
};

struct Effect {
    std::uint8_t type = 0;
    bool enabled = false;
    Usage usage = Usage::kInvalid;
};

class Renderer final : public ServiceObject {
   public:
    Renderer(Kernel& kernel, const RendererParameter& parameter, std::shared_ptr<KernelObject> work_buffer)
        : kernel_(kernel),
          parameter_(parameter),
          revision_(RevisionNumber(parameter.revision)),
          work_buffer_(std::move(work_buffer)),
          pools_(parameter.effects + (std::size_t{parameter.voices} * kWaveBuffers)),
          states_(parameter.voices),
          effects_(parameter.effects) {}
    ~Renderer() override {
        {
            const std::scoped_lock lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        if (clock_.joinable()) {
            clock_.join();
        }
    }
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
    Renderer(Renderer&&) = delete;
    Renderer& operator=(Renderer&&) = delete;

    [[nodiscard]] std::string_view Name() const override { return "audren:u IAudioRenderer"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // GetSampleRate -> u32
                ctx.Out(0, parameter_.sample_rate);
                return;
            case 1:  // GetSampleCount -> u32
                ctx.Out(0, parameter_.sample_count);
                return;
            case 2:  // GetMixBufferCount -> u32
                ctx.Out(0, parameter_.mixes);
                return;
            case 3: {  // GetState -> u32: 0 started, 1 stopped
                const std::scoped_lock lock(mutex_);
                ctx.Out(0, started_ ? 0U : 1U);
                return;
            }
            case 4:  // RequestUpdate, the update in a send buffer -> it and the performance's in receive buffers
                Update(ctx, ctx.Send(0), ctx.Receive(0), ctx.Receive(1));
                return;
            case 5:  // Start
                Start();
                return;
            case 6: {  // Stop
                const std::scoped_lock lock(mutex_);
                started_ = false;
                return;
            }
            case 7:  // QuerySystemEvent -> the event signalled after each frame
                ctx.OutCopyHandle(event_->readable);
                return;
            case 8: {  // SetRenderingTimeLimit(u32 percent): kept; the frames take no time
                const std::scoped_lock lock(mutex_);
                time_limit_ = ctx.In<std::uint32_t>(0);
                return;
            }
            case 9: {  // GetRenderingTimeLimit -> u32
                const std::scoped_lock lock(mutex_);
                ctx.Out(0, time_limit_);
                return;
            }
            case 10:  // RequestUpdateAuto: the same, in auto-select buffers
                Update(ctx, ctx.InAutoSelect(0), ctx.OutAutoSelect(0), ctx.OutAutoSelect(1));
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    // The frames run on a host thread of the renderer's, from the first Start, a frame's time apart.
    void Start() {
        const std::scoped_lock lock(mutex_);
        started_ = true;
        if (!clock_.joinable()) {
            clock_ = std::thread([this] { Clock(); });
        }
    }

    void Clock() {
        const auto frame = std::chrono::nanoseconds(std::uint64_t{parameter_.sample_count} * 1'000'000'000 /
                                                    std::max(parameter_.sample_rate, 1U));
        auto next = std::chrono::steady_clock::now() + frame;
        std::unique_lock lock(mutex_);
        while (!stopping_) {
            wake_.wait_until(lock, next, [this] { return stopping_; });
            if (stopping_) {
                break;
            }
            next += frame;
            if (!started_) {
                continue;
            }
            RenderFrame();
            lock.unlock();
            kernel_.Signal(*event_);  // the kernel's lock after the renderer's, never inside it
            lock.lock();
        }
    }

    void Update(IpcContext& ctx, const GuestBuffer& in_buffer, const GuestBuffer& out_buffer,
                const GuestBuffer& performance_buffer) {
        const std::vector<std::byte> in = ctx.Read(in_buffer);
        std::vector<std::byte> out(out_buffer.size);
        {
            const std::scoped_lock lock(mutex_);
            Update(in, out);
        }
        IpcContext::Write(out_buffer, out);
        // No performance metrics yet: the frames' histories are empty.
        IpcContext::Write(performance_buffer, std::vector<std::byte>(performance_buffer.size));
    }

    [[noreturn]] void Stop(std::string_view what) const {
        StopRequest(std::format("audren:u RequestUpdate (revision {}): {}", revision_, what));
    }

    // The sizes each section must have, the game's update laid out as Biwa knows its revision.
    void CheckLayout(const UpdateHeader& header, std::size_t in_size, std::size_t out_size) const {
        const auto mismatch = [&](std::string_view section, std::uint64_t size, std::uint64_t expected) {
            if (size != expected) {
                Stop(
                    std::format("its {} take {:#x} bytes, where Biwa lays them out in {:#x}", section, size, expected));
            }
        };
        if (header.revision != parameter_.revision) {
            Stop(std::format("an update of revision {:#x}, where the renderer was opened with {:#x}", header.revision,
                             parameter_.revision));
        }
        mismatch("behaviour", header.behavior, kBehaviorIn);
        mismatch("memory pools", header.memory_pools, pools_.size() * kPoolIn);
        mismatch("channel resources", header.channel_resources, std::uint64_t{parameter_.voices} * kChannelResourceIn);
        mismatch("voices", header.voices, std::uint64_t{parameter_.voices} * VoiceIn());
        mismatch("effects", header.effects, std::uint64_t{parameter_.effects} * kEffectIn);
        if (revision_ >= 7) {
            if (header.mixes < kMixDirtyHeader || (header.mixes - kMixDirtyHeader) % kMixIn != 0 ||
                (header.mixes - kMixDirtyHeader) / kMixIn > parameter_.sub_mixes + 1) {
                Stop(std::format("its mixes take {:#x} bytes, not a header and whole mixes", header.mixes));
            }
        } else {
            mismatch("mixes", header.mixes, (std::uint64_t{parameter_.sub_mixes} + 1) * kMixIn);
        }
        mismatch("sinks", header.sinks, std::uint64_t{parameter_.sinks} * kSinkIn);
        mismatch("performance", header.performance, kPerformanceIn);
        mismatch("update", header.size, in_size);
        const std::uint64_t sections = std::uint64_t{header.behavior} + header.memory_pools + header.channel_resources +
                                       header.voices + header.effects + header.mixes + header.sinks +
                                       header.performance;
        if (kHeaderSize + sections > in_size || (revision_ < 2 && kHeaderSize + sections != in_size)) {
            Stop(std::format("its sections take {:#x} bytes of its {:#x}", kHeaderSize + sections, in_size));
        }
        mismatch("output", out_size, OutSize());
    }

    [[nodiscard]] std::size_t VoiceIn() const { return revision_ >= 15 ? kVoiceInFloatBiquads : kVoiceIn; }

    [[nodiscard]] std::uint64_t OutSize() const {
        return kHeaderSize + (pools_.size() * kPoolOut) + (std::uint64_t{parameter_.voices} * kVoiceOut) +
               (std::uint64_t{parameter_.effects} * (revision_ >= 9 ? kEffectOutWithResult : kEffectOut)) +
               (std::uint64_t{parameter_.sinks} * kSinkOut) + kPerformanceOut + kBehaviorOut +
               (revision_ >= 5 ? kRenderInfoOut : 0);
    }

    // One update: each section read in turn (the splitters', between the effects and the mixes, are
    // what the others leave), each answered in turn.
    void Update(std::span<const std::byte> in, std::span<std::byte> out) {
        if (in.size() < kHeaderSize || out.size() < kHeaderSize) {
            Stop(std::format("an update of {:#x} bytes, an answer of {:#x}", in.size(), out.size()));
        }
        const auto header = Get<UpdateHeader>(in, 0);
        CheckLayout(header, in.size(), out.size());
        std::size_t at = kHeaderSize;
        std::size_t to = kHeaderSize;
        UpdateHeader answer{.revision = parameter_.revision};

        const auto behavior = in.subspan(at, header.behavior);
        if (Get<std::uint32_t>(behavior, 0) != parameter_.revision) {
            Stop(std::format("behaviour of revision {:#x}", Get<std::uint32_t>(behavior, 0)));
        }
        at += header.behavior;

        answer.memory_pools = static_cast<std::uint32_t>(pools_.size() * kPoolOut);
        for (std::size_t i = 0; i < pools_.size(); ++i) {
            UpdatePool(pools_[i], in.subspan(at + (i * kPoolIn), kPoolIn), out.subspan(to + (i * kPoolOut), kPoolOut));
        }
        at += header.memory_pools;
        to += answer.memory_pools;

        at += header.channel_resources;  // the channels' mix volumes: nothing is mixed

        answer.voices = static_cast<std::uint32_t>(parameter_.voices * kVoiceOut);
        for (std::size_t i = 0; i < parameter_.voices; ++i) {
            UpdateVoice(in.subspan(at + (i * VoiceIn()), VoiceIn()), out.subspan(to + (i * kVoiceOut), kVoiceOut));
        }
        at += header.voices;
        to += answer.voices;

        const std::size_t effect_out = revision_ >= 9 ? kEffectOutWithResult : kEffectOut;
        answer.effects = static_cast<std::uint32_t>(parameter_.effects * effect_out);
        for (std::size_t i = 0; i < parameter_.effects; ++i) {
            UpdateEffect(effects_[i], in.subspan(at + (i * kEffectIn), kEffectIn),
                         out.subspan(to + (i * effect_out), effect_out));
        }
        to += answer.effects;

        // The splitters' and the mixes' parameters route what is mixed: nothing is. The sinks follow.
        const std::size_t sinks = in.size() - header.sinks - header.performance;
        answer.sinks = static_cast<std::uint32_t>(parameter_.sinks * kSinkOut);
        for (std::size_t i = 0; i < parameter_.sinks; ++i) {
            const auto type = Get<std::uint8_t>(in, sinks + (i * kSinkIn));
            if (type != kSinkInvalid && type != kSinkDevice) {
                Stop(std::format("sink {} of type {}: only device sinks are rendered", i, type));
            }
        }
        to += answer.sinks;  // a device sink reports nothing

        answer.performance = kPerformanceOut;  // no histories
        to += kPerformanceOut;
        answer.behavior = kBehaviorOut;  // no errors
        to += kBehaviorOut;
        if (revision_ >= 5) {
            answer.render_info = kRenderInfoOut;
            Put(out, to, frames_);
            to += kRenderInfoOut;
        }
        answer.size = static_cast<std::uint32_t>(to);
        Put(out, 0, answer);
    }

    // A memory pool the game asks the renderer to attach or detach: Horizon's PoolMapper. A request
    // with no memory, or memory not in pages, is ignored; detaching memory not attached as given is
    // too. Others are not reported.
    static void UpdatePool(Pool& pool, std::span<const std::byte> in, std::span<std::byte> out) {
        const auto address = Get<std::uint64_t>(in, 0x00);
        const auto size = Get<std::uint64_t>(in, 0x08);
        const auto state = Get<std::uint32_t>(in, 0x10);
        if (state != kPoolRequestAttach && state != kPoolRequestDetach) {
            return;
        }
        constexpr std::uint64_t kPage = 0x1000;
        if (address == 0 || size == 0 || address % kPage != 0 || size % kPage != 0) {
            return;
        }
        if (state == kPoolRequestAttach) {
            pool = {.address = address, .size = size};
            Put(out, 0, kPoolAttached);
        } else if (pool.address == address && pool.size == size) {
            pool = {};
            Put(out, 0, kPoolDetached);
        }
    }

    // A voice's parameters (Horizon's VoiceInfo::InParameter) and its status for the game.
    void UpdateVoice(std::span<const std::byte> in, std::span<std::byte> out) {
        if (Get<std::uint8_t>(in, 0x09) == 0) {  // not in use
            return;
        }
        const auto id = Get<std::uint32_t>(in, 0x00);
        const bool is_new = Get<std::uint8_t>(in, 0x08) != 0;
        const auto channels = Get<std::uint32_t>(in, 0x18);
        const std::size_t moved = VoiceIn() - kVoiceIn;  // what follows the biquad filters
        const auto resource = Get<std::uint32_t>(in, moved + 0x140);
        if (id >= parameter_.voices || channels == 0 || channels > kMaxChannels || resource >= parameter_.voices) {
            Stop(std::format("voice {} of {} channels, its first channel's resource {}", id, channels, resource));
        }
        Voice& voice = voices_[id];
        VoiceState& state = states_[resource];
        if (is_new) {
            voice = {};
            state.valid = {};
        }
        switch (Get<std::uint8_t>(in, 0x0A)) {
            case kPlayStarted:
                voice.play = Play::kStarted;
                break;
            case kPlayStopped:
                if (voice.play != Play::kStopped) {
                    voice.play = Play::kRequestStop;
                }
                break;
            case kPlayPaused:
                voice.play = Play::kPaused;
                break;
            default:
                break;
        }
        voice.sample_rate = Get<std::uint32_t>(in, 0x0C);
        voice.channel_count = channels;
        voice.pitch = Get<float>(in, 0x1C);
        voice.resource = resource;
        if (revision_ >= 5) {
            voice.flush += Get<std::uint8_t>(in, moved + 0x159);
            voice.reset_at_loop = (Get<std::uint8_t>(in, moved + 0x15C) & 1) != 0;
        }
        for (std::uint32_t i = 0; i < kWaveBuffers; ++i) {
            const auto buffer = in.subspan(moved + 0x60 + (std::size_t{i} * 0x38), 0x38);
            if (Get<std::uint8_t>(buffer, 0x1A) != 0) {  // sent already
                continue;
            }
            const auto start = Get<std::int32_t>(buffer, 0x10);
            const auto end = Get<std::int32_t>(buffer, 0x14);
            if (start < 0 || end < 0) {
                Stop(std::format("voice {}'s wave buffer {} from sample {} to {}", id, i, start, end));
            }
            voice.buffers[i] = {.start = start,
                                .end = end,
                                .loop = Get<std::uint8_t>(buffer, 0x18) != 0,
                                .stream_ended = Get<std::uint8_t>(buffer, 0x19) != 0,
                                .sent = false,
                                .loop_count = Get<std::int32_t>(buffer, 0x1C),
                                .loop_start = Get<std::uint32_t>(buffer, 0x30),
                                .loop_end = Get<std::uint32_t>(buffer, 0x34)};
        }
        if (is_new) {
            voice.is_new = true;
        }
        // What the game reads: nothing yet for a voice no frame has rendered since it was new.
        if (!voice.is_new) {
            Put(out, 0x00, state.played);
            Put(out, 0x08, state.consumed);
        }
    }

    // An effect's usage, as its type's update leaves it: a new one is new until the next frame,
    // then enabled or disabled as the game asks.
    void UpdateEffect(Effect& effect, std::span<const std::byte> in, std::span<std::byte> out) const {
        const auto type = Get<std::uint8_t>(in, 0x00);
        const bool is_new = Get<std::uint8_t>(in, 0x01) != 0;
        if (type != effect.type) {
            effect = {.type = type};
        }
        effect.enabled = Get<std::uint8_t>(in, 0x02) != 0;
        if (type != 0 && is_new) {
            effect.usage = Usage::kNew;
        }
        std::uint8_t status = kEffectRemoved;
        if (started_ ? effect.usage != Usage::kDisabled : effect.usage == Usage::kNew) {
            status = kEffectUsed;
        }
        Put(out, 0, status);  // a second version's result state stays zero: nothing is processed
    }

    // A frame: each voice in use as the frame's command generation leaves it, those playing going
    // through their wave buffers by the frame's samples at their rate and pitch (Horizon's
    // DecodeFromWaveBuffers, without decoding).
    void RenderFrame() {
        for (auto& entry : voices_) {
            Voice& voice = entry.second;
            VoiceState& state = states_[voice.resource];
            if (voice.is_new) {
                state = {};
                voice.is_new = false;
            }
            Flush(voice, state);
            switch (voice.play) {
                case Play::kStarted:
                    for (std::uint32_t i = 0; i < kWaveBuffers; ++i) {
                        if (!voice.buffers[i].sent) {
                            state.valid[i] = true;
                            voice.buffers[i].sent = true;
                        }
                    }
                    Advance(voice, state);
                    break;
                case Play::kRequestStop:
                    for (std::uint32_t i = 0; i < kWaveBuffers; ++i) {
                        voice.buffers[i].sent = true;
                        if (state.valid[i]) {
                            state.index = (state.index + 1) % kWaveBuffers;
                            ++state.consumed;
                        }
                        state.valid[i] = false;
                    }
                    state.offset = 0;
                    state.played = 0;
                    state.fraction = 0;
                    voice.play = Play::kStopped;
                    break;
                case Play::kStopped:
                case Play::kPaused:
                    break;
            }
        }
        for (Effect& effect : effects_) {
            if (effect.type != 0) {
                effect.usage = effect.enabled ? Usage::kEnabled : Usage::kDisabled;
            }
        }
        ++frames_;
    }

    static void Flush(Voice& voice, VoiceState& state) {
        std::uint32_t index = state.index;
        for (; voice.flush > 0; --voice.flush) {
            voice.buffers[index].sent = true;
            if (state.index == index) {
                state.index = (state.index + 1) % kWaveBuffers;
                ++state.consumed;
            }
            state.valid[index] = false;
            index = (index + 1) % kWaveBuffers;
        }
    }

    void Advance(const Voice& voice, VoiceState& state) const {
        const double ratio = static_cast<double>(voice.sample_rate) / parameter_.sample_rate * voice.pitch;
        const double wanted = state.fraction + (parameter_.sample_count * ratio);
        if (!(wanted >= 0)) {
            return;
        }
        const auto to_read = static_cast<std::uint64_t>(wanted);
        state.fraction = wanted - static_cast<double>(to_read);
        const auto end_buffer = [&](const WaveBuffer& buffer) {
            state.valid[state.index] = false;
            state.loop_count = 0;
            if (buffer.stream_ended) {
                state.played = 0;
            }
            state.index = (state.index + 1) % kWaveBuffers;
            ++state.consumed;
        };
        std::uint64_t read = 0;
        while (read < to_read && state.valid[state.index]) {
            const WaveBuffer& buffer = voice.buffers[state.index];
            std::int64_t start = buffer.start;
            std::int64_t end = buffer.end;
            if (buffer.loop && state.loop_count > 0 && buffer.loop_start <= buffer.loop_end) {
                start = buffer.loop_start;
                end = buffer.loop_end;
            }
            const std::int64_t left = std::max<std::int64_t>(end - start - state.offset, 0);
            const auto taken = static_cast<std::uint32_t>(std::min(static_cast<std::uint64_t>(left), to_read - read));
            state.played += taken;
            read += taken;
            state.offset += taken;
            if (taken != 0 && state.offset < end - start) {
                continue;
            }
            state.offset = 0;
            if (buffer.loop) {
                ++state.loop_count;
                if (buffer.loop_count >= 0 && (state.loop_count > buffer.loop_count || taken == 0)) {
                    end_buffer(buffer);
                }
                if (taken == 0) {
                    break;
                }
                if (voice.reset_at_loop) {
                    state.played = 0;
                }
            } else {
                end_buffer(buffer);
            }
        }
    }

    Kernel& kernel_;
    const RendererParameter parameter_;
    const std::uint32_t revision_;
    const std::shared_ptr<KernelObject> work_buffer_;  // lent to the renderer while it lives
    const std::shared_ptr<Event> event_ = std::make_shared<Event>();

    std::mutex mutex_;  // guards the fields below; the frames' thread takes it for each frame
    std::condition_variable wake_;
    std::thread clock_;
    bool stopping_ = false;
    bool started_ = false;
    std::uint32_t time_limit_ = 100;
    std::uint64_t frames_ = 0;
    std::vector<Pool> pools_;
    std::map<std::uint32_t, Voice> voices_;  // by ID, those the game has used
    std::vector<VoiceState> states_;         // by channel resource
    std::vector<Effect> effects_;
};

// IAudioDevice: the outputs an application may play to. The TV's is the active one (the console
// is docked), stereo; each keeps the volume the application sets (1 until then). Its event is
// signalled from the start: the outputs are there to be read.
class AudioDevice final : public ServiceObject {
   public:
    explicit AudioDevice(std::uint32_t revision) : revision_(RevisionNumber(revision)) {}

    [[nodiscard]] std::string_view Name() const override { return "audren:u IAudioDevice"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // ListAudioDeviceName, names in a receive buffer -> s32 count
                List(ctx, ctx.Receive(0), Devices());
                return;
            case 6:  // ListAudioDeviceNameAuto
                List(ctx, ctx.OutAutoSelect(0), Devices());
                return;
            case 14:  // ListAudioOutputDeviceName
                List(ctx, ctx.Receive(0), std::span(kOutputs));
                return;
            case 1:  // SetAudioDeviceOutputVolume(f32), the name in a send buffer
                SetVolume(ctx, ctx.Send(0));
                return;
            case 7:  // SetAudioDeviceOutputVolumeAuto
                SetVolume(ctx, ctx.InAutoSelect(0));
                return;
            case 2:  // GetAudioDeviceOutputVolume, the name in a send buffer -> f32
                ctx.Out(0, volumes_[DeviceName(ctx, ctx.Send(0))]);
                return;
            case 8:  // GetAudioDeviceOutputVolumeAuto
                ctx.Out(0, volumes_[DeviceName(ctx, ctx.InAutoSelect(0))]);
                return;
            case 3:   // GetActiveAudioDeviceName, into a receive buffer
            case 13:  // GetActiveAudioOutputDeviceName
                IpcContext::Write(ctx.Receive(0), NameBytes(kActive));
                return;
            case 10:  // GetActiveAudioDeviceNameAuto
                IpcContext::Write(ctx.OutAutoSelect(0), NameBytes(kActive));
                return;
            case 4:   // QueryAudioDeviceSystemEvent, and
            case 11:  // QueryAudioDeviceInputEvent and
            case 12:  // QueryAudioDeviceOutputEvent: the one event
                ctx.kernel().Signal(*event_);
                ctx.OutCopyHandle(event_->readable);
                return;
            case 5:  // GetActiveChannelCount -> u32
                ctx.Out(0, 2U);
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    static constexpr std::size_t kNameSize = 0x100;
    static constexpr std::string_view kActive = "AudioTvOutput";
    static constexpr std::array<std::string_view, 3> kDevices = {"AudioStereoJackOutput", "AudioBuiltInSpeakerOutput",
                                                                 "AudioTvOutput"};
    static constexpr std::array<std::string_view, 4> kDevicesWithUsb = {
        "AudioStereoJackOutput", "AudioBuiltInSpeakerOutput", "AudioTvOutput", "AudioUsbDeviceOutput"};
    static constexpr std::array<std::string_view, 3> kOutputs = {"AudioBuiltInSpeakerOutput", "AudioTvOutput",
                                                                 "AudioExternalOutput"};

    // From revision 4, USB audio too.
    [[nodiscard]] std::span<const std::string_view> Devices() const {
        if (revision_ >= 4) {
            return kDevicesWithUsb;
        }
        return kDevices;
    }

    static std::vector<std::byte> NameBytes(std::string_view name) {
        std::vector<std::byte> bytes(kNameSize);
        std::memcpy(bytes.data(), name.data(), name.size());
        return bytes;
    }

    // As many names as the buffer holds.
    static void List(IpcContext& ctx, const GuestBuffer& buffer, std::span<const std::string_view> names) {
        const std::size_t count = std::min<std::size_t>(names.size(), buffer.size / kNameSize);
        std::vector<std::byte> bytes;
        for (std::size_t i = 0; i < count; ++i) {
            const std::vector<std::byte> name = NameBytes(names[i]);
            bytes.insert(bytes.end(), name.begin(), name.end());
        }
        IpcContext::Write(buffer, bytes);
        ctx.Out(0, static_cast<std::int32_t>(count));
    }

    // The device a request names: one of the devices or outputs; stops for another.
    static std::string DeviceName(const IpcContext& ctx, const GuestBuffer& buffer) {
        const std::vector<std::byte> bytes = ctx.Read(buffer);
        std::string name(reinterpret_cast<const char*>(bytes.data()), std::min(bytes.size(), kNameSize));
        name.resize(std::strlen(name.c_str()));
        if (std::ranges::find(kDevicesWithUsb, name) == kDevicesWithUsb.end() &&
            std::ranges::find(kOutputs, name) == kOutputs.end()) {
            StopRequest(std::format("audren:u IAudioDevice: the device \"{}\"", name));
        }
        return name;
    }

    void SetVolume(IpcContext& ctx, const GuestBuffer& buffer) {
        const auto volume = ctx.In<float>(0);
        volumes_[DeviceName(ctx, buffer)] = volume;
    }

    const std::uint32_t revision_;
    const std::shared_ptr<Event> event_ = std::make_shared<Event>();
    std::map<std::string, float, std::less<>> volumes_ = {{"AudioStereoJackOutput", 1.0F},
                                                          {"AudioBuiltInSpeakerOutput", 1.0F},
                                                          {"AudioTvOutput", 1.0F},
                                                          {"AudioUsbDeviceOutput", 1.0F},
                                                          {"AudioExternalOutput", 1.0F}};
};

// The parameters a renderer is opened with, as Biwa renders them; stops for others.
RendererParameter ParameterOf(const IpcContext& ctx, std::string_view command) {
    const auto parameter = ctx.In<RendererParameter>(0);
    const std::uint32_t revision = RevisionNumber(parameter.revision);
    if (!KnownRevision(revision) || parameter.sample_rate == 0 || parameter.sample_count == 0 ||
        parameter.execution_mode != 0) {
        StopRequest(std::format("audren:u {}: revision {:#x}, {} samples of {} Hz, execution mode {}", command,
                                parameter.revision, parameter.sample_count, parameter.sample_rate,
                                parameter.execution_mode));
    }
    return parameter;
}

class RendererManager final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "audren:u"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0: {  // OpenAudioRenderer(AudioRendererParameterInternal, u64 work buffer size, u64 ARUID), the
                // work buffer's transfer memory and the process copied -> IAudioRenderer
                const RendererParameter parameter = ParameterOf(ctx, "OpenAudioRenderer");
                const auto size = ctx.In<std::uint64_t>(0x38);
                std::shared_ptr<KernelObject> memory = ctx.CopyHandle(0);
                const auto* transfer = dynamic_cast<const TransferMemory*>(memory.get());
                if (transfer == nullptr || transfer->size() != size || size < kWorkBufferSize) {
                    StopRequest(std::format("audren:u OpenAudioRenderer: a work buffer of {:#x} bytes{}", size,
                                            transfer == nullptr ? ", not a transfer memory" : ""));
                }
                ctx.OutObject(std::make_shared<Renderer>(ctx.kernel(), parameter, std::move(memory)));
                return;
            }
            case 1:  // GetWorkBufferSize(AudioRendererParameterInternal) -> u64
                ParameterOf(ctx, "GetWorkBufferSize");
                ctx.Out(0, kWorkBufferSize);
                return;
            case 2:  // GetAudioDeviceService(u64 ARUID) -> IAudioDevice, of the first revision
                ctx.OutObject(std::make_shared<AudioDevice>(kRevisionMagic + (1U << 24)));
                return;
            case 4:  // GetAudioDeviceServiceWithRevisionInfo(u32 revision, u64 ARUID) -> IAudioDevice
                ctx.OutObject(std::make_shared<AudioDevice>(ctx.In<std::uint32_t>(0)));
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeAudioRendererManager() { return std::make_shared<RendererManager>(); }

}  // namespace biwa::rt::services
