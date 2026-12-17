# 08 — Audio, input, media and the platform layer

## Audio

### Audio renderer (`audren:u`)

The game's SDK (`nn::audio`) builds the whole mix description in memory and sends it with `RequestUpdate`; the renderer mixes and reports back. Biwa implements the renderer in two stages, the second on demand:

| Part | First | When a port's game needs it |
|---|---|---|
| Revision | Parses the update layout of the revision the game's SDK announces | Behaviour differences between revisions |
| Voices | Wave buffers in PCM16 and DSP-ADPCM; pitch (linear resampling), volume, priority | PCM8, PCM float, biquad filters, better resampling, drop on overload |
| Mixes | Final mix, sub-mixes, mix volumes | Splitters |
| Effects | Delay; the others passed through dry (the input reaches the output unchanged), logged once | Reverb, I3DL2 reverb, biquad, aux (the game processes the buffer itself), limiter, compressor, capture |
| Sinks | Device sink (to the host's audio device) | Circular-buffer sink |
| Output to the game | Voice status, played sample counts, consumed wave buffers | Performance metrics (zero until then) |

- Mixing runs on its own thread every 5 ms (240 samples at 48 kHz), the console's audio frame.
- So far: `audren:u` sizes the work buffer (a page: Biwa's renderer keeps its state in its own memory) and opens renderers on it (auto execution mode); an update is checked section by section against the layout of its revision (1–11 as yuzu's `audio_core` lays them out, and 15, whose voices are 0x188 bytes with float biquad coefficients, as a retail game's SDK sends them; 12–14 stop) and its answer must be the size the SDK expects. Memory pools are attached and detached as `PoolMapper` does (a request with no memory, or not in pages, is ignored; a pool in use by a voice is detached all the same). While started, the renderer renders a frame every `sample_count / sample_rate` (5 ms) on a host thread of its own and signals its event after each:
  - Voices that play go through their wave buffers by the frame's samples at their rate and pitch (loops, loop counts, flushes and stops as `DecodeFromWaveBuffers` and `VoiceInfo` do), so the played sample counts and consumed wave buffers move as on the console. The samples taken are decoded (PCM8, PCM16 and float, interleaved; DSP-ADPCM, mono, its predictor taken again from the buffer's context when it starts its loop again), each channel resampled linearly to the renderer's rate (a sample behind, the last two samples kept between frames), scaled by the voice's volume and mixed by its channel resource's volumes into its mix's buffers, both volumes ramping across the frame from the last frame's. A wave buffer or ADPCM coefficients outside the attached pools are silent.
  - Mixes: each sub-mix, those furthest from the final mix first, goes through its effects, then into the mix it names by its volume and the volume between each pair of buffers; then the final mix's effects and volume.
  - Effects, in their order: an enabled delay is rendered as yuzu's `audio_core` renders it (1, 2, 4 or 6 channels: a delay line per channel through a one-pole low-pass, the lines fed back across the channels by the channel spread, the input at the dry gain plus the line at the wet gain; its lines made again for a new delay, its gains taken again when the game updates its parameters); an enabled reverb leaves its input scaled by its dry gain in its output (the wet part is not rendered yet); other enabled effects leave it as it is, and disabled ones copy their input to their output. Each kind not rendered is said once on the error output, as are splitters and voices' biquad filters, which are ignored.
  - Device sinks take their inputs from the final mix's buffers: six down-mixed to stereo (front, plus 0.707 × center, 0.251 × LFE and 0.707 × rear, or the game's coefficients), one on both sides; their sum goes to the audio output as 16-bit stereo at 48 kHz.
  - Effects report used or removed by their usage; the frames elapsed are counted. There are no performance histories and no errors; circular-buffer sinks stop. `IAudioDevice` lists the outputs (the TV's active, stereo) and keeps their volumes.
- The audio clock (`biwa/rt/audio.h`) runs while there are audio sources (renderers and audio outs once started): every audio frame (5 ms, 240 samples at 48 kHz) each source renders its part into one stereo frame, and the sum goes to the audio output; a frame no source outputs (a renderer with no device sink in use, nothing started) is not written. A renderer at another rate (32 kHz) is resampled linearly to 48 kHz. A source's event is signalled once the frame is done, outside the clock's lock.
- The audio output takes every frame the clock writes: `--audio-dump <file.wav>` writes them to a WAV file, its header kept up to date as it grows, so a headless run can be listened to afterwards ([09](09-testing-and-debugging.md)). guest.services checks such a file sample by sample.
- Biwa's own code, with yuzu's `audio_core` (GPL-2.0-or-later) and Ryujinx's renderer (MIT) as references. Where an effect must match the console sample for sample (reverb, I3DL2), porting yuzu's code for it is allowed by [02](02-dependencies.md).

### Other audio services

- `audout:u`: plain PCM output streams (a game's movie player is the usual user). So far: one output, `DeviceOut`, 48 kHz, 16-bit samples in 2 channels (1 or 2 asked) or 6; an audio out plays its appended buffers in order on the audio clock while started (6 channels down-mixed, scaled by its volume; silence when nothing is queued), releases each once played (its tag reported by `GetReleasedAudioOutBuffers`, the buffer event signalled), counts the samples played, keeps what is queued across a stop, and releases everything on a flush. Other rates, channel counts or names, more than 32 queued buffers, or a buffer whose size is not whole samples stop.
- `hwopus`: hardware Opus decoder (single and multi-stream) on libopus. So far: the work buffers sized as the console sizes them (Ryujinx's formulas), decoders of one stream (1 or 2 channels) or several at 48, 24, 16, 12 or 8 kHz opened on them, and packets decoded one per call (the 8-byte big-endian header: size, final range) into interleaved 16-bit samples, with or without a reset first; the old, performance and reset variants of every command. SetContext keeps nothing. A packet that does not fit its buffer, or that libopus refuses, stops.

### Output

SDL 2's audio device (`biwa/window/audio.h`), which is WASAPI shared mode on Windows (WinMM if WASAPI cannot be used): the renderer's 48 kHz stereo 16-bit output is queued as each frame comes, and SDL converts it to what the device runs at. The renderer's 5 ms clock is the game's audio clock; the device's runs apart from it, so at most about 85 ms (4096 samples) waits in the queue and a frame that would make more wait is dropped, which keeps the delay before a sound is heard bounded. A run with `--headless` opens no device; one whose host has no device says so and runs without sound. SDL 2 rather than WASAPI directly: it is already the window's library (and its WASAPI driver handles device changes), and the 5.1 down-mix is the renderer's own.

## Input (`hid`)

- The game reads input from HID's shared memory, which the service writes. Its layout depends on the system version Biwa reports ([05](05-runtime-os.md)); Biwa writes the layout that version uses.
- Npads: Pro Controller (full key) for each connected controller, and handheld. Each npad's ring buffer gets new entries at the console's sampling rate, with sampling numbers and timestamps as the SDK expects (rate checked against the references before implementing).
- So far: the layout recent systems use (libnx's `HidSharedMemory`: touch screen at 0x400, keyboard at 0x3800, the npads at 0x9A00, 0x5000 each), every ring buffer of 17 entries, and an npad connected for each player the host has a controller for (player 1 until it says otherwise): a wired Pro Controller (full key style, its colours, device type full key), as the console is docked, on the player's own npad (No1 to No8) while the application supports full key and that npad (`SetSupportedNpadStyleSet`, `SetSupportedNpadIdType`); player 1 is the handheld console instead (handheld style, grey Joy-Cons, both attached) when the application supports handheld and not full key, and a Pro Controller on No1 whatever it says when it supports neither. An npad connects and disconnects with a sample at rest in its ring buffer (connected and wired, or no attributes) and signals its style-set event (`AcquireNpadStyleSetUpdateEventHandle`: one per npad, signaled when first acquired). A sample goes in numbered after the newest, written whole at the entry after the tail, and only then the tail and count published with release stores, so that a reader starting from the tail never sees part of one. Each entry's first word is a sequence word, odd while the entry is written and twice its sample's number once it is: a retail game's SDK (`nn::hid::detail::GetNpadStates`) retries while it is odd and when it changed around its copy, and checks that the states' own sampling numbers follow one another, so a sample number written there as it is (odd every other sample) keeps that reader retrying for ever. Samples come only when something pushes them: the window's keyboard and mouse, 120 times a second while the game runs with a window, and `biwatest` for the tests; each sample gets the buttons hid adds for a stick held towards a side (StickLLeft … StickRDown, past half its range).
- Sources: a key map (`window::InputConfig`) gives each of eight players what it reads, any of the keyboard, the mouse (one player at most) and a game controller, and which of the host's inputs work each of the console's controls: the Pro Controller's buttons, each stick's four directions, and a slow walk that keeps the left stick to 0.4 of its range while held. An input is a key (by its position: SDL's scancode), a mouse button, a game controller's button, or one of its sticks or triggers moved one way; each control is held as far as the furthest of its inputs (a button pressed past half way), each stick is made from its four directions and kept within its circle, and a game controller's stick or trigger counts past the player's deadzone (0.15 of its range by default). Keys work only for players who read the keyboard (several may, each with its own keys), mouse buttons only for the player who reads the mouse. The mouse's movement is not bound: the player who reads the mouse looks with it as the right stick (its speed, at the edge from the player's mouse speed, 800 pixels a second by default, while the window has the mouse: a click gives it, Escape or leaving the window gives it back). The window works out each player's controller 120 times a second and the runtime pushes them into hid; a player who has nothing to read has no controller.
  - The defaults: player 1 the keyboard and mouse (by key position: WASD the left stick, Z the slow walk, E A, Shift B, Space X, left click Y, F and C the sticks' clicks, Q L, R R, middle click ZL, right click ZR, Tab +, T −, 1, 2, 3 and X the D-pad's left, up, right and down) and the first game controller; players 2 to 8 the next ones.
  - Game controllers through SDL's game controller mappings (XInput, RawInput, Windows.Gaming.Input and HIDAPI's drivers, so Xbox, PlayStation and the console's own controllers), read as they are connected and disconnected, with their face buttons by position on every controller (SDL told not to name a Nintendo controller's by their labels): the bottom one B, the right A, the left Y, the top X, the shoulders L and R, the triggers ZL and ZR, Start +, Back −. A player's game controller is none, `auto` (the first connected that no player before it has, after the players that name one by SDL's GUID have theirs), or one by its GUID.
  - The files: `input.json`, `{"version": 1, "players": [{"player": 1, "pad": "auto", "keyboard": true, "mouse": true, "mouse_speed": 800, "deadzone": 0.15, "bindings": {"A": ["Key:E", "Pad:East"], …}}, …]}`, with inputs named `Key:<SDL's name for the key>`, `Mouse:Left` (Middle, Right, X1, X2), `Pad:South` (East, West, North, Back, Guide, Start, LeftStick, RightStick, LeftShoulder, RightShoulder, DpadUp …, Misc, Paddle1 … 4, Touchpad), `Pad:LeftStickUp` (and the other directions of both sticks), `Pad:LeftTrigger`, `Pad:RightTrigger`. The global file (`%APPDATA%\Biwa\input.json` on Windows, `$XDG_CONFIG_HOME/biwa/input.json` or `~/.config/biwa/input.json` elsewhere) goes on the defaults, and the game's (`<work>/input.json`) on that: a file's players replace only the fields they have, and each control they bind replaces that control's inputs (`[]` unbinds it); a player a file gives the mouse takes it from the others, and a file that gives it to two players is wrong. A file the runtime cannot read is named, and the defaults are used. The game's file is written with only the players that differ from the global one's.
  - GameCube controller adapters later.
- Vibration (`SendVibrationValues`) → XInput rumble, approximated. Six-axis reports at rest. Touch from the mouse in handheld mode, later.
- Applets: the controller support applet and software keyboard come when a game needs them.

## Movies

Games often play VP9 video. How a game decodes it decides where Biwa steps in, and a trace answers that for each game. The first choice is a takeover in the port, which is far less work than the hardware path:

| If the game uses | Biwa does |
|---|---|
| A movie library inside the game, or the SDK's movie player | The port takes over that library's entry points (by symbol, or module and offset) with a host implementation on libvpx; the core provides the libvpx glue |
| The hardware decoder (nvdec through `nvdrv`) with no usable takeover point | Implements the nvdec channel: rebuilds each VP9 frame from the SDK's parsed frame data and decodes it with libvpx (yuzu does the same with FFmpeg). Only when a port's game needs it |

The movies' audio format is found by the same trace.

## Platform layer (Win32)

| Piece | Choice |
|---|---|
| Window | SDL 2 (`src/window`): resizable, high-DPI, borderless full screen (F11 or Alt+Enter), its events handled on a thread of its own that opens it; frames letterboxed into it ([06](06-gpu-nvn-vulkan.md)) |
| Graphics surface | `VK_KHR_win32_surface`, through `SDL_Vulkan_CreateSurface` |
| Timers | High-resolution waitable timers |
| Input | SDL's keyboard and mouse (relative mouse mode while the window has the mouse) and its game controllers |
| Audio | SDL 2's audio device (WASAPI) |
| Crash handling | Vectored exception handler: guest data aborts and host crashes become reports ([09](09-testing-and-debugging.md)) |
| Config | `biwa.json` beside the executable: controllers, key mapping, window, audio device, language, user name |

The `null` platform (no window, no audio device, scripted input) runs the same runtime in tests.

## Open questions

- Movies: the hardware decoder or an in-game library, per game (trace first).
- Which effects the first ports' games use enough that passing them through dry is audible (from their traces).
- GameCube adapter support: through XInput-compatible adapters only, or the adapter's own USB protocol.
