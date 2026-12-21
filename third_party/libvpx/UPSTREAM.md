# libvpx

libvpx 1.17.0 (`webmproject/libvpx`, tag `v1.17.0`, commit `6df3ec34557879fff673706f4a1d9fbd0f3a6f0e`),
BSD-3-Clause: its VP9 decoder, for movies (docs/design/08-audio-input-media.md). The source is
fetched at that commit (`cmake/Dependencies.cmake`); of it, only `LICENSE` and `PATENTS` are copied
here, for the files below that libvpx generates.

libvpx builds with its own configure script and makefiles, which Biwa does not run. `config/` holds
what they generate for Biwa's options (`generate.sh`, run on Linux with the pinned source; regenerate
it when the pin changes):

- `vpx_config.h`, `vpx_dsp_rtcd.h`, `vp9_rtcd.h`, `vpx_scale_rtcd.h`, `sources.cmake` for each
  processor: `x86_64` (x86_64-linux-gcc with run-time CPU detection) and `generic` (generic-gnu,
  the C versions only);
- `vpx_version.h`.

The options: the VP9 decoder only (no VP8, no encoder, no high bit depth, no post-processing, no
WebM reading: a game's demuxer hands Biwa the frames), with threads, and without assembly: libvpx's
x86 assembly needs NASM, which Biwa's builds do not have; the SSE2, SSSE3 and AVX2 versions of the
functions written with intrinsics remain, and the rest are C. Measured on one VP9 stream (1080p,
60 frames a second, a high bit rate), this decodes at about half the speed of libvpx's build with
assembly: 53 against 104 frames a second on one thread of a 2.3 GHz server processor.

The only changes to what libvpx generates:

- `vpx_config.h`: `HAVE_PTHREAD_H` is 0 on Windows, where libvpx then uses its Win32 threads.
  Their header (`vpx_util/vpx_pthread.h`) uses `EBUSY` without including `errno.h`, so Windows
  builds include it first (`CMakeLists.txt`).
- `sources.cmake`: `vpx_ports/emms_mmx.c` (the MMX state reset in C) where libvpx would assemble
  `emms_mmx.asm` on x86-64; `vpx_config.c` is Biwa's own (`vpx_config.c` here).
