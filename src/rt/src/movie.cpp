// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/movie.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/platform/fault.h"
#include "biwa/rt/dispatch.h"
#include "biwa/rt/kernel.h"
#include "biwa/rt/nvn.h"
#include "biwa/rt/report.h"

// The SDK's movie decoder (docs/notes/sdk-movie.md), taken over at movie::DecoderImpl. A VP9 video
// decoder that gives its frames to the game's textures (output format 3, mode 2) decodes with
// libvpx: its input buffers are guest memory of the runtime's, each compressed frame is decoded as
// the game sends it, and each frame shown is written into the texture the game names when it takes
// the frame. Every other decoder ends at once: started, its one output buffer is the end of its
// stream; it never asks for input. A game's player then sees that stream end, as when it has played.

namespace biwa::rt::movie {
namespace {

// movie::Status values.
constexpr std::uint32_t kOk = 0;
constexpr std::uint32_t kBadParameter = 0x100B;  // a null pointer, an unknown buffer
constexpr std::uint32_t kTryAgain = 0x100E;      // no buffer now

// movie::DecoderEvents: the game's nn::os::EventType pointers, each signalled when ...
constexpr std::uint64_t kInputEvent = 0;   // ... an input buffer is free,
constexpr std::uint64_t kOutputEvent = 8;  // ... an output buffer is there (format: 0x10, error: 0x18)

constexpr std::uint32_t kEndOfStream = 4;  // a buffer's flag

// The decoder types, output formats and modes the takeover decodes.
constexpr std::uint32_t kVp9 = 3;
constexpr std::uint32_t kToTexture = 3;    // DecoderOutputFormat: into the game's textures ...
constexpr std::uint32_t kTextureMode = 2;  // ... DecoderMode

constexpr std::int32_t kInputBuffers = 4;
constexpr std::uint64_t kInputSize = 4ULL << 20;  // a compressed frame's bytes at most
constexpr std::size_t kFramesAhead = 4;           // frames in the game's hands or on their way to them, at most

// movie::Buffer (16-byte aligned, 0x30 bytes): the range's offset and size, whether it owns its
// data, the capacity and the data's address.
constexpr std::uint64_t kBufferOffset = 0;
constexpr std::uint64_t kBufferSize = 4;
constexpr std::uint64_t kBufferOwned = 0x10;
constexpr std::uint64_t kBufferCapacity = 0x18;
constexpr std::uint64_t kBufferData = 0x28;

struct Output {
    std::int32_t index = 0;
    std::int64_t time = 0;
    std::uint32_t flags = 0;
    std::shared_ptr<const video::Frame> frame{};  // null for the end
    bool taken = false;                           // given out by AcquireOutputBufferIndex, until released
};

struct Decoder {
    std::uint32_t type = 0;
    std::uint32_t format = 0;
    std::uint32_t mode = 0;
    std::uint64_t events = 0;  // movie::DecoderEvents*, 0 until the game registers it
    bool started = false;
    bool end_pending = false;  // a decoder that ends at once: started, the end is the next output

    // A decoder that decodes. `vp9` is used with `decoding` held, not Decoders::mutex (which may be
    // held when it is taken, not the other way round): a frame takes a while.
    std::unique_ptr<video::Vp9Decoder> vp9{};
    std::unique_ptr<std::mutex> decoding = std::make_unique<std::mutex>();
    std::uint64_t dropped = 0;                // how often what was in flight was dropped (Drop)
    std::vector<std::uint64_t> inputs{};      // the input buffers' guest addresses
    std::deque<std::int32_t> free_inputs{};   // not given out
    std::vector<std::uint8_t> input_given{};  // per input buffer, given out and not yet sent
    std::deque<Output> outputs{};             // in order, until released
    std::int32_t next_output = 0;
    bool ended = false;  // the end of the stream is among the outputs, or was taken
    std::uint64_t frames_decoded = 0;
    std::uint64_t frames_shown = 0;
    std::uint32_t width = 0;  // the last frame's
    std::uint32_t height = 0;
    std::uint32_t stride = 0;  // the NV12 planes' stride in the game's texture, once one was shown

