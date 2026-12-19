// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/movie.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>

#include "biwa/a64/a64_sem.h"
#include "biwa/platform/fault.h"
#include "biwa/rt/dispatch.h"
#include "biwa/rt/report.h"

// The SDK's movie decoder (docs/notes/sdk-movie.md), taken over at movie::DecoderImpl: until Biwa
// decodes movies, every decoder ends at once. Started, it has one output buffer, the end of its
// stream, and signals the game's event for output; it never asks for input. A game's player then
// sees both of a movie's streams end, as it does when a movie has played.

namespace biwa::rt::movie {
namespace {

// movie::Status values.
constexpr std::uint32_t kOk = 0;
constexpr std::uint32_t kBadParameter = 0x100B;  // a null pointer, an unknown buffer
constexpr std::uint32_t kTryAgain = 0x100E;      // no buffer now

// movie::DecoderEvents: the game's nn::os::EventType pointers, each signalled when ...
constexpr std::uint64_t kOutputEvent = 8;  // ... an output buffer is there (input: 0, format: 0x10, error: 0x18)

constexpr std::uint32_t kEndOfStream = 4;  // an output buffer's flag

struct Decoder {
    std::uint32_t type = 0;
    std::uint64_t events = 0;  // movie::DecoderEvents*, 0 until the game registers it
    bool end_pending = false;  // started: the end is the next output buffer
};

struct Decoders {
    std::mutex mutex;
    std::map<std::uint64_t, Decoder> by_address;  // movie::DecoderImpl* -> its decoder
    bool told = false;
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

void Return(BiwaCpu* c, std::uint32_t status) { c->x[0] = status; }

// Runs `serve` on the decoder at c's x0, with the lock held; kBadParameter where there is none.
template <class Serve>
void WithDecoder(BiwaCpu* c, Serve&& serve) {
    Decoders& all = All();
    const std::scoped_lock lock(all.mutex);
    const auto found = all.by_address.find(c->x[0]);
    Return(c, found == all.by_address.end() ? kBadParameter : serve(found->second));
}

}  // namespace

void Forget() {
    Decoders& all = All();
    const std::scoped_lock lock(all.mutex);
    all.by_address.clear();
    all.told = false;
}

}  // namespace biwa::rt::movie

namespace movie = biwa::rt::movie;

extern "C" {

// DecoderImpl(this, DecoderType, DecoderOutputFormat, DecoderMode, int priority)
void biwa_movie_decoder_create(BiwaCpu* c, uint64_t /*ret*/) {
    movie::Decoders& all = movie::All();
    bool tell = false;
    {
        const std::scoped_lock lock(all.mutex);
        all.by_address[c->x[0]] = {.type = static_cast<std::uint32_t>(c->x[1])};
        tell = !std::exchange(all.told, true);
    }
    if (tell) {
        biwa::platform::WriteError("biwa: movies are not decoded yet: each one ends at once\n");
    }
}

void biwa_movie_decoder_destroy(BiwaCpu* c, uint64_t /*ret*/) {
    movie::Decoders& all = movie::All();
    const std::scoped_lock lock(all.mutex);
    all.by_address.erase(c->x[0]);
}

void biwa_movie_decoder_register_client_events(BiwaCpu* c, uint64_t /*ret*/) {
    const std::uint64_t events = c->x[1];
    movie::WithDecoder(c, [&](movie::Decoder& decoder) {
        decoder.events = events;
        return movie::kOk;
    });
}

// Start: the end of the stream is the first output, and the game hears of it.
void biwa_movie_decoder_start(BiwaCpu* c, uint64_t /*ret*/) {
    std::uint64_t events = 0;
    movie::WithDecoder(c, [&](movie::Decoder& decoder) {
        decoder.end_pending = true;
        events = decoder.events;
        return movie::kOk;
    });
    const std::uint64_t status = c->x[0];
    const std::uint64_t event = events != 0 ? movie::LoadAddress(events + movie::kOutputEvent) : 0;
    const std::uint64_t signal = biwa::rt::FunctionSymbol("_ZN2nn2os11SignalEventEPNS0_9EventTypeE");
    if (status == movie::kOk && event != 0 && signal != 0) {
        const std::array<std::uint64_t, 1> arguments = {event};
        biwa::rt::CallGuest(*c, signal, arguments);
    }
    c->x[0] = status;
}

// Stop and Reset: nothing more comes out. A flush keeps the end: nothing else would come.
void biwa_movie_decoder_stop(BiwaCpu* c, uint64_t /*ret*/) {
    movie::WithDecoder(c, [](movie::Decoder& decoder) {
        decoder.end_pending = false;
        return movie::kOk;
    });
}

// Configure, GetOutputFormat, Flush, SendInputBufferForDecode, ReleaseOutputBufferIndex,
// GetLastError: nothing to do.
void biwa_movie_decoder_ok(BiwaCpu* c, uint64_t /*ret*/) {
    movie::WithDecoder(c, [](movie::Decoder&) { return movie::kOk; });
}

// GetInputBuffer, GetOutputBuffer (both), GetOutputBufferFormat: no buffer is ever given out but the
// end, which has no data.
void biwa_movie_decoder_no_buffer(BiwaCpu* c, uint64_t /*ret*/) {
    movie::WithDecoder(c, [](movie::Decoder&) { return movie::kBadParameter; });
}

// AcquireInputBufferIndex(int* index, int* remaining): never one.
void biwa_movie_decoder_acquire_input(BiwaCpu* c, uint64_t /*ret*/) {
    const std::uint64_t index = c->x[1];
    const std::uint64_t remaining = c->x[2];
    movie::WithDecoder(c, [&](movie::Decoder&) {
        if (index == 0 || remaining == 0) {
            return movie::kBadParameter;
        }
        movie::Store(index, std::int32_t{-1});
        movie::Store(remaining, std::int32_t{0});
        return movie::kTryAgain;
    });
}

// AcquireOutputBufferIndex(int* index, int64_t* time, uint32_t* flags, int* remaining): the end once
// started, else none.
void biwa_movie_decoder_acquire_output(BiwaCpu* c, uint64_t /*ret*/) {
    const std::uint64_t index = c->x[1];
    const std::uint64_t time = c->x[2];
    const std::uint64_t flags = c->x[3];
    const std::uint64_t remaining = c->x[4];
    movie::WithDecoder(c, [&](movie::Decoder& decoder) {
        if (index == 0 || time == 0 || flags == 0 || remaining == 0) {
            return movie::kBadParameter;
        }
        const bool end = std::exchange(decoder.end_pending, false);
        movie::Store(index, std::int32_t{end ? 0 : -1});
        movie::Store(time, std::int64_t{0});
        movie::Store(flags, end ? movie::kEndOfStream : 0U);
        movie::Store(remaining, std::int32_t{0});
        return end ? movie::kOk : movie::kTryAgain;
    });
}

// GetOutputBufferSize(int*, int*): no buffers.
void biwa_movie_decoder_output_buffer_size(BiwaCpu* c, uint64_t /*ret*/) {
    const std::uint64_t first = c->x[1];
    const std::uint64_t second = c->x[2];
    movie::WithDecoder(c, [&](movie::Decoder&) {
        for (const std::uint64_t at : {first, second}) {
            if (at != 0) {
                movie::Store(at, std::int32_t{0});
            }
        }
        return movie::kOk;
    });
}

}  // extern "C"
