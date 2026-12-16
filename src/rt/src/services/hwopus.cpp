// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// hwopus, the hardware Opus decoder (docs/design/08-audio-input-media.md, "Other audio services"),
// on libopus: decoders of one stream (1 or 2 channels) and of several (multistream), at 48, 24,
// 16, 12 or 8 kHz. A packet comes after an 8-byte header (its size and final range, big-endian);
// it decodes into 16-bit samples, the channels interleaved. The work buffer the game lends is
// sized as the console sizes it (Ryujinx's formulas, from the system's) and kept while the decoder
// lives; the decoder's state is Biwa's own.

#include <opus.h>
#include <opus_multistream.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "biwa/rt/kernel.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

constexpr std::size_t kHeaderSize = 8;
constexpr std::size_t kMappingsSize = 0x100;

constexpr std::uint32_t AlignUp(std::uint32_t value, std::uint32_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

constexpr bool ValidRate(std::int32_t rate) {
    return rate == 48000 || rate == 24000 || rate == 16000 || rate == 12000 || rate == 8000;
}

// The sizes of the system's decoder state for 1 or 2 channels.
constexpr std::uint32_t AllocSize(std::uint32_t channels) { return (channels * 0x800 + 0x4803) & ~0x7FFU; }
constexpr std::uint32_t CeltSize(std::uint32_t channels) {
    return ((0x2030 + (120 * 4)) * channels) + (21 * 16) + 0x50;
}
constexpr std::uint32_t DecoderSize(std::uint32_t channels) {
    return (AllocSize(channels) | 0x4C) + 0x2160 + CeltSize(channels);
}
constexpr std::uint32_t MultiStreamDecoderSize(std::uint32_t streams, std::uint32_t coupled) {
    return (AlignUp(DecoderSize(1) - AllocSize(1), 4) * (streams - coupled)) +
           (AlignUp(DecoderSize(2) - AllocSize(2), 4) * coupled) + 0xB90C;
}
// The largest frame's samples (all channels): 40 ms, or 120 ms with large frames.
constexpr std::uint32_t FrameSize(std::uint32_t channels, std::int32_t rate, bool large) {
    return AlignUp(channels * (large ? 5760U : 1920U) / (48000U / static_cast<std::uint32_t>(rate)), 64);
}

struct Parameters {
    std::int32_t rate = 0;
    std::int32_t channels = 0;
    bool large = false;  // frames of up to 120 ms
    bool multistream = false;
    std::int32_t streams = 0;
    std::int32_t coupled = 0;  // stereo streams
    std::array<std::uint8_t, kMappingsSize> mappings{};
};

// Stops for parameters the system refuses.
void Check(const Parameters& parameters, std::string_view command) {
    const bool channels_ok = parameters.multistream ? parameters.channels >= 1 && parameters.channels <= 255
                                                    : parameters.channels == 1 || parameters.channels == 2;
    const bool streams_ok = !parameters.multistream || (parameters.streams >= 1 && parameters.coupled >= 0 &&
                                                        parameters.coupled <= parameters.streams &&
                                                        parameters.streams + parameters.coupled <= 255);
    if (!ValidRate(parameters.rate) || !channels_ok || !streams_ok) {
        StopRequest(std::format("hwopus {}: {} Hz, {} channels, {} streams ({} stereo)", command, parameters.rate,
                                parameters.channels, parameters.streams, parameters.coupled));
    }
}

std::uint32_t WorkBufferSize(const Parameters& parameters) {
    const auto channels = static_cast<std::uint32_t>(parameters.channels);
    const std::uint32_t frame = FrameSize(channels, parameters.rate, parameters.large);
    if (!parameters.multistream) {
        return DecoderSize(channels) + 1536 + frame;
    }
    const auto streams = static_cast<std::uint32_t>(parameters.streams);
    return MultiStreamDecoderSize(streams, static_cast<std::uint32_t>(parameters.coupled)) +
           AlignUp(streams * 1500, 64) + frame;
}

// OpusParameters / OpusParametersEx in the raw data.
Parameters SingleStream(const IpcContext& ctx, bool ex, std::string_view command) {
    Parameters parameters{.rate = ctx.In<std::int32_t>(0),
                          .channels = ctx.In<std::int32_t>(4),
                          .large = ex && ctx.In<std::uint8_t>(8) != 0};
    Check(parameters, command);
    return parameters;
}

// OpusMultiStreamParameters (0x110 bytes) / OpusMultiStreamParametersEx (0x118) in a pointer
// buffer: rate, channels, streams, stereo streams, [large frames, padding,] the channels' mappings.
Parameters MultiStream(const IpcContext& ctx, bool ex, std::string_view command) {
    const std::vector<std::byte> bytes = ctx.Read(ctx.Pointer(0));
    const std::size_t mappings_at = ex ? 0x18 : 0x10;
    if (bytes.size() < mappings_at + kMappingsSize) {
        StopRequest(std::format("hwopus {}: multistream parameters of {:#x} bytes", command, bytes.size()));
    }
    const auto get = [&](std::size_t at) {
        std::int32_t value = 0;
        std::memcpy(&value, bytes.data() + at, sizeof value);
        return value;
    };
    Parameters parameters{.rate = get(0),
                          .channels = get(4),
                          .large = ex && bytes[0x10] != std::byte{0},
                          .multistream = true,
                          .streams = get(8),
                          .coupled = get(12)};
    std::memcpy(parameters.mappings.data(), bytes.data() + mappings_at, kMappingsSize);
    Check(parameters, command);
    return parameters;
}

class Decoder final : public ServiceObject {
   public:
    Decoder(const Parameters& parameters, std::shared_ptr<KernelObject> work_buffer)
        : parameters_(parameters), work_buffer_(std::move(work_buffer)) {
        int error = OPUS_OK;
        if (parameters.multistream) {
            multistream_.reset(opus_multistream_decoder_create(parameters.rate, parameters.channels, parameters.streams,
                                                               parameters.coupled, parameters.mappings.data(), &error));
        } else {
            single_.reset(opus_decoder_create(parameters.rate, parameters.channels, &error));
        }
        if (error != OPUS_OK) {
            StopRequest(std::format("hwopus: a decoder of {} Hz, {} channels: {}", parameters.rate, parameters.channels,
                                    opus_strerror(error)));
        }
    }

    [[nodiscard]] std::string_view Name() const override { return "hwopus IHardwareOpusDecoder"; }

    void Invoke(IpcContext& ctx) override {
        const std::uint32_t command = ctx.command();
        switch (command) {
            case 0:  // DecodeInterleavedOld, the packet in a send buffer -> the samples in a receive buffer,
                     // u32 bytes consumed, u32 samples (per channel)
            case 2:  // DecodeInterleavedForMultiStreamOld
                Decode(ctx, command == 2, false, false);
                return;
            case 4:  // DecodeInterleavedWithPerfOld -> also u64 time taken
            case 5:  // DecodeInterleavedForMultiStreamWithPerfOld
                Decode(ctx, command == 5, false, true);
                return;
            case 6:  // DecodeInterleavedWithPerfAndResetOld(bool reset)
            case 7:  // DecodeInterleavedForMultiStreamWithPerfAndResetOld(bool reset)
            case 8:  // DecodeInterleaved(bool reset), in buffers that may be device memory
            case 9:  // DecodeInterleavedForMultiStream(bool reset)
                Decode(ctx, command % 2 != 0, ctx.In<std::uint8_t>(0) != 0, true);
                return;
            case 1:  // SetContext, a send buffer: the system's decoder keeps nothing from it
            case 3:  // SetContextForMultiStream
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    struct DecoderDeleter {
        void operator()(OpusDecoder* decoder) const { opus_decoder_destroy(decoder); }
    };
    struct MultiStreamDeleter {
        void operator()(OpusMSDecoder* decoder) const { opus_multistream_decoder_destroy(decoder); }
    };

    void Decode(IpcContext& ctx, bool multistream, bool reset, bool perf) {
        if (multistream != parameters_.multistream) {
            StopRequest(std::format("hwopus: a {} decoder asked to decode as a {} one",
                                    parameters_.multistream ? "multistream" : "single-stream",
                                    multistream ? "multistream" : "single-stream"));
        }
        const std::vector<std::byte> in = ctx.Read(ctx.Send(0));
        const GuestBuffer out = ctx.Receive(0);
        if (in.size() < kHeaderSize) {
            StopRequest(std::format("hwopus: a packet of {:#x} bytes, without its header", in.size()));
        }
        std::uint32_t size = 0;
        std::memcpy(&size, in.data(), sizeof size);
        size = __builtin_bswap32(size);
        if (size > in.size() - kHeaderSize) {
            StopRequest(std::format("hwopus: a packet of {:#x} bytes in {:#x}", size, in.size() - kHeaderSize));
        }
        if (reset) {
            if (multistream_) {
                opus_multistream_decoder_ctl(multistream_.get(), OPUS_RESET_STATE);
            } else {
                opus_decoder_ctl(single_.get(), OPUS_RESET_STATE);
            }
        }
        const auto channels = static_cast<std::size_t>(parameters_.channels);
        const auto capacity = static_cast<int>(out.size / (channels * sizeof(std::int16_t)));
        std::vector<opus_int16> samples(static_cast<std::size_t>(capacity) * channels);
        const auto* packet = reinterpret_cast<const unsigned char*>(in.data() + kHeaderSize);
        const auto length = static_cast<opus_int32>(size);
        const int decoded =
            multistream_ ? opus_multistream_decode(multistream_.get(), packet, length, samples.data(), capacity, 0)
                         : opus_decode(single_.get(), packet, length, samples.data(), capacity, 0);
        if (decoded < 0) {
            StopRequest(std::format("hwopus: a packet of {:#x} bytes into room for {} samples: {}", size, capacity,
                                    opus_strerror(decoded)));
        }
        std::vector<std::byte> bytes(static_cast<std::size_t>(decoded) * channels * sizeof(opus_int16));
        std::memcpy(bytes.data(), samples.data(), bytes.size());
        IpcContext::Write(out, bytes);
        ctx.Out(0, static_cast<std::uint32_t>(kHeaderSize + size));
        ctx.Out(4, static_cast<std::uint32_t>(decoded));
        if (perf) {
            ctx.Out(8, std::uint64_t{0});  // the time it took, in microseconds
        }
    }

    const Parameters parameters_;
    const std::shared_ptr<KernelObject> work_buffer_;  // lent while the decoder lives
    std::unique_ptr<OpusDecoder, DecoderDeleter> single_;
    std::unique_ptr<OpusMSDecoder, MultiStreamDeleter> multistream_;
};

class DecoderManager final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "hwopus"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // OpenHardwareOpusDecoder(OpusParameters, u32 work buffer size), its transfer memory
                Open(ctx, SingleStream(ctx, false, "OpenHardwareOpusDecoder"), 8);
                return;
            case 1:  // GetWorkBufferSize(OpusParameters) -> u32
                ctx.Out(0, WorkBufferSize(SingleStream(ctx, false, "GetWorkBufferSize")));
                return;
            case 2:  // OpenHardwareOpusDecoderForMultiStream(u32 work buffer size), its transfer memory, the
                     // parameters in a pointer buffer
                Open(ctx, MultiStream(ctx, false, "OpenHardwareOpusDecoderForMultiStream"), 0);
                return;
            case 3:  // GetWorkBufferSizeForMultiStream, the parameters in a pointer buffer -> u32
                ctx.Out(0, WorkBufferSize(MultiStream(ctx, false, "GetWorkBufferSizeForMultiStream")));
                return;
            case 4:  // OpenHardwareOpusDecoderEx(OpusParametersEx, u32 work buffer size), its transfer memory
                Open(ctx, SingleStream(ctx, true, "OpenHardwareOpusDecoderEx"), 0x10);
                return;
            case 5:  // GetWorkBufferSizeEx(OpusParametersEx) -> u32
            case 8:  // GetWorkBufferSizeExEx: the same
                ctx.Out(0, WorkBufferSize(SingleStream(ctx, true, "GetWorkBufferSizeEx")));
                return;
            case 6:  // OpenHardwareOpusDecoderForMultiStreamEx
                Open(ctx, MultiStream(ctx, true, "OpenHardwareOpusDecoderForMultiStreamEx"), 0);
                return;
            case 7:  // GetWorkBufferSizeForMultiStreamEx
            case 9:  // GetWorkBufferSizeForMultiStreamExEx: the same
                ctx.Out(0, WorkBufferSize(MultiStream(ctx, true, "GetWorkBufferSizeForMultiStreamEx")));
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    // The work buffer, a transfer memory of at least the size the parameters need.
    static void Open(IpcContext& ctx, const Parameters& parameters, std::size_t size_at) {
        const auto size = ctx.In<std::uint32_t>(size_at);
        std::shared_ptr<KernelObject> memory = ctx.CopyHandle(0);
        const auto* transfer = dynamic_cast<const TransferMemory*>(memory.get());
        if (transfer == nullptr || transfer->size() < size || size < WorkBufferSize(parameters)) {
            StopRequest(std::format("hwopus: a work buffer of {:#x} bytes{} for {:#x}", size,
                                    transfer == nullptr ? ", not a transfer memory" : "", WorkBufferSize(parameters)));
        }
        ctx.OutObject(std::make_shared<Decoder>(parameters, std::move(memory)));
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeOpusDecoderManager() { return std::make_shared<DecoderManager>(); }

}  // namespace biwa::rt::services
