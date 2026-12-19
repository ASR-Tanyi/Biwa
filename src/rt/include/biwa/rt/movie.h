// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>

#include "biwa/a64/lifted.h"

// The runtime's takeover of the SDK's movie decoder, movie::DecoderImpl (docs/notes/sdk-movie.md):
// until Biwa decodes movies, each decoder's first output is the end of its stream, so a game's
// player ends every movie at once. Each function takes over the DecoderImpl member function named
// in biwa/lift/link.cpp's table, its `this` in x0 and the status it returns in x0.

namespace biwa::rt::movie {

// Forgets every decoder, for tests.
void Forget();

}  // namespace biwa::rt::movie

extern "C" {
void biwa_movie_decoder_create(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_destroy(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_register_client_events(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_start(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_stop(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_ok(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_no_buffer(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_acquire_input(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_acquire_output(BiwaCpu* c, uint64_t ret);
void biwa_movie_decoder_output_buffer_size(BiwaCpu* c, uint64_t ret);
}
