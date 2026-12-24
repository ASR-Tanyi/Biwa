// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// audren:u, the audio renderer (docs/design/08-audio-input-media.md, "Audio renderer"): it takes the
// game's updates as the console's renderer does and answers them as it would (memory pools
// attached and detached, effects' and sinks' states, no errors, the frames rendered), and while it
// is started it renders a frame each audio frame (5 ms) on the audio clock: the voices that
// play are decoded from their wave buffers (PCM 8 and 16 bits, float, DSP-ADPCM), resampled to the
// renderer's rate at their pitch, and mixed by their channels' volumes into their mix's buffers;
// sub-mixes are mixed into the mixes they name, the final mix goes to the device sinks, and what
// they output goes into the audio clock's frame (biwa/rt/audio.h), down-mixed to stereo and
// resampled to 48 kHz if the renderer runs at another rate.
// The counts the game reads (samples played, wave buffers consumed) move as on the console, and the
// renderer's event is signalled after each frame. Effects are not rendered: a reverb or delay
// leaves its input scaled by its dry gain, others leave it as it is. Its update's layout is
// checked against the game's revision; a section of a size Biwa does not know stops. Its audio
// devices are the console's outputs, the TV's the active one.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <set>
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
constexpr std::uint32_t kBiquads = 2;         // a voice's
constexpr std::uint32_t kMixBuffersMax = 24;  // a mix's buffers, and a channel's volumes
constexpr std::int32_t kFinalMix = 0;
constexpr std::int32_t kUnusedMix = 0x7FFFFFFF;
constexpr std::uint32_t kUnusedSplitter = 0xFFFFFFFF;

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
// Voices' sample formats.
enum : std::uint8_t { kPcm8 = 1, kPcm16 = 2, kPcmFloat = 5, kAdpcm = 6 };
// The effects rendered.
enum : std::uint8_t { kEffectDelay = 3, kEffectReverb = 4 };
// The states of their parameters.
enum : std::uint8_t { kParametersInitialize = 0, kParametersUpdate = 1, kParametersUpdated = 2 };

// What a game does that is worth knowing of, each said once on stderr.
void SayOnce(std::string_view what) {
    static std::mutex mutex;
    static std::set<std::string, std::less<>> said;
    const std::scoped_lock lock(mutex);
    if (said.insert(std::string(what)).second) {
        std::fprintf(stderr, "biwa: audren:u: %.*s\n", static_cast<int>(what.size()), what.data());
    }
}
// Things Biwa does not render yet, when a game first asks for them.
void Unrendered(std::string_view what) { SayOnce(std::format("{} are not rendered yet", what)); }

// A fixed-point gain of 14 fraction bits, as effects' parameters hold them.
float Q14(std::int32_t value) { return static_cast<float>(value) / 16384.0F; }

struct Pool {
    std::uint64_t address = 0;
    std::uint64_t size = 0;
    bool used = false;  // by a voice in the last frame: it is not detached
};

struct WaveBuffer {
    std::uint64_t address = 0;
    std::uint64_t size = 0;
    std::uint64_t context = 0;  // an ADPCM buffer's state at its loop start, if any
    std::uint64_t context_size = 0;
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
    bool in_use = false;  // by the last update: no frame renders one released
    bool is_new = false;  // until the next frame
    Play play = Play::kStopped;
    std::uint32_t sample_rate = 0;
    float pitch = 1.0F;
    std::uint32_t channel_count = 0;
    std::uint32_t resource = 0;                           // its first channel's resource, whose state the game reads
    std::uint32_t flush = 0;                              // wave buffers to flush at the next frame
    bool reset_at_loop = false;                           // the played count goes back to 0 at a loop point
    std::array<std::uint32_t, kMaxChannels> resources{};  // each channel's
    std::uint8_t format = 0;
    float volume = 0;
    float previous_volume = 0;  // the last frame's, which the next ramps from
    std::array<audio::Biquad, kBiquads> biquads{};
    std::array<bool, kBiquads> filtered{};  // by each in the last frame rendered: one newly on starts anew
    std::int32_t mix = kUnusedMix;
    std::uint64_t adpcm_parameter = 0;  // its ADPCM coefficients
    std::uint64_t adpcm_parameter_size = 0;
    std::array<WaveBuffer, kWaveBuffers> buffers{};
    // Its ADPCM coefficients, or the wave buffer it was last given, are in no attached pool: no frame
    // renders it until an update finds them in one.
    bool parameter_unmapped = false;
    bool buffer_unmapped = false;
};

// A voice channel's resource: the volumes it mixes into its mix's buffers with, this frame's and
// the last's, and what decoding it keeps from frame to frame (the two samples it resamples
// between, an ADPCM history, its filters').
struct ChannelResource {
    bool used = false;
    std::array<float, kMixBuffersMax> volumes{};
    std::array<float, kMixBuffersMax> previous{};
    float last = 0;
    float current = 0;
    audio::AdpcmHistory history{};
    std::array<audio::BiquadHistory, kBiquads> biquads{};
};

