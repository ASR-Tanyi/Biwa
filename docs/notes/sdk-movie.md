# The SDK's movie library

What Biwa knows of the NintendoSDK's movie library (`multimedia.nss`, a game's `subsdk`): the parts
its takeovers stand on, and the evidence for each. The library is NVIDIA's multimedia stack: the
`movie` C++ API on top of Android's stagefright (`ACodec`, `ALooper`, extractors for MP4, WebM and
HLS), decoding video on the console's decoder through `nvdrv` (`NvRm*`, `SfNvnUtil::AllocateGrallocBuf`).
Biwa never opens `nvdrv` (docs/notes/nvn-abi.md), so a decoder that starts aborts in `NvOsDrvOpen`:
the decoder is taken over instead (`src/rt/src/movie.cpp`).

## The API a game uses

- A game links the library's exports: `movie::Extractor(ContainerType)`, `movie::Decoder(DecoderType,
  DecoderOutputFormat, DecoderMode, int priority)`, `movie::Buffer`, `movie::MediaData`,
  `movie::SetAllocator`, `movie::Get/SetThreadPriority`. Their other members are virtual: `vtable for
  movie::Decoder` holds every public member function, relocated by symbol (`R_AARCH64_ABS64`).
- `movie::Decoder` is 16 bytes: its vtable, then a `movie::DecoderImpl*` its constructor allocates
  (360 bytes) and constructs. Each public member function calls the `DecoderImpl` function of the same
  name through the module's PLT, and returns a status of its own when the pointer is null.
- The extractor (container parsing) runs in software: only the decoders need the hardware.

## Decoder

| What | Value | Evidence |
|---|---|---|
| `movie::Status` ok | 0 | every `DecoderImpl` function's success path |
| bad parameter | `0x100B` | `AcquireOutputBufferIndex`, `AcquireInputBufferIndex` given a null pointer |
| no buffer now (try again) | `0x100E` | `AcquireOutputBufferIndex` with its list of ready buffers empty |
| `movie::DecoderEvents` | 4 `nn::os::EventType*`: input buffer available (+0), output buffer available (+8), format changed (+0x10), error (+0x18) | `DecoderImpl::Send…EventToClient` each signal one of them, `RegisterClientEvents` stores the pointer |
| end-of-stream flag of an output buffer | 4 | a retail game's player compares the flags `AcquireOutputBufferIndex` gives with 4 and marks that stream ended |
| `AcquireOutputBufferIndex(int* index, int64_t* time, uint32_t* flags, int* remaining)` | the next ready buffer, its time and flags, and how many more are ready | the function's body |
| `AcquireInputBufferIndex(int* index, int* remaining)` | likewise for input | the function's body |

More of what the takeover stands on:

| What | Value | Evidence |
|---|---|---|
| `movie::Buffer` | offset (+0, int32), size (+4, int32), owns its data (+0x10, byte), capacity (+0x18), data (+0x28) | its accessors: `Offset`, `Size`, `SetRange`, `Capacity`, `Base`, `SetDataAndCapacity` |
| `DecoderOutputFormat` | 1: PCM (audio), 2: RGBA, 4: NV12, in the decoder's own buffers; 3: into the client's textures | `GetOutputBufferSize`: channels x 4096, width x height x 4, the NV12 size; 3 has no size |
| Mode 2 with format 3 | `GetOutputBuffer(index, buffer)` copies the frame into the NVN texture whose `NVNtexture*` is the buffer's data (`CopyOutputBufferToClientTextureAndRelease`, an `SfNvnUtil::Blit` into it) | the function's body |
| An output's format in that mode | `width`, `height`, `crop-width`, `crop-height`, `nv12-y-stride` and `nv12-uv-stride` (the client texture's stride), `nv12-y-offset` 0, `nv12-uv-offset` (stride x height), set with `movie::MediaData::SetInt32` | `GetOutputBufferFormat` |
| Input buffers | `GetInputBuffer(index, buffer)` sets the buffer's range and data to the codec's buffer; the extractor's `Read` fills it up to its capacity and sets its range | the two functions' bodies |

A retail game's player waits on the four events of each
decoder with a multi-wait, clears an event, then asks the decoder: input buffers it fills from the
extractor on another thread; output buffers it queues to its renderers with their flags, and a
renderer that meets the end-of-stream flag ends that stream and releases the buffer. On an input
event it takes the buffer it asks for and as many more as the decoder says remain, then asks again
only on the next event. Its video renderer copies a frame only into a texture of its own (four) that
is neither shown nor waiting to be, and releases without copying a frame more than 40 ms late by the
system's clock.

## Biwa's takeover

Every `movie::DecoderImpl` member function a `movie::Decoder` calls is taken over (by symbol, in every
port: `src/lift/src/link.cpp`; `src/rt/src/movie.cpp`). Events are signalled by calling the game's own
`nn::os::SignalEvent`, and a `MediaData` is filled with the game's own `movie::MediaData::SetInt32`
(`rt::CallGuest`).

A VP9 decoder into the game's textures (type 3, output format 3, mode 2: a retail game's movies)
decodes with libvpx (`rt::video::Vp9Decoder`):

- Four input buffers of 4 MiB each, guest memory of the runtime's (`Kernel::MapRuntimeData`), kept
  for the next decoder when one goes. Started (or flushed), the decoder signals the input event; it
  gives out a free buffer while the frames the game has not released and the buffers it holds are
  fewer than four together, else none. Whenever a buffer sent or a frame released leaves room, it
  signals the input event, whether or not the game asked in vain before: a player that got every
  buffer it asked for waits for the event all the same, and the movie would stop there.
- Each buffer the game sends is decoded at once, on the game's thread (libvpx's own threads for the
  tiles and rows of a frame), without the lock the other functions take, so the game shows frames
  meanwhile; the frame it shows becomes an output at the buffer's time, and the output event is
  signalled. The end-of-stream flag queues the end after it. A frame libvpx cannot
  decode ends the stream (the player then ends the movie rather than waits).
- `GetOutputBuffer` puts the frame in the game's texture. The SDK reports NV12 keys for it (the
  chroma below the luma, the texture's stride apart), so in a linear R8 texture the NV12 planes go
  into its memory that way, past its own rows if need be, where it and any texture over the same
  memory read them. Any other texture gets the frame converted to its format (RGBA8 from BT.709's
  limited range; R8 as the NV12 rows) with a copy on the GPU in submission order
  (`nvn::WriteTexture`). The runtime says once which kind of texture the frames go into.
  `GetOutputBufferFormat` reports the frame's size and the NV12 keys for the last texture's stride
  (the frame's width before any).
- Flush, Stop and Reset drop what is in flight; decoding starts again at the next key frame.

Every other decoder ends at once: started, its one output buffer is the end of its stream (index 0,
time 0, flag 4), and it signals the game's output event; it never asks for input, and gives out no
buffer but the end. Stop and Reset drop an end not yet taken; a flush keeps it. A game's player so
sees such a stream end as if it had played.
