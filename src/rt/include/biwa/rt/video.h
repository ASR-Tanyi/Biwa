// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "biwa/core/error.h"

// Video decoding on the host, for the movie takeovers (docs/design/08-audio-input-media.md).

namespace biwa::rt::video {

// A decoded frame as NV12: `height` rows of luma, then (height + 1) / 2 rows of chroma, U and V
// interleaved, every row `stride` bytes (the width rounded up to even).
struct Frame {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride = 0;
    std::vector<std::byte> nv12{};
};

// libvpx's VP9 decoder, profile 0 (8-bit 4:2:0).
class Vp9Decoder {
   public:
    // With `threads` threads of its own (1: none) for the tiles and rows of a frame.
    static Result<std::unique_ptr<Vp9Decoder>> Create(unsigned threads);
    ~Vp9Decoder();
    Vp9Decoder(const Vp9Decoder&) = delete;
    Vp9Decoder& operator=(const Vp9Decoder&) = delete;
    Vp9Decoder(Vp9Decoder&&) = delete;
    Vp9Decoder& operator=(Vp9Decoder&&) = delete;

    // Decodes one compressed frame as a container holds it (a superframe too): the frame it shows,
    // if any, is then the last of `Next`'s. Errc::kCorrupt when libvpx cannot decode it,
    // Errc::kUnsupported for frames other than profile 0's.
    Status Decode(std::span<const std::byte> data);
    // The frames decoded and not yet taken, oldest first.
    std::optional<Frame> Next();
    // Forgets the frames not yet taken and starts again from the next key frame (a seek).
    Status Reset();

    struct Impl;

   private:
    explicit Vp9Decoder(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace biwa::rt::video
