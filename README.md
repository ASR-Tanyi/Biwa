# Biwa

Biwa turns Nintendo Switch games into native **Windows x64** programs. It recompiles a game's AArch64 code ahead of time to C, compiles that C to x64, and runs it on Biwa's own implementation of the Switch's operating system, with graphics on Vulkan.

Biwa is a framework in the manner of N64Recomp and XenonRecomp: the tools and the runtime are general, and each game is a port (a profile plus hook code) that builds into one executable for that game.

Status: early. `biwa extract`, `info` and `romfs` work; the A64 decoder, instruction semantics and interpreter are done and checked against Unicorn; `biwa build` lifts a work folder's modules with a port's profile into C, with the Ninja file that compiles it. The runtime that links and runs it is next.

## Download

The [`dev` pre-release](https://github.com/ASR-Tanyi/Biwa/releases/tag/dev) always holds the latest build of `main` that passed CI: `biwa-dev-windows-x64.tar.zst` and `biwa-dev-linux-x64.tar.zst`, each with `biwa` (in `bin/`), the headers and the runtime it builds games with, and the commit they were built from. Unpack it anywhere with a `tar` that reads zstd (`tar --zstd -xf <file>`).

`biwa build` also needs the compiler the runtime was built with, and [Ninja](https://github.com/ninja-build/ninja/releases): on Windows [llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases/tag/20261117) 20261117 (`ucrt-x86_64`), on Linux Clang 18 with libc++, each on `PATH` (or named with `--cc`, `--cxx`, `--ar` and `--ninja`):

```
bin/biwa extract -k <prod.keys> -o <work> <nsp or xci>...
bin/biwa build <port> <work>
```

## Playing

A game is one executable, run with its work folder: `<work>/build/<title ID> <work>`. F1 opens the key-map editor (the keyboard, the mouse and up to eight game controllers), F11 switches to full screen.

### Settings

What you would set on the console is in `settings.json`: for all games in `%APPDATA%\Biwa` (Linux: `~/.config/biwa`), and for one game in its work folder, which goes first.

```json
{"version": 1, "language": "auto", "mode": "docked", "fonts": "D:/fonts"}
```

| Setting | Values | Option of the game |
|---|---|---|
| `language` | `auto`: your system's, if the game has it, else the nearest it has. Or `ja`, `en-US`, `en-GB`, `fr`, `fr-CA`, `es`, `es-419`, `de`, `it`, `nl`, `pt`, `pt-BR`, `ru`, `ko`, `zh-Hans`, `zh-Hant` | `--language <code>` |
| `mode` | `docked`, or `handheld`, for which games draw at a lower resolution | `--docked`, `--handheld` |
| `fonts` | A folder with your own fonts (below) | `--fonts <folder>` |

The time and the time zone are your system's.

### Fonts

Games write some text in the console's own fonts, which Biwa does not have. The font in their place has no Chinese, Japanese or Korean characters: such text shows as empty squares until you give a font for it. Put it, with one of these names and `.ttf`, `.otf` or `.bfttf`, in the folder `fonts` beside the `settings.json` for all games, or in the folder set there:

`FontStandard` (Latin, Japanese), `FontChineseSimplified`, `FontExtendedChineseSimplified`, `FontChineseTraditional`, `FontKorean`, `FontNintendoExtended` (the buttons' pictures)

A font is one file, not a collection (`.ttc`), and all of them together take at most 17.8 MB, as on the console.

## Building

| Host | Needs | Command |
|---|---|---|
| Windows | [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) 20261117 (UCRT) on `PATH` or in `BIWA_LLVM_MINGW`, CMake ≥ 3.28, Ninja | `cmake --workflow --preset win-debug` |
| Linux | Clang ≥ 18 with libc++, CMake ≥ 3.28, Ninja; X11, PulseAudio and ALSA headers for a game's window and sound (Ubuntu: `libx11-dev libxext-dev libpulse-dev libasound2-dev`) | `cmake --workflow --preset linux-debug` |
| Linux → Windows | llvm-mingw in `BIWA_LLVM_MINGW`, Wine | `cmake --workflow --preset cross-debug` |

Each workflow configures, builds and runs the tests. Other presets: `win-release`, `cross-release`, `linux-asan`, `linux-tsan`, `lint`.

To build without running the tests, `cmake --build --preset <name>` after `cmake --preset <name>`. To build only `biwa` and the runtime, without the tests at all, use `linux-release-notests`, `win-release-notests` or `cross-release-notests` (`cmake --workflow --preset <name>`; the cross one needs no Wine), or configure any preset with `-DBIWA_BUILD_TESTS=OFF`.

`biwa build` builds a game for the system its compiler builds for, so a `biwa` on Linux can build a Windows executable with llvm-mingw and a Windows build of the runtime:

```
cmake --workflow --preset linux-release-notests   # biwa for Linux
cmake --workflow --preset cross-release-notests   # the runtime for Windows
M=$BIWA_LLVM_MINGW/bin/x86_64-w64-mingw32
build/linux-release-notests/bin/biwa build --cc $M-clang --cxx $M-clang++ --ar $M-llvm-ar \
    --runtime build/cross-release-notests/lib/biwa-runtime.rsp <port> <work>
```

Linting (Linux) needs clang-format and clang-tidy 23.1.4, e.g. `pip install clang-format==23.1.4 clang-tidy==23.1.4`, which also brings `run-clang-tidy.py`:

| What | Command |
|---|---|
| What CI runs: the format check and clang-tidy, nothing built | `cmake --workflow --preset lint` |
| Format the sources | `cmake --build build/lint --target biwa_format` |
| clang-tidy with every check everywhere, mains of the a64 tests included (some minutes more) | `cmake --build build/lint --target biwa_tidy_full` |
| clang-tidy on one file | `clang-tidy -p build/lint <file>` (add `--config-file=.clang-tidy` for every check) |

## What it is made of

| Part | What it does | Design |
|---|---|---|
| `biwa extract` | NSP or XCI + update + DLC + your keys → a work folder (ExeFS modules, RomFS image, metadata) | [extract](docs/design/03-extract.md) |
| `biwa lift` / `biwa build` | A port + the game's AArch64 modules → C → one x64 executable | [cpu](docs/design/04-cpu-recompiler.md) |
| Runtime library | Loader, kernel (SVCs), threads, memory, IPC services; linked into each game executable | [os](docs/design/05-runtime-os.md) |
| Ports | A profile and hook code per game; they live in their own repositories | [ports](docs/design/10-game-bring-up.md) |
| GPU | NVN API on Vulkan | [gpu](docs/design/06-gpu-nvn-vulkan.md) |
| `biwa shaders` | Maxwell shaders → SPIR-V (yuzu's shader recompiler, ported), pipeline caches | [shaders](docs/design/07-shaders.md) |
| Audio, input, movies, window | audren / hwopus, hid, VP9, Win32 | [media](docs/design/08-audio-input-media.md) |

Start with the [overview](docs/design/00-overview.md). The full list is in [docs/design](docs/design/README.md).

## No game data here

This repository contains no game code, assets, keys or firmware, and it never will. Generated C, shaders and caches made from a game stay on the machine of the person who owns that game. Biwa builds a program from your own dump, on your own PC.

## License

GPL-3.0 (see [LICENSE](LICENSE)). Code ported from yuzu keeps its GPL-2.0-or-later notices. Third-party code is listed in [dependencies](docs/design/02-dependencies.md).