// A mix: its volume, its buffers, where it mixes them (another mix and the volumes from each of its
// buffers to each of that one's), and where its buffers are among the frame's.
struct Mix {
    bool used = false;
    float volume = 0;
    std::uint32_t buffers = 0;
    std::int32_t destination = kUnusedMix;
    std::array<float, std::size_t{kMixBuffersMax} * kMixBuffersMax> volumes{};  // [from * 24 + to]
    std::uint32_t offset = 0;
};

// A device sink: the final mix's buffers it outputs, and its down-mix to stereo.
struct Sink {
    std::uint8_t type = kSinkInvalid;
    bool used = false;
    std::uint32_t inputs = 0;
    std::array<std::uint8_t, kMaxChannels> input{};
    bool downmix = false;
    std::array<float, 4> coefficients = audio::kDownmixCoefficients;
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
    std::int32_t mix = kUnusedMix;
    std::uint32_t order = 0;  // among its mix's
    std::array<std::uint8_t, kMaxChannels> input{};
    std::array<std::uint8_t, kMaxChannels> output{};
    std::uint32_t channels = 0;
    // A delay's or a reverb's parameters, their state (kParametersInitialize…), and its lines.
    audio::DelayParameters delay{};
    audio::ReverbParameters reverb{};
    std::uint8_t parameter_state = kParametersInitialize;
    audio::Delay delay_lines{};
    audio::Reverb reverb_lines{};
};

