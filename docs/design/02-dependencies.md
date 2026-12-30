# 02 — Dependencies

## Policy

- Biwa uses well-established projects only, and keeps their number small.
- Every dependency is pinned (release tag or commit plus SHA-256) in `cmake/Dependencies.cmake`, or in `third_party/<name>/UPSTREAM.md` for ported code. A project that publishes no release files (Vulkan-Headers, volk, Vulkan Memory Allocator, xxHash) is cloned with git at its release tag, and configure checks that the commit it gets is the pinned one.
- Licences must be compatible with Biwa's GPL-3.0.
- Reading a project to learn how something behaves is not use. Code is copied only from the projects listed under "Ported code".

## In shipped binaries

| Project | Used for | Licence |
|---|---|---|
| Mbed TLS 3.6 LTS | AES-XTS / CTR / ECB, SHA-256 for NCA decryption and hash checks | Apache-2.0 or GPL-2.0-or-later |
| LZ4 | NSO segments, compressed NCA sections | BSD-2-Clause |
| nlohmann/json | Work-folder manifests, port profiles, caches' indexes | MIT |
| Vulkan-Headers | Vulkan API (the Vulkan SDK's release tags) | Apache-2.0 / MIT |
| volk | Loading Vulkan entry points from the driver at run time, each device with its own table | MIT |
| xxHash 0.8.3 | XXH3, which hashes textures' storage to see whether it changed (`src/gpu`); header-only | BSD-2-Clause |
| Vulkan Memory Allocator 3.3.0 | The device's memory for images and buffers, in blocks they share (`src/gpu`); header-only | MIT |
| SPIRV-Headers | SPIR-V definitions (needed by sirit) | MIT-style (Khronos) |
| sirit | SPIR-V emitter used by yuzu's shader recompiler | BSD-3-Clause |
| fmt | Formatting inside the ported shader recompiler, and logging | MIT |
| Boost (Container, Intrusive) | Used by the ported shader recompiler; may be replaced with std / own containers during the port | BSL-1.0 |
| libopus 1.5.2 | `hwopus` (Opus decoding service); built static, the library only, without the 1.5 deep-learning extensions | BSD-3-Clause |
| libvpx 1.17.0 | VP9 movies, for games that decode VP9 through a path Biwa implements ([08](08-audio-input-media.md)); its VP9 decoder only, built from its source without its configure script or assembly (`third_party/libvpx/UPSTREAM.md`) | BSD-3-Clause |
| DejaVu Sans 2.37 | The runtime's stand-in for the console's shared fonts (`pl:u`), carried in the runtime's code. Its licence notice must go with any binary Biwa packages | Bitstream Vera Fonts licence (DejaVu changes public domain) |
| SDL 2 | The game's window, its Vulkan surface, the keyboard, mouse and game controllers read as the players' controllers, and the audio device (`src/window`); built static with video, events, joysticks and game controllers (XInput, RawInput, Windows.Gaming.Input and HIDAPI's drivers), the software renderer (the key-map editor's) and audio; on Linux, X11 for the window and PulseAudio or ALSA for sound, each loaded when the game starts, so a machine without them runs a game windowless and silent | Zlib |
| Dear ImGui 1.93.1 | The key-map editor's window (`src/window`), with its SDL 2 and SDL_Renderer 2 backends; built static without its Win32 functions | MIT |
| nanosvg (pinned commit) | The key-map editor's controller picture, parsed and rasterized (`src/window`); header-only | Zlib |
| stb_image (pinned commit) | Reads a game's icon, a JPEG, for the game executable's (`biwa build`); header-only, in the `biwa` command only | MIT or public domain |
| Capstone (AArch64 only) | Disassembly in the `biwa` command (`biwa lift --explain`) and in test failures. The runtime and game executables never link it: their reports give instruction words, which `biwa lift --explain` disassembles | BSD-3-Clause |

Windows itself provides the Vulkan loader (installed with the GPU driver); the window, the keyboard, mouse and game controllers, and audio (WASAPI) are reached through SDL 2.

## Ported code

| Source | What | Licence | Pin |
|---|---|---|---|
| yuzu (`yuzu-emu-mirror/yuzu-mainline`, the last mainline state) | `src/shader_recompiler/` (241 files, 2.3 MB) and the `src/common/` headers it includes (`common_types`, `bit_field`, `bit_cast`, `div_ceil`, `alignment`, `common_funcs`, `polyfill_ranges`, `assert`; `settings.h` is replaced by a small Biwa config) | GPL-2.0-or-later (240 files) and WTFPL (one generator script) | `7ffac53c9e67fa18d067114a8eb3e77c74bba68f`, 2024-03-03 |
| yuzu, same commit | `src/video_core/textures/decoders.cpp` (block-linear swizzle) and `src/video_core/host_shaders/astc_decoder.comp` (ASTC on the GPU) | GPL-2.0-or-later | same |
| dynarmic (`yuzu-mirror/dynarmic`) | The A64 instruction pattern table (`a64.inc`, 1,029 lines) as the starting point for Biwa's decoder | 0BSD | `9d4582339990d4eae53f1dc7160686920fc2075c` |

Ported files keep their copyright and SPDX lines. `third_party/yuzu/UPSTREAM.md` lists the source commit, every file taken, and every change Biwa makes. yuzu's code is used under GPL-2.0-or-later, which combines with Biwa's GPL-3.0.

## Tests and development only (never in shipped binaries)

| Project | Used for | Licence |
|---|---|---|
| GoogleTest | Unit tests | BSD-3-Clause |
| Unicorn | Reference CPU for lifter and interpreter tests | GPL-2.0 |
| SPIRV-Tools | `spirv-val` on Biwa's own shaders, and on every SPIR-V the recompiler emits in tests | Apache-2.0 |
| glslang | Development tool: compiles Biwa's own GLSL (test shaders; later blits) and yuzu's ASTC decoder to the SPIR-V kept in the repository (`biwa_shaders`) | BSD-3-Clause and others (Khronos) |
| Wine | Running the cross-built Windows tests on Linux | LGPL-2.1-or-later |
| Mesa lavapipe | Headless Vulkan for GPU image tests | MIT |
| RenderDoc | GPU captures on Windows | MIT |

Unicorn's GPL-2.0 does not reach Biwa's binaries because it is linked only into test programs, which are not distributed: `BIWA_UNICORN` is on only in the `linux-debug` preset, whose binaries are not packaged (the `dev` release comes from `linux-release` and `win-release`), and in `lint`, which builds nothing and only reads the Unicorn harness's compile commands. Unicorn 2.1.4 is taken from its PyPI source package, which carries the C sources under `src/`, pinned by SHA-256; only its AArch64 part is built, with the Cortex-A57 CPU model.

## References (read, not used)

- switchbrew wiki: formats, SVCs, IPC, services.
- Atmosphère: Horizon kernel behaviour (memory states, synchronisation, scheduler).
- libnx: service command IDs and structures.
- hactool: NCA and BKTR details.
- yuzu and Ryujinx: service behaviour, HID shared memory, audio renderer, NVN and Maxwell behaviour.
- Arm Architecture Reference Manual for A-profile: instruction semantics.
- envytools: Maxwell instruction encodings.
