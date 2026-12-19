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

A retail game's player waits on the four events of each
decoder with a multi-wait, clears an event, then asks the decoder: input buffers it fills from the
extractor on another thread; output buffers it queues to its renderers with their flags, and a
renderer that meets the end-of-stream flag ends that stream and releases the buffer.

## Biwa's takeover

Every `movie::DecoderImpl` member function a `movie::Decoder` calls is taken over (by symbol, in every
port: `src/lift/src/link.cpp`). Until Biwa decodes movies, a decoder ends at once: started, its one
output buffer is the end of its stream (index 0, time 0, flag 4), and it signals the game's output
event by calling the game's own `nn::os::SignalEvent` (`rt::CallGuest`); it never asks for input, and
gives out no buffer but the end. Stop and Reset drop an end not yet taken; a flush keeps it. A game's
player so sees both of a movie's streams end as if the movie had played. Decoding comes next, behind
the same functions.