class Renderer final : public ServiceObject, public AudioSource {
   public:
    Renderer(Kernel& kernel, const RendererParameter& parameter, std::shared_ptr<KernelObject> work_buffer)
        : kernel_(kernel),
          parameter_(parameter),
          revision_(RevisionNumber(parameter.revision)),
          work_buffer_(std::move(work_buffer)),
          pools_(parameter.effects + (std::size_t{parameter.voices} * kWaveBuffers)),
          states_(parameter.voices),
          resources_(parameter.voices),
          effects_(parameter.effects),
          mixes_(std::size_t{parameter.sub_mixes} + 1),
          sinks_(parameter.sinks) {}
    ~Renderer() override {
        if (on_clock_) {
            RemoveAudioSource(this);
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
    // The frames run on the audio clock (biwa/rt/audio.h), from the first Start; a frame each audio
    // frame while started, the renderer's event signalled after it.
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

    AudioFrame RenderAudioFrame(std::span<float> mix) override {
        const std::scoped_lock lock(mutex_);
        if (!started_) {
            return {};
        }
        return {.output = RenderFrame(mix), .after = [&kernel = kernel_, event = event_] { kernel.Signal(*event); }};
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

        for (std::size_t i = 0; i < parameter_.voices; ++i) {
            UpdateChannelResource(resources_[i], in.subspan(at + (i * kChannelResourceIn), kChannelResourceIn));
        }
        at += header.channel_resources;

        answer.voices = static_cast<std::uint32_t>(parameter_.voices * kVoiceOut);
        for (auto& entry : voices_) {
            entry.second.in_use = false;
        }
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

        // The splitters' parameters (between the effects and the mixes) route nothing: a voice or a
        // mix sent to a splitter is not rendered. The mixes, then the sinks, come last.
        const std::size_t sinks = in.size() - header.sinks - header.performance;
        UpdateMixes(in.subspan(sinks - header.mixes, header.mixes));
        answer.sinks = static_cast<std::uint32_t>(parameter_.sinks * kSinkOut);
        for (std::size_t i = 0; i < parameter_.sinks; ++i) {
            UpdateSink(sinks_[i], i, in.subspan(sinks + (i * kSinkIn), kSinkIn));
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
    // The first attached pool that memory is wholly in, if any.
    [[nodiscard]] const Pool* PoolOf(std::uint64_t address, std::uint64_t size) const {
        const auto found = std::ranges::find_if(pools_, [&](const Pool& pool) {
            return pool.size != 0 && address >= pool.address && size <= pool.size &&
                   address - pool.address <= pool.size - size;
        });
        return address != 0 && found != pools_.end() ? &*found : nullptr;
    }

    // Marks the pools a voice reads in a frame, as Horizon's command generation does: all its wave
    // buffers' while it plays, those not sent yet while it does not; and its ADPCM coefficients'.
    void UsePools(const Voice& voice, bool playing) {
        const auto use = [&](std::uint64_t address, std::uint64_t size) {
            if (const Pool* pool = PoolOf(address, size); pool != nullptr) {
                pools_[static_cast<std::size_t>(pool - pools_.data())].used = true;
            }
        };
        for (const WaveBuffer& buffer : voice.buffers) {
            if (playing || !buffer.sent) {
                use(buffer.address, buffer.size);
                use(buffer.context, buffer.context_size);
            }
        }
        use(voice.adpcm_parameter, voice.adpcm_parameter_size);
    }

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
        } else if (pool.address == address && pool.size == size && !pool.used) {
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
        voice.in_use = true;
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
        voice.format = Get<std::uint8_t>(in, 0x0B);
        voice.volume = Get<float>(in, 0x20);
        if (is_new) {
            voice.previous_volume = voice.volume;
        }
        // Its biquad filters (from 0x24): whether each is on, then b0, b1, b2, a0 and a1, in 14
        // fraction bits (0xC bytes in all) or, at revision 15, floats (0x18).
        for (std::size_t i = 0; i < kBiquads; ++i) {
            const auto filter = in.subspan(0x24 + (i * (moved == 0 ? 0xC : 0x18)));
            const auto coefficient = [&](std::size_t n) {
                return moved == 0 ? Q14(Get<std::int16_t>(filter, 0x2 + (n * 2))) : Get<float>(filter, 0x4 + (n * 4));
            };
            voice.biquads[i] = {.enabled = Get<std::uint8_t>(filter, 0x00) != 0,
                                .b = {coefficient(0), coefficient(1), coefficient(2)},
                                .a = {coefficient(3), coefficient(4)}};
        }
        const auto parameter = Get<std::uint64_t>(in, moved + 0x48);
        const auto parameter_size = Get<std::uint64_t>(in, moved + 0x50);
        if (parameter != voice.adpcm_parameter || parameter_size != voice.adpcm_parameter_size ||
            voice.parameter_unmapped) {
            voice.parameter_unmapped = PoolOf(parameter, parameter_size) == nullptr;
        }
        voice.adpcm_parameter = parameter;
        voice.adpcm_parameter_size = parameter_size;
        voice.mix = Get<std::int32_t>(in, moved + 0x58);
        if (Get<std::uint32_t>(in, moved + 0x5C) != kUnusedSplitter) {
            Unrendered("voices sent to splitters");
        }
        for (std::uint32_t c = 0; c < channels; ++c) {
            voice.resources[c] = Get<std::uint32_t>(in, moved + 0x140 + (std::size_t{c} * 4));
            if (voice.resources[c] >= parameter_.voices) {
                Stop(std::format("voice {}'s channel {} of resource {}", id, c, voice.resources[c]));
            }
        }
        if (revision_ >= 5) {
            voice.flush += Get<std::uint8_t>(in, moved + 0x159);
            voice.reset_at_loop = (Get<std::uint8_t>(in, moved + 0x15C) & 1) != 0;
        }
        for (std::uint32_t i = 0; i < kWaveBuffers; ++i) {
            const auto buffer = in.subspan(moved + 0x60 + (std::size_t{i} * 0x38), 0x38);
            if (voice.buffers[i].sent && !state.valid[i]) {  // done with: its pool may go
                voice.buffers[i].address = 0;
                voice.buffers[i].size = 0;
            }
            if (Get<std::uint8_t>(buffer, 0x1A) != 0 && !voice.buffer_unmapped) {  // sent already
                continue;
            }
            const auto start = Get<std::int32_t>(buffer, 0x10);
            const auto end = Get<std::int32_t>(buffer, 0x14);
            if (start < 0 || end < 0) {
                Stop(std::format("voice {}'s wave buffer {} from sample {} to {}", id, i, start, end));
            }
            voice.buffers[i] = {.address = Get<std::uint64_t>(buffer, 0x00),
                                .size = Get<std::uint64_t>(buffer, 0x08),
                                .context = Get<std::uint64_t>(buffer, 0x20),
                                .context_size = Get<std::uint64_t>(buffer, 0x28),
                                .start = start,
                                .end = end,
                                .loop = Get<std::uint8_t>(buffer, 0x18) != 0,
                                .stream_ended = Get<std::uint8_t>(buffer, 0x19) != 0,
                                .sent = false,
                                .loop_count = Get<std::int32_t>(buffer, 0x1C),
                                .loop_start = Get<std::uint32_t>(buffer, 0x30),
                                .loop_end = Get<std::uint32_t>(buffer, 0x34)};
            const WaveBuffer& given = voice.buffers[i];
            voice.buffer_unmapped = PoolOf(given.address, given.size) == nullptr;
            if (voice.format == kAdpcm && given.context != 0) {
                voice.buffer_unmapped =
                    PoolOf(given.context, given.context_size) == nullptr || voice.parameter_unmapped;
            }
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
        effect.mix = Get<std::int32_t>(in, 0x04);
        effect.order = Get<std::uint32_t>(in, 0x18);
        // Its parameters (from 0x20): the buffers it reads and writes, its channels, its gains.
        for (std::size_t c = 0; c < kMaxChannels; ++c) {
            effect.input[c] = Get<std::uint8_t>(in, 0x20 + c);
            effect.output[c] = Get<std::uint8_t>(in, 0x26 + c);
        }
        effect.channels = std::min<std::uint32_t>(Get<std::uint16_t>(in, 0x2E), kMaxChannels);
        if (type == kEffectDelay) {
            UpdateDelay(effect, in, is_new);
        } else if (type == kEffectReverb) {
            UpdateReverb(effect, in, is_new);
        }
        if (type != 0 && is_new) {
            effect.usage = Usage::kNew;
        }
        std::uint8_t status = kEffectRemoved;
        if (started_ ? effect.usage != Usage::kDisabled : effect.usage == Usage::kNew) {
            status = kEffectUsed;
        }
        Put(out, 0, status);  // a second version's result state stays zero: nothing is processed
    }

    // A delay's parameters (DelayInfo::ParameterVersion1 from 0x20, as yuzu's audio_core takes them):
    // kept only if its most channels are 1, 2, 4 or 6, its channels those if valid or else the most;
    // the game's parameter state taken once the last was processed; a new delay starts again.
    static void UpdateDelay(Effect& effect, std::span<const std::byte> in, bool is_new) {
        const auto most = Get<std::uint16_t>(in, 0x2C);
        if (!audio::Delay::ValidChannels(most)) {
            return;
        }
        const auto channels = Get<std::uint16_t>(in, 0x2E);
        const bool channels_valid = audio::Delay::ValidChannels(channels);
        effect.delay = {.channels = channels_valid ? channels : most,
                        .time = Get<std::uint32_t>(in, 0x34),
                        .time_max = Get<std::uint32_t>(in, 0x30),
                        .sample_rate = Q14(Get<std::int32_t>(in, 0x38)),
                        .in_gain = Q14(Get<std::int32_t>(in, 0x3C)),
                        .feedback = Q14(Get<std::int32_t>(in, 0x40)),
                        .wet = Q14(Get<std::int32_t>(in, 0x44)),
                        .dry = Q14(Get<std::int32_t>(in, 0x48)),
                        .spread = Q14(Get<std::int32_t>(in, 0x4C)),
                        .lowpass = Q14(Get<std::int32_t>(in, 0x50))};
        effect.channels = effect.delay.channels;
        TakeParameterState(effect, Get<std::uint8_t>(in, 0x54), channels_valid, is_new);
    }

    // A reverb's (ReverbInfo::ParameterVersion1 from 0x20), taken as a delay's.
    static void UpdateReverb(Effect& effect, std::span<const std::byte> in, bool is_new) {
        const auto most = Get<std::uint16_t>(in, 0x2C);
        if (!audio::Delay::ValidChannels(most)) {
            return;
        }
        const auto channels = Get<std::uint16_t>(in, 0x2E);
        const bool channels_valid = audio::Delay::ValidChannels(channels);
        effect.reverb = {.channels = channels_valid ? channels : most,
                         .sample_rate = Q14(Get<std::int32_t>(in, 0x30)),
                         .early_mode = Get<std::uint32_t>(in, 0x34),
                         .early_gain = Q14(Get<std::int32_t>(in, 0x38)),
                         .pre_delay = Q14(Get<std::int32_t>(in, 0x3C)),
                         .late_mode = Get<std::uint32_t>(in, 0x40),
                         .late_gain = Q14(Get<std::int32_t>(in, 0x44)),
                         .decay_time = Q14(Get<std::int32_t>(in, 0x48)),
                         .high_frequency_decay_ratio = Q14(Get<std::int32_t>(in, 0x4C)),
                         .colouration = Q14(Get<std::int32_t>(in, 0x50)),
                         .base_gain = Q14(Get<std::int32_t>(in, 0x54)),
                         .wet = Q14(Get<std::int32_t>(in, 0x58)),
                         .dry = Q14(Get<std::int32_t>(in, 0x5C))};
        effect.channels = effect.reverb.channels;
        TakeParameterState(effect, Get<std::uint8_t>(in, 0x60), channels_valid, is_new);
    }

    static void TakeParameterState(Effect& effect, std::uint8_t state, bool channels_valid, bool is_new) {
        if (channels_valid && effect.parameter_state == kParametersUpdated) {
            effect.parameter_state = state;
        }
        if (is_new) {
            effect.parameter_state = kParametersInitialize;
        }
    }

    // A voice channel's resource: its volumes into its mix's buffers (VoiceChannelResource). One
    // newly used starts from its volumes, with no ramp. The resources come in order (the ID each
    // holds is not where it goes: those not in use are all zeros, so their IDs are 0).
    static void UpdateChannelResource(ChannelResource& resource, std::span<const std::byte> in) {
        const bool used = Get<std::uint8_t>(in, 0x64) != 0;
        std::memcpy(resource.volumes.data(), in.data() + 0x04, sizeof resource.volumes);
        if (used && !resource.used) {
            resource.previous = resource.volumes;
        }
        resource.used = used;
    }

    // The mixes (MixInfo): from revision 7 those changed, after a header with their count; before,
    // all of them in order.
    void UpdateMixes(std::span<const std::byte> in) {
        std::size_t at = 0;
        std::size_t count = mixes_.size();
        if (revision_ >= 7) {
            count = Get<std::uint32_t>(in, 0x04);
            at = kMixDirtyHeader;
        }
        for (std::size_t i = 0; i < count && at + kMixIn <= in.size(); ++i, at += kMixIn) {
            const auto mix = in.subspan(at, kMixIn);
            const std::size_t id = revision_ >= 7 ? Get<std::uint32_t>(mix, 0x10) : i;
            if (id >= mixes_.size()) {
                Stop(std::format("mix {} of {}", id, mixes_.size()));
            }
            Mix& to = mixes_[id];
            to.used = Get<std::uint8_t>(mix, 0x0C) != 0;
            to.volume = Get<float>(mix, 0x00);
            to.buffers = std::min(Get<std::uint32_t>(mix, 0x08), kMixBuffersMax);
            to.destination = Get<std::int32_t>(mix, 0x924);
            std::memcpy(to.volumes.data(), mix.data() + 0x24, sizeof to.volumes);
            if (Get<std::uint32_t>(mix, 0x928) != kUnusedSplitter) {
                Unrendered("mixes sent to splitters");
            }
        }
    }

    // A sink (SinkInfo): a device sink's inputs (the final mix's buffers it outputs) and down-mix.
    void UpdateSink(Sink& sink, std::size_t index, std::span<const std::byte> in) const {
        sink.type = Get<std::uint8_t>(in, 0x00);
        if (sink.type != kSinkInvalid && sink.type != kSinkDevice) {
            Stop(std::format("sink {} of type {}: only device sinks are rendered", index, sink.type));
        }
        sink.used = Get<std::uint8_t>(in, 0x01) != 0;
        sink.inputs = std::min(Get<std::uint32_t>(in, 0x120), kMaxChannels);
        for (std::size_t c = 0; c < kMaxChannels; ++c) {
            sink.input[c] = Get<std::uint8_t>(in, 0x124 + c);
        }
        sink.downmix = Get<std::uint8_t>(in, 0x12B) != 0;
        sink.coefficients = audio::kDownmixCoefficients;
        if (sink.downmix) {
            std::memcpy(sink.coefficients.data(), in.data() + 0x12C, sizeof sink.coefficients);
        }
    }

    // A frame: each voice in use as the frame's command generation leaves it, those playing decoded
    // from their wave buffers by the frame's samples at their rate and pitch (Horizon's
    // DecodeFromWaveBuffers) and mixed into their mix's buffers; then each sub-mix's effects and its
    // mix into the mix it names, those furthest from the final mix first; then the final mix's
    // effects and volume, and the device sinks' output.
    bool RenderFrame(std::span<float> frame) {
        const std::size_t count = parameter_.sample_count;
        std::uint32_t total = 0;
        for (Mix& mix : mixes_) {
            mix.offset = total;
            total += mix.used ? mix.buffers : 0;
        }
        std::vector<float> buffers(total * count);
        for (Pool& pool : pools_) {
            pool.used = false;
        }
        for (auto& entry : voices_) {
            Voice& voice = entry.second;
            if (!voice.in_use) {
                continue;
            }
            if (voice.parameter_unmapped || voice.buffer_unmapped) {
                SayOnce("a voice waits until its samples' memory is attached");
                continue;
            }
            VoiceState& state = states_[voice.resource];
            if (voice.is_new) {
                state = {};
                for (std::uint32_t c = 0; c < voice.channel_count; ++c) {
                    ChannelResource& resource = resources_[voice.resources[c]];
                    resource.last = 0;
                    resource.current = 0;
                    resource.history = {};
                }
                voice.filtered = {};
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
                    if (std::ranges::find(state.valid, true) != state.valid.end()) {
                        UsePools(voice, true);
                    }
                    Render(voice, state, buffers);
                    for (std::size_t i = 0; i < kBiquads; ++i) {
                        voice.filtered[i] = voice.biquads[i].enabled;
                    }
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
                    UsePools(voice, false);
                    break;
            }
            voice.previous_volume = voice.volume;
            for (std::uint32_t c = 0; c < voice.channel_count; ++c) {
                ChannelResource& resource = resources_[voice.resources[c]];
                resource.previous = resource.volumes;
            }
        }
        std::vector<std::pair<std::size_t, std::size_t>> sub_mixes;  // (its distance from the final mix, ID)
        for (std::size_t id = 1; id < mixes_.size(); ++id) {
            if (mixes_[id].used) {
                sub_mixes.emplace_back(Distance(id), id);
            }
        }
        std::ranges::sort(sub_mixes, std::greater{});
        for (const auto& sub_mix : sub_mixes) {
            ApplyEffects(sub_mix.second, buffers);
            MixInto(sub_mix.second, buffers);
        }
        const Mix& final_mix = mixes_[kFinalMix];
        if (final_mix.used) {
            ApplyEffects(kFinalMix, buffers);
            for (std::uint32_t i = 0; i < final_mix.buffers; ++i) {
                for (float& sample : Buffer(buffers, final_mix.offset + i)) {
                    sample *= final_mix.volume;
                }
            }
        }
        const bool output = Output(buffers, frame);
        for (Effect& effect : effects_) {
            if (effect.type != 0) {
                effect.usage = effect.enabled ? Usage::kEnabled : Usage::kDisabled;
            }
        }
        ++frames_;
        return output;
    }

    [[nodiscard]] std::span<float> Buffer(std::vector<float>& buffers, std::size_t index) const {
        return std::span(buffers).subspan(index * parameter_.sample_count, parameter_.sample_count);
    }

    // How many mixes a sub-mix's output goes through to reach the final mix (a loop: as many as there
    // are mixes).
    [[nodiscard]] std::size_t Distance(std::size_t id) const {
        std::size_t distance = 0;
        while (id != kFinalMix && distance < mixes_.size()) {
            const std::int32_t next = mixes_[id].destination;
            if (next < 0 || static_cast<std::size_t>(next) >= mixes_.size()) {
                break;
            }
            id = static_cast<std::size_t>(next);
            ++distance;
        }
        return distance;
    }

    // Guest memory of the renderer's attached pools, or none where it is not wholly in one.
    [[nodiscard]] std::span<const std::byte> Guest(std::uint64_t address, std::uint64_t size) const {
        if (PoolOf(address, size) != nullptr) {
            return {static_cast<const std::byte*>(sem_host(address)), size};
        }
        if (size != 0) {
            Unrendered("wave buffers outside the renderer's memory pools");
        }
        return {};
    }

    // A playing voice's frame: its channels decoded as Advance goes through its wave buffers,
    // resampled to the renderer's rate between each channel's two last samples (linearly, the
    // output a sample behind), filtered by the voice's biquad filters, scaled by its volume and mixed
    // by each channel's volumes into its mix's buffers, the volumes ramping from the last frame's.
    void Render(const Voice& voice, VoiceState& state, std::vector<float>& buffers) {
        const std::size_t count = parameter_.sample_count;
        const double ratio = static_cast<double>(voice.sample_rate) / parameter_.sample_rate * voice.pitch;
        const double fraction = state.fraction;
        const double wanted = fraction + (static_cast<double>(count) * ratio);
        const std::uint64_t read = wanted >= 0 && wanted < 1e9 ? static_cast<std::uint64_t>(wanted) : 0;
        std::array<std::vector<float>, kMaxChannels> source;
        for (std::uint32_t c = 0; c < voice.channel_count; ++c) {
            source[c].assign(read, 0.0F);
        }
        Advance(voice, state,
                [&](const WaveBuffer& buffer, std::int64_t first, std::uint32_t samples, std::uint64_t at,
                    bool restart) { Decode(voice, buffer, first, samples, restart, source, at); });
        const Mix* mix = voice.mix >= 0 && static_cast<std::size_t>(voice.mix) < mixes_.size() &&
                                 mixes_[static_cast<std::size_t>(voice.mix)].used
                             ? &mixes_[static_cast<std::size_t>(voice.mix)]
                             : nullptr;
        std::vector<float> channel(count);
        for (std::uint32_t c = 0; c < voice.channel_count; ++c) {
            ChannelResource& resource = resources_[voice.resources[c]];
            const std::vector<float>& from = source[c];
            // The samples resampled between: the two kept from the last frame, then this frame's.
            const auto at = [&](std::uint64_t index) {
                if (index == 0) {
                    return resource.last;
                }
                if (index == 1) {
                    return resource.current;
                }
                return index - 2 < from.size() ? from[index - 2] : 0.0F;
            };
            for (std::size_t k = 0; k < count; ++k) {
                const double position = fraction + (static_cast<double>(k + 1) * ratio);
                const std::uint64_t whole = std::min(position >= 0 ? static_cast<std::uint64_t>(position) : 0, read);
                const auto t = static_cast<float>(position - static_cast<double>(whole));
                channel[k] = at(whole) + ((at(whole + 1) - at(whole)) * std::clamp(t, 0.0F, 1.0F));
            }
            resource.last = at(read);
            resource.current = at(read + 1);
            for (std::size_t i = 0; i < kBiquads; ++i) {
                if (voice.biquads[i].enabled) {
                    if (!voice.filtered[i]) {
                        resource.biquads[i] = {};
                    }
                    audio::ApplyBiquad(channel, voice.biquads[i], resource.biquads[i]);
                }
            }
            audio::ScaleRamp(channel, voice.previous_volume, voice.volume);
            if (mix == nullptr) {
                continue;
            }
            for (std::uint32_t j = 0; j < mix->buffers; ++j) {
                if (resource.previous[j] != 0 || resource.volumes[j] != 0) {
                    audio::MixRamp(Buffer(buffers, mix->offset + j), channel, resource.previous[j],
                                   resource.volumes[j]);
                }
            }
        }
    }

    // Samples [first, first + samples) of a wave buffer, each channel's into its source from `at`.
    // An ADPCM buffer that starts again at its loop takes its state from its context, if it has one.
    void Decode(const Voice& voice, const WaveBuffer& buffer, std::int64_t first, std::uint32_t samples, bool restart,
                std::array<std::vector<float>, kMaxChannels>& source, std::uint64_t at) {
        const std::span<const std::byte> data = Guest(buffer.address, buffer.size);
        const std::uint32_t channels = voice.channel_count;
        const auto pcm = [&]<class T>(float scale) {
            for (std::uint32_t i = 0; i < samples; ++i) {
                for (std::uint32_t c = 0; c < channels; ++c) {
                    const std::uint64_t offset = ((static_cast<std::uint64_t>(first) + i) * channels + c) * sizeof(T);
                    if (offset + sizeof(T) <= data.size()) {
                        source[c][at + i] = static_cast<float>(Get<T>(data, offset)) * scale;
                    }
                }
            }
        };
        switch (voice.format) {
            case kPcm16:
                pcm.operator()<std::int16_t>(1.0F);
                return;
            case kPcm8:
                pcm.operator()<std::int8_t>(256.0F);
                return;
            case kPcmFloat:
                pcm.operator()<float>(32768.0F);
                return;
            case kAdpcm:
                break;
            default:
                Unrendered(std::format("voices of sample format {}", voice.format));
                return;
        }
        if (channels != 1) {
            Unrendered("ADPCM voices of more than one channel");
            return;
        }
        const std::span<const std::byte> parameter = Guest(voice.adpcm_parameter, voice.adpcm_parameter_size);
        audio::AdpcmCoefficients coefficients{};
        if (parameter.size() >= sizeof coefficients) {
            std::memcpy(coefficients.data(), parameter.data(), sizeof coefficients);
        }
        audio::AdpcmHistory& history = resources_[voice.resources[0]].history;
        if (restart && buffer.context != 0) {
            const std::span<const std::byte> context = Guest(buffer.context, buffer.context_size);
            if (context.size() >= 6) {  // its predictor and scale, then the two samples before
                history = {.last = Get<std::int16_t>(context, 2), .before = Get<std::int16_t>(context, 4)};
            }
        }
        for (std::uint32_t i = 0; i < samples; ++i) {
            const std::uint64_t index = static_cast<std::uint64_t>(first) + i;
            if (audio::AdpcmBytes(index + 1) > data.size()) {
                break;
            }
            source[0][at + i] = audio::DecodeAdpcm(data, index, coefficients, history);
        }
    }

    // A mix's effects, in their order: the delays and the reverbs; one of another type, not rendered
    // yet, or disabled (bypassed) copies its input to its output.
    void ApplyEffects(std::size_t id, std::vector<float>& buffers) {
        const Mix& mix = mixes_[id];
        std::vector<Effect*> effects;
        for (Effect& effect : effects_) {
            if (effect.type != 0 && effect.mix == static_cast<std::int32_t>(id)) {
                effects.push_back(&effect);
            }
        }
        std::ranges::stable_sort(effects, {}, &Effect::order);
        for (Effect* effect : effects) {
            if (effect->enabled && effect->type == kEffectDelay) {
                Delay(*effect, mix, buffers);
                continue;
            }
            if (effect->enabled && effect->type == kEffectReverb) {
                Reverb(*effect, mix, buffers);
                continue;
            }
            if (effect->enabled) {
                Unrendered(std::format("effects of type {}", effect->type));
            }
            for (std::uint32_t c = 0; c < effect->channels; ++c) {
                if (effect->input[c] >= mix.buffers || effect->output[c] >= mix.buffers) {
                    continue;
                }
                const std::span<float> input = Buffer(buffers, mix.offset + effect->input[c]);
                const std::span<float> output = Buffer(buffers, mix.offset + effect->output[c]);
                std::ranges::copy(input, output.begin());
            }
        }
    }

    // An enabled delay: its lines made (again) or its gains taken as its parameter state says,
    // then this frame of its channels.
    void Delay(Effect& effect, const Mix& mix, std::vector<float>& buffers) {
        if (effect.parameter_state == kParametersInitialize || !effect.delay_lines.initialized()) {
            effect.delay_lines.Initialize(effect.delay);
        } else if (effect.parameter_state == kParametersUpdate) {
            effect.delay_lines.SetGains(effect.delay);
        }
        Process(effect, mix, buffers, effect.delay_lines, effect.delay);
    }

    // An enabled reverb, the same way. Its pre-delay line is longer from revision 3.
    void Reverb(Effect& effect, const Mix& mix, std::vector<float>& buffers) {
        if (effect.parameter_state == kParametersInitialize || !effect.reverb_lines.initialized()) {
            effect.reverb_lines.Initialize(effect.reverb, revision_ >= 3);
        } else if (effect.parameter_state == kParametersUpdate) {
            effect.reverb_lines.Set(effect.reverb);
        }
        Process(effect, mix, buffers, effect.reverb_lines, effect.reverb);
    }

    // A frame of an effect's channels through its lines, whose parameters are up to date.
    template <class Lines, class Parameters>
    void Process(Effect& effect, const Mix& mix, std::vector<float>& buffers, Lines& lines,
                 const Parameters& parameters) {
        effect.parameter_state = kParametersUpdated;
        std::array<std::span<const float>, kMaxChannels> inputs{};
        std::array<std::span<float>, kMaxChannels> outputs{};
        std::vector<float> none(parameter_.sample_count);  // a channel whose buffer is not the mix's
        std::vector<float> unused(parameter_.sample_count);
        for (std::uint32_t c = 0; c < parameters.channels; ++c) {
            inputs[c] = effect.input[c] < mix.buffers ? Buffer(buffers, mix.offset + effect.input[c]) : none;
            outputs[c] = effect.output[c] < mix.buffers ? Buffer(buffers, mix.offset + effect.output[c]) : unused;
        }
        lines.Process(parameters, std::span(inputs).first(parameters.channels),
                      std::span(outputs).first(parameters.channels));
    }

    // A sub-mix into the mix it names: each of its buffers into each of that one's, by its volume
    // and the volume between the two.
    void MixInto(std::size_t id, std::vector<float>& buffers) {
        const Mix& mix = mixes_[id];
        if (mix.destination < 0 || static_cast<std::size_t>(mix.destination) >= mixes_.size() ||
            static_cast<std::size_t>(mix.destination) == id) {
            return;
        }
        const Mix& destination = mixes_[static_cast<std::size_t>(mix.destination)];
        if (!destination.used) {
            return;
        }
        for (std::uint32_t from = 0; from < mix.buffers; ++from) {
            for (std::uint32_t to = 0; to < destination.buffers; ++to) {
                const float volume = mix.volume * mix.volumes[(std::size_t{from} * kMixBuffersMax) + to];
                if (volume != 0) {
                    audio::Mix(Buffer(buffers, destination.offset + to), Buffer(buffers, mix.offset + from), volume);
                }
            }
        }
    }

    // The device sinks' output: each takes its inputs from the final mix's buffers, down-mixed to
    // stereo from 5.1 (the game's coefficients if it gives them) or a mono one on both sides; their
    // sum is added into the audio clock's frame, resampled to its rate if the renderer's differs.
    // Whether there is a device sink in use.
    bool Output(std::vector<float>& buffers, std::span<float> frame) {
        const std::size_t count = parameter_.sample_count;
        const Mix& final_mix = mixes_[kFinalMix];
        std::vector<float> stereo(count * kAudioChannels);
        bool any = false;
        for (const Sink& sink : sinks_) {
            if (sink.type != kSinkDevice || !sink.used || !final_mix.used || sink.inputs == 0) {
                continue;
            }
            any = true;
            std::array<std::span<float>, kMaxChannels> inputs{};
            for (std::uint32_t c = 0; c < sink.inputs; ++c) {
                if (sink.input[c] < final_mix.buffers) {
                    inputs[c] = Buffer(buffers, final_mix.offset + sink.input[c]);
                }
            }
            const auto sample = [&](std::uint32_t c, std::size_t k) { return inputs[c].empty() ? 0.0F : inputs[c][k]; };
            for (std::size_t k = 0; k < count; ++k) {
                audio::Stereo out{};
                if (sink.inputs >= kMaxChannels) {
                    std::array<float, kMaxChannels> surround{};
                    for (std::uint32_t c = 0; c < kMaxChannels; ++c) {
                        surround[c] = sample(c, k);
                    }
                    out = audio::Downmix(surround, sink.coefficients);
                } else if (sink.inputs == 1) {
                    out = {.left = sample(0, k), .right = sample(0, k)};
                } else {
                    out = {.left = sample(0, k), .right = sample(1, k)};
                }
                stereo[k * 2] += out.left;
                stereo[(k * 2) + 1] += out.right;
            }
        }
        if (!any) {
            return false;
        }
        if (stereo.size() == frame.size()) {
            audio::Mix(frame, stereo, 1.0F);
        } else {
            audio::ResampleStereo(stereo, last_output_, frame);
        }
        return true;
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

    // Goes through a voice's wave buffers by a frame's samples at its rate and pitch, handing each run
    // of samples taken from one buffer to `consume` (the buffer, its first sample, how many, where
    // they go in the frame's, and whether it starts the buffer again at its loop).
    template <class F>
    void Advance(const Voice& voice, VoiceState& state, F&& consume) const {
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
            if (taken != 0) {
                consume(buffer, start + state.offset, taken, read,
                        buffer.loop && state.offset == 0 && state.loop_count > 0);
            }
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

    std::mutex mutex_;  // guards the fields below; the audio clock takes it for each frame
    bool on_clock_ = false;
    bool started_ = false;
    std::uint32_t time_limit_ = 100;
    std::uint64_t frames_ = 0;
    std::vector<Pool> pools_;
    std::map<std::uint32_t, Voice> voices_;  // by ID, those the game has used
    std::vector<VoiceState> states_;         // by channel resource
    std::vector<ChannelResource> resources_;
    std::vector<Effect> effects_;
    std::vector<Mix> mixes_;  // by ID: the final mix, then the sub-mixes
    std::vector<Sink> sinks_;
    audio::Stereo last_output_{};  // the last sample output, which resampling starts from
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