    [[nodiscard]] bool Decodes() const { return vp9 != nullptr; }
};

struct Decoders {
    std::mutex mutex;
    std::map<std::uint64_t, std::shared_ptr<Decoder>> by_address;  // movie::DecoderImpl* -> its decoder
    std::vector<std::uint64_t> spare_inputs;                       // input buffers of decoders gone, to use again
    std::uint64_t strings = 0;                                     // the MediaData keys, in guest memory
    std::map<std::string, std::uint64_t, std::less<>> keys;
    bool told_skipped = false;
    bool told_decoding = false;
    std::string last_problem;
    Host host;
};

Decoders& All() {
    static Decoders decoders;
    return decoders;
}

template <class T>
void Store(std::uint64_t address, const T& value) {
    std::memcpy(sem_host(address), &value, sizeof value);
}

std::uint64_t LoadAddress(std::uint64_t address) {
    std::uint64_t value = 0;
    std::memcpy(&value, sem_host(address), sizeof value);
    return value;
}

void Tell(std::string_view message) { platform::WriteError(std::format("biwa: movies: {}\n", message)); }

// Tells of a problem once in a row (a movie's every frame would repeat it).
void TellProblem(Decoders& all, std::string problem) {
    if (problem != all.last_problem) {
        Tell(problem);
        all.last_problem = std::move(problem);
    }
}

void Return(BiwaCpu* c, std::uint32_t status) { c->x[0] = status; }

// What the decoders signal after their lock is released: the events' guest addresses.
using Signals = std::vector<std::uint64_t>;

void Signal(Signals& signals, const Decoder& decoder, std::uint64_t which) {
    if (decoder.events != 0) {
        if (const std::uint64_t event = LoadAddress(decoder.events + which); event != 0) {
            signals.push_back(event);
        }
    }
}

// Signals `signals` with the game's own nn::os::SignalEvent, keeping c's x0.
void Send(BiwaCpu* c, const Signals& signals) {
    if (signals.empty()) {
        return;
    }
    const std::uint64_t status = c->x[0];
    const std::uint64_t signal = FunctionSymbol("_ZN2nn2os11SignalEventEPNS0_9EventTypeE");
    if (signal != 0) {
        for (const std::uint64_t event : signals) {
            const std::array<std::uint64_t, 1> arguments = {event};
            CallGuest(*c, signal, arguments);
        }
    }
    c->x[0] = status;
}

// Runs `serve` on the decoder at c's x0 with the lock held, then signals what it asked for;
// kBadParameter where there is no decoder.
template <class Serve>
void WithDecoder(BiwaCpu* c, Serve&& serve) {
    Decoders& all = All();
    Signals signals;
    {
        const std::scoped_lock lock(all.mutex);
        const auto found = all.by_address.find(c->x[0]);
        Return(c, found == all.by_address.end() ? kBadParameter : serve(all, *found->second, signals));
    }
    Send(c, signals);
}

void QueueEnd(Decoder& decoder, std::int64_t time, Signals& signals) {
    if (!std::exchange(decoder.ended, true)) {
        decoder.outputs.push_back({.index = decoder.next_output++, .time = time, .flags = kEndOfStream});
        Signal(signals, decoder, kOutputEvent);
    }
}

// How many input buffers the game may have now: the free ones, as long as the decoder is started and
// not ended, and while the frames that wait and the buffers the game holds (each a frame to come)
// stay within kFramesAhead.
std::size_t InputsWanted(const Decoder& decoder) {
    if (!decoder.started || decoder.ended) {
        return 0;
    }
    const std::size_t held = decoder.inputs.size() - decoder.free_inputs.size();
    const std::size_t ahead = decoder.outputs.size() + held;
    return ahead < kFramesAhead ? std::min(kFramesAhead - ahead, decoder.free_inputs.size()) : 0;
}

// Forgets what is in flight (Flush, Stop, Reset): every input buffer is free again.
void Drop(Decoder& decoder) {
    ++decoder.dropped;
    decoder.outputs.clear();
    decoder.free_inputs.clear();
    for (std::int32_t i = 0; i < static_cast<std::int32_t>(decoder.inputs.size()); ++i) {
        decoder.free_inputs.push_back(i);
    }
    std::ranges::fill(decoder.input_given, std::uint8_t{0});
    decoder.ended = false;
    if (decoder.vp9) {
        const std::scoped_lock lock(*decoder.decoding);
        if (const Status reset = decoder.vp9->Reset(); !reset) {
            Tell(reset.error().message());
        }
    }
}

// The guest address of `key` as a C string the game's MediaData can be given.
Result<std::uint64_t> Key(Decoders& all, std::string_view key) {
    if (const auto found = all.keys.find(key); found != all.keys.end()) {
        return found->second;
    }
    constexpr std::uint64_t kStrings = 0x1000;
    std::uint64_t used = 0;
    for (const auto& [name, address] : all.keys) {
        used += name.size() + 1;
    }
    if (all.strings == 0) {
        Result<std::uint64_t> mapped = all.host.map_data(kStrings);
        if (!mapped) {
            return mapped;
        }
        all.strings = *mapped;
    }
    if (used + key.size() + 1 > kStrings) {
        return Fail(Errc::kInternal, "no room for the movie decoder's MediaData keys");
    }
    const std::uint64_t address = all.strings + used;
    std::memcpy(sem_host(address), key.data(), key.size());
    Store(address + key.size(), std::uint8_t{0});
    all.keys.emplace(std::string(key), address);
    return address;
}

// Sets the game's MediaData's integers with its own movie::MediaData::SetInt32.
void SetInts(BiwaCpu* c, std::uint64_t media, std::span<const std::pair<std::string_view, std::int32_t>> values) {
    Decoders& all = All();
    std::vector<std::pair<std::uint64_t, std::int32_t>> keyed;
    {
        const std::scoped_lock lock(all.mutex);
        for (const auto& [key, value] : values) {
            Result<std::uint64_t> address = Key(all, key);
            if (!address) {
                TellProblem(all, address.error().message());
                return;
            }
            keyed.emplace_back(*address, value);
        }
    }
    const std::uint64_t set = FunctionSymbol("_ZN5movie9MediaData8SetInt32EPKci");
    if (set == 0) {
        return;
    }
    const std::uint64_t status = c->x[0];
    for (const auto& [key, value] : keyed) {
        const std::array<std::uint64_t, 3> arguments = {media, key, static_cast<std::uint32_t>(value)};
        CallGuest(*c, set, arguments);
    }
    c->x[0] = status;
}

// The frame in the game's texture: in a linear R8 texture, the NV12 planes in its memory, its pitch
// apart, the chroma's below the luma's, as the SDK's decoder copies them (its texture and any other
// over the same memory, such as the chroma's, then read them); in any other, its texels written on
// the GPU. Returns the planes' stride in the texture.
Result<std::uint32_t> ShowInNvn(std::uint64_t texture, const video::Frame& frame) {
    nvn::Nvn* nvn = nvn::InstalledNvn();
    if (nvn == nullptr) {
        return Fail(Errc::kUnsupported, "no NVN to show a frame with");
    }
    Result<nvn::TextureFacts> facts = nvn::TextureFactsOf(*nvn, texture);
    if (!facts) {
        return std::unexpected(std::move(facts).error());
    }
    const gpu::TextureDesc& desc = facts->desc;
    {  // Once for each kind of texture, what the frames go into.
        static std::mutex telling;
        static std::tuple<std::uint32_t, std::uint32_t, gpu::Format, std::uint32_t> told{};
        const std::scoped_lock lock(telling);
        if (const std::tuple kind{desc.width, desc.height, desc.format, facts->pitch}; kind != told) {
            told = kind;
            Tell(std::format(
                "{} x {} frames go into {} x {} textures of format {} ({})", frame.width, frame.height, desc.width,
                desc.height, static_cast<int>(desc.format),
                facts->pitch != 0 ? std::format("linear, rows {} bytes apart", facts->pitch) : "block-linear"));
        }
    }
    if (desc.format == gpu::Format::kR8Unorm && facts->pitch != 0) {
        const std::uint32_t rows = frame.height + ((frame.height + 1) / 2);
        if (facts->pitch < frame.stride || static_cast<std::uint64_t>(facts->pitch) * rows > facts->room) {
            return Failf(Errc::kInvalidArgument, "a {} x {} frame does not fit rows {} bytes apart in {} bytes",
                         frame.width, frame.height, facts->pitch, facts->room);
        }
        auto* out = static_cast<std::byte*>(sem_host(facts->storage));
        for (std::size_t row = 0; row < rows; ++row) {
            std::memcpy(out + (row * facts->pitch), frame.nv12.data() + (row * frame.stride), frame.stride);
        }
        return facts->pitch;
    }
    std::uint32_t rows = 0;
    Result<std::vector<std::byte>> texels = FrameTexels(frame, desc, rows);
    if (!texels) {
        return std::unexpected(std::move(texels).error());
    }
    const std::uint32_t row_length = desc.format == gpu::Format::kR8Unorm ? frame.stride : frame.width;
    BIWA_RETURN_IF_ERROR(nvn::WriteTexture(*nvn, texture, std::move(*texels), row_length,
                                           std::min(row_length, desc.width), std::min(rows, desc.height)));
    return frame.stride;
}

Host DefaultHost() {
    return {.map_data = [](std::uint64_t size) -> Result<std::uint64_t> {
                Kernel* kernel = InstalledKernel();
                if (kernel == nullptr) {
                    return Fail(Errc::kUnsupported, "no kernel to map the movie decoder's buffers");
                }
                return kernel->MapRuntimeData(size);
            },
            .show = ShowInNvn};
}

// A decoder of `type`, `format` and `mode` for the DecoderImpl at `address`: a VP9 decoder into
// textures decodes, given its input buffers; any other ends each stream at once.
void Create(Decoders& all, std::uint64_t address, std::uint32_t type, std::uint32_t format, std::uint32_t mode) {
    if (!all.host.map_data) {
        all.host = DefaultHost();
    }
    Decoder decoder{.type = type, .format = format, .mode = mode};
    if (type == kVp9 && format == kToTexture && mode == kTextureMode) {
        const unsigned threads = std::clamp(std::thread::hardware_concurrency() / 2, 1U, 4U);
        Result<std::unique_ptr<video::Vp9Decoder>> vp9 = video::Vp9Decoder::Create(threads);
        while (vp9 && decoder.inputs.size() < static_cast<std::size_t>(kInputBuffers)) {
            if (!all.spare_inputs.empty()) {
                decoder.inputs.push_back(all.spare_inputs.back());
                all.spare_inputs.pop_back();
                continue;
            }
            Result<std::uint64_t> mapped = all.host.map_data(kInputSize);
            if (!mapped) {
                vp9 = std::unexpected(std::move(mapped).error());
                break;
            }
            decoder.inputs.push_back(*mapped);
        }
        if (vp9) {
            decoder.vp9 = std::move(*vp9);
            decoder.input_given.assign(decoder.inputs.size(), 0);
            Drop(decoder);
            if (!std::exchange(all.told_decoding, true)) {
                Tell("decoding VP9 with libvpx");
            }
        } else {
            all.spare_inputs.insert(all.spare_inputs.end(), decoder.inputs.begin(), decoder.inputs.end());
            decoder.inputs.clear();
            TellProblem(all, std::format("a VP9 decoder ends each movie at once: {}", vp9.error().message()));
        }
    } else if (!std::exchange(all.told_skipped, true)) {
        Tell(std::format("decoder type {} (output format {}, mode {}) is not decoded: each stream of it ends at once",
                         type, format, mode));
    }
    all.by_address[address] = std::make_shared<Decoder>(std::move(decoder));
}

// The output `index` of the decoder given out and not yet released, or null.
Output* TakenOutput(Decoder& decoder, std::int32_t index) {
    const auto found = std::ranges::find_if(
        decoder.outputs, [&](const Output& output) { return output.taken && output.index == index; });
    return found == decoder.outputs.end() ? nullptr : &*found;
}

// The texture a game's output buffer names: its data, an NVNtexture*.
std::uint64_t BufferData(std::uint64_t buffer) { return LoadAddress(buffer + kBufferData); }

}  // namespace

Result<std::vector<std::byte>> FrameTexels(const video::Frame& frame, const gpu::TextureDesc& desc,
                                           std::uint32_t& rows) {
    switch (desc.format) {
        case gpu::Format::kRgba8Unorm:
        case gpu::Format::kRgba8Srgb: {
            // BT.709, limited range, as VP9 movies are encoded.
            rows = frame.height;
            std::vector<std::byte> texels(static_cast<std::size_t>(frame.width) * frame.height * 4);
            const std::byte* chroma = frame.nv12.data() + (static_cast<std::size_t>(frame.stride) * frame.height);
            for (std::size_t y = 0; y < frame.height; ++y) {
                const std::byte* luma = frame.nv12.data() + (y * frame.stride);
                const std::byte* uv = chroma + ((y / 2) * frame.stride);
                std::byte* out = texels.data() + (y * frame.width * 4);
                for (std::size_t x = 0; x < frame.width; ++x) {
                    const int l = (static_cast<int>(luma[x]) - 16) * 76309;  // 255/219, 16.16
                    const int u = static_cast<int>(uv[x & ~std::size_t{1}]) - 128;
                    const int v = static_cast<int>(uv[(x & ~std::size_t{1}) + 1]) - 128;
                    const auto clamp = [](int value) {
                        return static_cast<std::byte>(std::clamp((value + 0x8000) >> 16, 0, 255));
                    };
                    out[(4 * x) + 0] = clamp(l + (117489 * v));
                    out[(4 * x) + 1] = clamp(l - (13975 * u) - (34925 * v));
                    out[(4 * x) + 2] = clamp(l + (138438 * u));
                    out[(4 * x) + 3] = std::byte{0xFF};
                }
            }
            return texels;
        }
        case gpu::Format::kR8Unorm:
            // The NV12 bytes themselves, as many rows as fit.
            rows = std::min(desc.height, frame.height + ((frame.height + 1) / 2));
            return std::vector<std::byte>(frame.nv12.begin(),
                                          frame.nv12.begin() + (static_cast<std::ptrdiff_t>(frame.stride) * rows));
        default:
            return Failf(Errc::kUnsupported, "a frame for a texture of format {}", static_cast<int>(desc.format));
    }
}

Result<std::uint32_t> ShowInGameTexture(std::uint64_t texture, const video::Frame& frame) {
    return ShowInNvn(texture, frame);
}

void SetHost(Host host) {
    Decoders& all = All();
    const std::scoped_lock lock(all.mutex);
    all.host = std::move(host);
}

void Forget() {
    Decoders& all = All();
    const std::scoped_lock lock(all.mutex);
    all.by_address.clear();
    all.spare_inputs.clear();
    all.strings = 0;
    all.keys.clear();
    all.told_skipped = false;
    all.told_decoding = false;
    all.last_problem.clear();
    all.host = DefaultHost();
}

}  // namespace biwa::rt::movie

