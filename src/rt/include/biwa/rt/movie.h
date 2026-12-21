// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "biwa/a64/lifted.h"
#include "biwa/core/error.h"
#include "biwa/gpu/commands.h"
#include "biwa/rt/video.h"

// The runtime's takeover of the SDK's movie decoder, movie::DecoderImpl (docs/notes/sdk-movie.md): a
// VP9 decoder that gives its frames to the game's textures decodes with libvpx; every other
// decoder's first output is the end of its stream, so a game's player ends such a movie at once.
// Each function takes over the DecoderImpl member function named in biwa/lift/link.cpp's table,
// its `this` in x0 and the status it returns in x0.

namespace biwa::rt::movie {

// What the decoders reach outside themselves; tests give their own.
struct Host {
    // `size` bytes of guest memory the guest may read and write, kept for the run (the input
    // buffers); by default the installed kernel's (Kernel::MapRuntimeData).
    std::function<Result<std::uint64_t>(std::uint64_t size)> map_data;
    // Shows a frame in the game's texture `texture` (an NVNtexture*): the stride of its NV12 planes
    // there. By default the installed NVN's: a linear R8 texture's memory gets the NV12 planes, its
    // pitch apart, as the SDK's decoder copies them; any other texture its texels, converted to its
    // format and written on the GPU.
    std::function<Result<std::uint32_t>(std::uint64_t texture, const video::Frame& frame)> show;
};
void SetHost(Host host);

// The default host's `show`, with the installed NVN.
Result<std::uint32_t> ShowInGameTexture(std::uint64_t texture, const video::Frame& frame);

// A frame as the texels of a texture of `desc` (the default host's conversion): RGBA8 (either kind)
// from BT.709's limited range, which VP9 movies use; R8 as the NV12 bytes themselves, as many rows
// as the texture has. `rows` is set to the texels' rows; their length is the frame's width (RGBA8)
// or stride (R8). Errc::kUnsupported for other formats.
Result<std::vector<std::byte>> FrameTexels(const video::Frame& frame, const gpu::TextureDesc& desc,
                                           std::uint32_t& rows);

// Forgets every decoder, and a host set; for tests.
void Forget();

}  // namespace biwa::rt::movie

extern "C" {
void biwa_movie_decoder_create(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_destroy(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_register_client_events(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_start(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_stop(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_flush(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_ok(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_acquire_input(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_get_input_buffer(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_send_input(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_acquire_output(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_get_output_buffer(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_get_output_buffer_format(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_get_output_buffer_and_format(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_get_output_format(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_release_output(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_output_buffer_size(BiwaCpu* c, uint64_t ret);
}