namespace movie = biwa::rt::movie;

extern "C" {

// DecoderImpl(this, DecoderType, DecoderOutputFormat, DecoderMode, int priority)
void biwa_movie_decoder_create(BiwaCpu* c, uint64_t /*ret*/) {
    movie::Decoders& all = movie::All();
    const std::scoped_lock lock(all.mutex);
    movie::Create(all, c->x[0], static_cast<std::uint32_t>(c->x[1]), static_cast<std::uint32_t>(c->x[2]),
                  static_cast<std::uint32_t>(c->x[3]));
}

void biwa_movie_decoder_destroy(BiwaCpu* c, uint64_t /*ret*/) {
    movie::Decoders& all = movie::All();
    const std::scoped_lock lock(all.mutex);
    const auto found = all.by_address.find(c->x[0]);
    if (found != all.by_address.end()) {
        const movie::Decoder& decoder = *found->second;
        all.spare_inputs.insert(all.spare_inputs.end(), decoder.inputs.begin(), decoder.inputs.end());
        if (decoder.frames_decoded != 0) {  // the game's player skips the frames that come too late
            movie::Tell(std::format("a movie is over: {} frames decoded, {} shown", decoder.frames_decoded,
                                    decoder.frames_shown));
        }
        all.by_address.erase(found);
    }
}

void biwa_movie_decoder_register_client_events(BiwaCpu* c, uint64_t /*ret*/) {
    const std::uint64_t events = c->x[1];
    movie::WithDecoder(c, [&](movie::Decoders&, movie::Decoder& decoder, movie::Signals&) {
        decoder.events = events;
        return movie::kOk;
    });
}

// Start: a decoder that decodes has its input buffers free; one that ends at once has the end of
// its stream as its first output. The game hears of either.
void biwa_movie_decoder_start(BiwaCpu* c, uint64_t /*ret*/) {
    movie::WithDecoder(c, [](movie::Decoders&, movie::Decoder& decoder, movie::Signals& signals) {
        decoder.started = true;
        if (decoder.Decodes()) {
            movie::Drop(decoder);
            movie::Signal(signals, decoder, movie::kInputEvent);
        } else {
            decoder.end_pending = true;
            movie::Signal(signals, decoder, movie::kOutputEvent);
        }
        return movie::kOk;
    });
}

// Stop and Reset: nothing more comes out until a start.
void biwa_movie_decoder_stop(BiwaCpu* c, uint64_t /*ret*/) {
    movie::WithDecoder(c, [](movie::Decoders&, movie::Decoder& decoder, movie::Signals&) {
        decoder.started = false;
        decoder.end_pending = false;
        if (decoder.Decodes()) {
            movie::Drop(decoder);
        }
        return movie::kOk;
    });
}

// Flush (a seek): what is in flight goes, decoding starts again from the next key frame; the
// input buffers are free again. A decoder that ends at once keeps its end: nothing else would come.
void biwa_movie_decoder_flush(BiwaCpu* c, uint64_t /*ret*/) {
    movie::WithDecoder(c, [](movie::Decoders&, movie::Decoder& decoder, movie::Signals& signals) {
        if (decoder.Decodes()) {
            movie::Drop(decoder);
            if (decoder.started) {
                movie::Signal(signals, decoder, movie::kInputEvent);
            }
        }
        return movie::kOk;
    });
}

// Configure, GetLastError: nothing to do.
void biwa_movie_decoder_ok(BiwaCpu* c, uint64_t /*ret*/) {
    movie::WithDecoder(c, [](movie::Decoders&, movie::Decoder&, movie::Signals&) { return movie::kOk; });
}

// AcquireInputBufferIndex(int* index, int* remaining): a free input buffer while the decoder wants
// input (started, before the end, with room for what it decodes), else none.
void biwa_movie_decoder_acquire_input(BiwaCpu* c, uint64_t /*ret*/) {
    const std::uint64_t index = c->x[1];
    const std::uint64_t remaining = c->x[2];
    movie::WithDecoder(c, [&](movie::Decoders&, movie::Decoder& decoder, movie::Signals&) {
        if (index == 0 || remaining == 0) {
            return movie::kBadParameter;
        }
        const std::size_t wanted = decoder.Decodes() ? movie::InputsWanted(decoder) : 0;
        if (wanted == 0) {
            movie::Store(index, std::int32_t{-1});
            movie::Store(remaining, std::int32_t{0});
            return movie::kTryAgain;
        }
        const std::int32_t given = decoder.free_inputs.front();
        decoder.free_inputs.pop_front();
        decoder.input_given[static_cast<std::size_t>(given)] = 1;
        movie::Store(index, given);
        movie::Store(remaining, static_cast<std::int32_t>(wanted - 1));
        return movie::kOk;
    });
}

// GetInputBuffer(int index, movie::Buffer*): the buffer's memory, empty.
void biwa_movie_decoder_get_input_buffer(BiwaCpu* c, uint64_t /*ret*/) {
    const auto index = static_cast<std::int32_t>(c->x[1]);
    const std::uint64_t buffer = c->x[2];
    movie::WithDecoder(c, [&](movie::Decoders&, movie::Decoder& decoder, movie::Signals&) {
        if (buffer == 0 || index < 0 || static_cast<std::size_t>(index) >= decoder.inputs.size() ||
            decoder.input_given[static_cast<std::size_t>(index)] == 0) {
            return movie::kBadParameter;
        }
        movie::Store(buffer + movie::kBufferOffset, std::int32_t{0});
        movie::Store(buffer + movie::kBufferSize, std::int32_t{0});
        movie::Store(buffer + movie::kBufferOwned, std::uint8_t{0});
        movie::Store(buffer + movie::kBufferCapacity, movie::kInputSize);
        movie::Store(buffer + movie::kBufferData, decoder.inputs[static_cast<std::size_t>(index)]);
        return movie::kOk;
    });
}

// SendInputBufferForDecode(int index, int offset, int size, int64 time, uint32 flags): the bytes are
// decoded at once, on this thread, and the buffer is free again; the end-of-stream flag ends the
// stream after them. A frame libvpx cannot decode ends the stream too (the game's player then ends
// the movie rather than waits).
void biwa_movie_decoder_send_input(BiwaCpu* c, uint64_t /*ret*/) {
    const auto index = static_cast<std::int32_t>(c->x[1]);
    const auto offset = static_cast<std::int32_t>(c->x[2]);
    const auto size = static_cast<std::int32_t>(c->x[3]);
    const auto time = static_cast<std::int64_t>(c->x[4]);
    const auto flags = static_cast<std::uint32_t>(c->x[5]);
    movie::Decoders& all = movie::All();
    std::shared_ptr<movie::Decoder> decoder;
    std::uint64_t dropped = 0;
    std::uint64_t input = 0;
    bool ended = false;
    {
        const std::scoped_lock lock(all.mutex);
        const auto found = all.by_address.find(c->x[0]);
        if (found == all.by_address.end()) {
            return movie::Return(c, movie::kBadParameter);
        }
        decoder = found->second;
        if (!decoder->Decodes()) {
            return movie::Return(c, movie::kOk);
        }
        if (index < 0 || static_cast<std::size_t>(index) >= decoder->inputs.size() ||
            decoder->input_given[static_cast<std::size_t>(index)] == 0 || offset < 0 || size < 0 ||
            static_cast<std::uint64_t>(offset) + static_cast<std::uint64_t>(size) > movie::kInputSize) {
            return movie::Return(c, movie::kBadParameter);
        }
        decoder->input_given[static_cast<std::size_t>(index)] = 0;
        input = decoder->inputs[static_cast<std::size_t>(index)] + static_cast<std::uint64_t>(offset);
        dropped = decoder->dropped;
        ended = decoder->ended;
    }

    // Decoded with only the decoder's own lock held: the game's other threads take and show the
    // frames before this one meanwhile.
    std::vector<std::shared_ptr<const biwa::rt::video::Frame>> frames;
    biwa::Status decoded{};
    if (size > 0 && !ended) {
        const std::scoped_lock lock(*decoder->decoding);
        decoded = decoder->vp9->Decode(
            std::span(static_cast<const std::byte*>(sem_host(input)), static_cast<std::size_t>(size)));
        while (std::optional<biwa::rt::video::Frame> frame = decoder->vp9->Next()) {
            frames.push_back(std::make_shared<const biwa::rt::video::Frame>(std::move(*frame)));
        }
    }

    movie::Signals signals;
    {
        const std::scoped_lock lock(all.mutex);
        if (decoder->dropped == dropped) {  // no flush or stop meanwhile
            decoder->free_inputs.push_back(index);
            for (std::shared_ptr<const biwa::rt::video::Frame>& frame : frames) {
                ++decoder->frames_decoded;
                decoder->width = frame->width;
                decoder->height = frame->height;
                decoder->outputs.push_back(
                    {.index = decoder->next_output++, .time = time, .flags = 0, .frame = std::move(frame)});
            }
            if (!frames.empty()) {
                movie::Signal(signals, *decoder, movie::kOutputEvent);
            }
            if (!decoded) {
                movie::TellProblem(all, std::format("a movie ends early: {}", decoded.error().message()));
            }
            if (!decoded || (flags & movie::kEndOfStream) != 0) {
                movie::QueueEnd(*decoder, time, signals);
            }
            if (movie::InputsWanted(*decoder) > 0) {
                movie::Signal(signals, *decoder, movie::kInputEvent);
            }
        }
        movie::Return(c, movie::kOk);
    }
    movie::Send(c, signals);
}

// AcquireOutputBufferIndex(int* index, int64_t* time, uint32_t* flags, int* remaining): the next
// output not yet given out (a decoder that ends at once: the end, once started), else none.
void biwa_movie_decoder_acquire_output(BiwaCpu* c, uint64_t /*ret*/) {
    const std::uint64_t index = c->x[1];
    const std::uint64_t time = c->x[2];
    const std::uint64_t flags = c->x[3];
    const std::uint64_t remaining = c->x[4];
    movie::WithDecoder(c, [&](movie::Decoders&, movie::Decoder& decoder, movie::Signals&) {
        if (index == 0 || time == 0 || flags == 0 || remaining == 0) {
            return movie::kBadParameter;
        }
        const auto none = [&] {
            movie::Store(index, std::int32_t{-1});
            movie::Store(time, std::int64_t{0});
            movie::Store(flags, 0U);
            movie::Store(remaining, std::int32_t{0});
            return movie::kTryAgain;
        };
        if (!decoder.Decodes()) {
            if (!std::exchange(decoder.end_pending, false)) {
                return none();
            }
            movie::Store(index, std::int32_t{0});
            movie::Store(time, std::int64_t{0});
            movie::Store(flags, movie::kEndOfStream);
            movie::Store(remaining, std::int32_t{0});
            return movie::kOk;
        }
        const auto next =
            std::ranges::find_if(decoder.outputs, [](const movie::Output& output) { return !output.taken; });
        if (next == decoder.outputs.end()) {
            return none();
        }
        next->taken = true;
        movie::Store(index, next->index);
        movie::Store(time, next->time);
        movie::Store(flags, next->flags);
        movie::Store(remaining,
                     static_cast<std::int32_t>(std::count_if(
                         next + 1, decoder.outputs.end(), [](const movie::Output& output) { return !output.taken; })));
        return movie::kOk;
    });
}

// GetOutputBuffer(int index, movie::Buffer*): the frame goes into the texture the buffer's data
// names (an NVNtexture*), as the SDK's decoder in this mode copies it there. An output without a
// frame (the end) has nothing to give.
void biwa_movie_decoder_get_output_buffer(BiwaCpu* c, uint64_t /*ret*/) {
    const auto index = static_cast<std::int32_t>(c->x[1]);
    const std::uint64_t buffer = c->x[2];
    movie::Decoders& all = movie::All();
    std::shared_ptr<movie::Decoder> decoder;
    std::shared_ptr<const biwa::rt::video::Frame> frame;
    std::function<biwa::Result<std::uint32_t>(std::uint64_t, const biwa::rt::video::Frame&)> show;
    {
        const std::scoped_lock lock(all.mutex);
        const auto found = all.by_address.find(c->x[0]);
        if (found != all.by_address.end()) {
            decoder = found->second;
            const movie::Output* output = decoder->Decodes() ? movie::TakenOutput(*decoder, index) : nullptr;
            frame = output != nullptr ? output->frame : nullptr;
        }
        if (buffer == 0 || frame == nullptr) {
            return movie::Return(c, movie::kBadParameter);
        }
        show = all.host.show;
    }
    // Shown without the lock: the next frames are decoded meanwhile.
    const biwa::Result<std::uint32_t> shown = show(movie::BufferData(buffer), *frame);
    const std::scoped_lock lock(all.mutex);
    if (shown) {
        ++decoder->frames_shown;
        decoder->stride = *shown;
    } else {
        movie::TellProblem(all, std::format("a frame is not shown: {}", shown.error().message()));
    }
    movie::Return(c, movie::kOk);
}

// GetOutputBufferFormat(int index, movie::MediaData*): the frame's size, and where its planes are in
// the game's texture (the keys the SDK's decoder sets): the stride of the last texture shown, or
// the frame's own before one is.
void biwa_movie_decoder_get_output_buffer_format(BiwaCpu* c, uint64_t /*ret*/) {
    const auto index = static_cast<std::int32_t>(c->x[1]);
    const std::uint64_t media = c->x[2];
    std::optional<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> size;
    movie::WithDecoder(c, [&](movie::Decoders&, movie::Decoder& decoder, movie::Signals&) {
        movie::Output* output = decoder.Decodes() ? movie::TakenOutput(decoder, index) : nullptr;
        if (media == 0 || output == nullptr || !output->frame) {
            return movie::kBadParameter;
        }
        size.emplace(output->frame->width, output->frame->height,
                     decoder.stride != 0 ? decoder.stride : output->frame->stride);
        return movie::kOk;
    });
    if (size) {
        const auto [width, height, stride] = *size;
        const auto w = static_cast<std::int32_t>(width);
        const auto h = static_cast<std::int32_t>(height);
        const auto s = static_cast<std::int32_t>(stride);
        const std::array<std::pair<std::string_view, std::int32_t>, 8> values = {{{"width", w},
                                                                                  {"height", h},
                                                                                  {"crop-width", w},
                                                                                  {"crop-height", h},
                                                                                  {"nv12-y-stride", s},
                                                                                  {"nv12-uv-stride", s},
                                                                                  {"nv12-y-offset", 0},
                                                                                  {"nv12-uv-offset", s * h}}};
        movie::SetInts(c, media, values);
    }
}

// GetOutputBuffer(int index, movie::Buffer*, movie::MediaData*): both of the above.
void biwa_movie_decoder_get_output_buffer_and_format(BiwaCpu* c, uint64_t ret) {
    const std::uint64_t self = c->x[0];
    const std::uint64_t index = c->x[1];
    const std::uint64_t media = c->x[3];
    biwa_movie_decoder_get_output_buffer(c, ret);
    if (c->x[0] == movie::kOk) {
        c->x[0] = self;
        c->x[1] = index;
        c->x[2] = media;
        biwa_movie_decoder_get_output_buffer_format(c, ret);
    }
}

// GetOutputFormat(movie::MediaData*): the last frame's size, once there is one.
void biwa_movie_decoder_get_output_format(BiwaCpu* c, uint64_t /*ret*/) {
    const std::uint64_t media = c->x[1];
    std::optional<std::pair<std::uint32_t, std::uint32_t>> size;
    movie::WithDecoder(c, [&](movie::Decoders&, movie::Decoder& decoder, movie::Signals&) {
        if (media == 0) {
            return movie::kBadParameter;
        }
        if (decoder.width != 0) {
            size.emplace(decoder.width, decoder.height);
        }
        return movie::kOk;
    });
    if (size) {
        const std::array<std::pair<std::string_view, std::int32_t>, 2> values = {
            {{"width", static_cast<std::int32_t>(size->first)}, {"height", static_cast<std::int32_t>(size->second)}}};
        movie::SetInts(c, media, values);
    }
}

// ReleaseOutputBufferIndex(int index): the output goes; the decoder may want input again.
void biwa_movie_decoder_release_output(BiwaCpu* c, uint64_t /*ret*/) {
    const auto index = static_cast<std::int32_t>(c->x[1]);
    movie::WithDecoder(c, [&](movie::Decoders&, movie::Decoder& decoder, movie::Signals& signals) {
        if (!decoder.Decodes()) {
            return movie::kOk;
        }
        const auto found = std::ranges::find_if(
            decoder.outputs, [&](const movie::Output& output) { return output.taken && output.index == index; });
        if (found == decoder.outputs.end()) {
            return movie::kBadParameter;
        }
        decoder.outputs.erase(found);
        // Whether or not the game asked for input in vain before: it may hold none now, and asks
        // again only when told.
        if (movie::InputsWanted(decoder) > 0) {
            movie::Signal(signals, decoder, movie::kInputEvent);
        }
        return movie::kOk;
    });
}

// GetOutputBufferSize(int*, int*): no buffers of the host's (the frames go into the game's
// textures).
void biwa_movie_decoder_output_buffer_size(BiwaCpu* c, uint64_t /*ret*/) {
    const std::uint64_t first = c->x[1];
    const std::uint64_t second = c->x[2];
    movie::WithDecoder(c, [&](movie::Decoders&, movie::Decoder&, movie::Signals&) {
        for (const std::uint64_t at : {first, second}) {
            if (at != 0) {
                movie::Store(at, std::int32_t{0});
            }
        }
        return movie::kOk;
    });
}

}  // extern "C"
