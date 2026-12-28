# 01 — Build and toolchain

## Toolchain

| What | Choice |
|---|---|
| Compiler | Clang + lld from **llvm-mingw**, one pinned release (currently 20261117), target `x86_64-w64-mingw32` with UCRT |
| Build | CMake + Ninja |
| Languages | C++23 for Biwa itself; C17 with Clang extensions for generated code |
| CPU baseline | `-march=x86-64-v3` (AVX2, FMA, BMI2); the runtime checks the CPU at start-up and says so if it falls short |
| Debug info | CodeView: `-gcodeview` and `-Wl,--pdb=`, so Visual Studio, WinDbg, PIX, Superluminal and RenderDoc can read the symbols (lifted code: see below) |
| Runtime libraries | libc++ and libunwind linked statically into each executable (`biwa`, the test programs, a game executable) |

Why Clang on the MinGW target (measured 2026-11-24, both under Wine on the same benchmark):

- `[[clang::musttail]]` guarantees the tail branches between recompiled functions. MSVC has no equivalent, and GCC only has it from version 15.
- `thread_local` is native: a helper's access to the per-thread CPU context took 1.4 ns with Clang and 14–15 ns with MinGW GCC 13, whose TLS is emulated (`__emutls_get_address`).
- Clang has `__int128`, vector extensions, and inline assembly on x64, and it handles very large generated functions well.
- Plain recompiled-style arithmetic ran at the same speed with Clang and GCC (5.7 vs 5.8 ns per iteration), so the choice costs nothing there.
- The same pinned toolchain runs on Windows and on Linux, so a build in either place uses the same compiler.

MSYS2 can be the shell on Windows (git, cmake, ninja from pacman), but the compiler is always the pinned llvm-mingw release: MSYS2's own packages update continuously and cannot be pinned.

## Presets

| Preset | Host | Builds | Runs tests with |
|---|---|---|---|
| `win-debug`, `win-release` | Windows | Everything, Windows | Native |
| `cross-debug`, `cross-release` | Linux | Everything, Windows (llvm-mingw on Linux); local only, not in CI | Wine |
| `linux-debug` | Linux | Everything except the Win32 platform layer | Native |
| `linux-asan` | Linux | Same, AddressSanitizer + UBSan | Native |
| `linux-tsan` | Linux | Same, ThreadSanitizer | Native |
| `linux-release` | Linux | Same, release with debug info, libc++ linked statically | Native |
| `lint` | Linux | clang-format check, clang-tidy with warnings as errors; configures only, builds nothing | — |

- Linux builds use Clang with libc++ as well, so both hosts compile against the same C++ library (libstdc++ 13 with Clang 18 has no `std::expected`), and the same `-march=x86-64-v3` baseline (the 16-byte compare-and-swap of the exclusive pairs needs it).
- `linux-asan` runs tests with `ASAN_OPTIONS=alloc_dealloc_mismatch=0`: Ubuntu's split libc++ / libc++abi 18 allocate an exception's message with `operator new` in one library and release it with `free` in the other, which AddressSanitizer would report for every caught standard exception.
- The Linux builds exist for sanitizers and fast native tests. Code that is Windows-only (window, input, audio output, the Windows memory and thread primitives) sits behind the small `platform` and `host` interfaces, which have a Linux implementation only for tests.
- Formatting: `.clang-format` (Google style, IndentWidth 4, ColumnLimit 120) and `.clang-tidy` (bug-finding checks). Both tools pinned at one LLVM version.
- `lint` builds two targets: `biwa_format_check`, and `biwa_tidy`, which runs clang-tidy with LLVM's `run-clang-tidy` on every source of `src/` and `tests/` in the compile database configure writes, in parallel. Nothing is compiled: the headers Biwa generates are written at configure time, and dependencies are only downloaded. The a64 tests' `main` functions are left out of `bugprone-exception-escape` (`tests/a64/.clang-tidy`): the check follows calls as a tree, analysing a callee again on every path that reaches it, and from the lowered-forms generator's `main` through the header-only lowering that took longer than all the rest. `biwa_tidy_full`, outside the preset, runs the top `.clang-tidy` alone, without those relaxations, for when a change touches what they leave out; the README lists the local lint commands.

## Repository layout

```
CMakeLists.txt  CMakePresets.json
cmake/
  BiwaOptions.cmake           warnings, sanitizers, clang-tidy hook
  BiwaModule.cmake            biwa_add_module(): one static library per module, layer-checked
  BiwaFormat.cmake            biwa_format, biwa_format_check
  Dependencies.cmake          every third-party project, pinned by SHA-256
  toolchains/llvm-mingw.cmake Windows builds, native and cross
.github/workflows/ci.yml      CI
docs/design/                  this design
ports/test/                   the port of the homebrew test programs (game ports live in their own repositories)
src/
  core/        logging, errors, hashing, files, JSON, the host interface (memory, threads, futex-like waits)
  nx/          Switch formats: PFS0/HFS0, NCA, tickets, keys, RomFS, BKTR, NSO, NRO, NPDM, NACP, CNMT
  a64/         instruction decoder, semantics (shared), interpreter
  lift/        module analysis, function discovery, C emitter, coverage files
  rt/          runtime: CPU support, dispatch, address space, loader, kernel, IPC, services, NVN's API
  gpu/         the GPU's objects and command lists, Vulkan backend, textures (formats, swizzle, ASTC)
  shader/      glue between the GPU and the ported shader recompiler
  audio/       audio renderer, Opus decoding, output
  media/       movie decoding
  platform/    win32/ (window, XInput, Raw Input, WASAPI) and null/ (tests)
  tools/biwa/  the biwa command (extract, info, romfs, lift, build, shaders)
third_party/
  dynarmic/    a64.inc, the A64 decoder table, 0BSD, see UPSTREAM.md
  yuzu/        shader_recompiler + the common/ headers it needs, GPL-2.0-or-later, see UPSTREAM.md
tests/          unit tests, homebrew test programs (AArch64 assembly), GPU image tests
```

Each module keeps its public headers in `src/<module>/include/biwa/<module>/` (included as `"biwa/<module>/…"`) and its sources in `src/<module>/src/`. Every source file starts with an SPDX licence line.

## Module graph

Every module is a static library `biwa::<module>` made with `biwa_add_module(<name> LAYER <n> …)`. A module may depend only on modules of a **lower** layer; CMake refuses anything else at configure time, so the graph cannot grow cycles or shortcuts.

| Layer | Modules | May use |
|---|---|---|
| 0 | `core` | Third-party libraries only |
| 1 | `nx`, `a64`, `platform` | `core` |
| 2 | `lift`, `shader`, `window`, `audio`, `media` | Layers 0–1 (`lift`: `a64`, `nx`; `shader`: the ported recompiler; `window`: SDL 2) |
| 3 | `gpu` | Layers 0–2 (`shader`, `platform`) |
| 4 | `rt` | Layers 0–3 |
| 5 | `cli` (the `biwa` command) | Everything |

Generated C uses none of these modules directly: it includes only plain C headers of `a64`: `biwa/a64/a64_sem.h` (or `a64_fast.h`) with `BiwaCpu`, the memory accessors and the semantic cores, and `biwa/a64/lifted.h` with the `rt_*` functions lifted code calls, which `rt` provides.

## How a game is built

`biwa build [--cc <clang>] [--cxx <clang++>] [--ar <llvm-ar>] [--cflags <flags>] [--arch-flags <flags>] [--runtime <file>] [--ninja <ninja>] [--no-ninja] [--debug-lifted] <port> <work folder>` drives everything after extraction:

1. It reads the port's profile and checks it against the work folder before lifting anything: the title ID, each pinned module's build ID, and every place in the profile against its module ([10](10-game-bring-up.md)).
2. It applies the profile's patches, analyses every ExeFS module with the profile's extra entries and those of `<work>/coverage/<module>.tsv` (where earlier runs started the interpreter), ignored ranges and jump tables, lays the modules out in the code region and binds their imports as `rtld` will ([04](04-cpu-recompiler.md)).
3. It writes C for each module into `<work>/gen/<module>/`, one file per 64 KiB of guest code (named by its offset, `00120000.c`; about 16,000 instructions, a few MB of C), so the files compile in parallel and a re-lift that changes ten functions changes only their files. Each file declares only what its functions call. A file is rewritten only when its text changes, so Ninja recompiles nothing else; files of slices that no longer hold functions are removed. The function table across all modules is `<work>/gen/functions.c`, with the modules, the port's hooks and patches, and the modules' function symbols for reports.
4. It writes `<work>/build/build.ninja`: the lifted C with `-std=gnu17 -O2 -march=x86-64-v3 -fno-strict-aliasing -fexceptions` (a guest resume unwinds host frames through it, [04](04-cpu-recompiler.md)) (`-march=x86-64-v3` the runtime's CPU; `--arch-flags` puts another's in its place, for a test host of another architecture with a runtime built for it) and `-Werror` for C that is wrong rather than odd (implicit declarations, incompatible pointers, int-pointer conversions), but no blanket `-w`; the port's hooks (`<port>/hooks/*.c`, `*.cpp`) with `-Wall -Wextra`. Ninja compiles them with the pinned Clang (`--cc`; `--cflags` adds flags to both) and archives the objects into `lifted.a` (`--ar`), the part of the game executable that comes from the port and the game.
5. Everything links into one executable, `<work>/build/<title id>.exe` (no `.exe` on Linux), with `--cxx`: the game's `main` (`gen/main.c`, which hands the executable's tables and the game's name to the runtime's `biwa_run_game`), `lifted.a`, and the runtime library, whose link line (its libraries in order and the flags they were built with) the runtime's build writes in `lib/biwa-runtime.rsp` (`--runtime`; by default the one that came with this `biwa`). That file names the libraries beside it by name alone, so the folder can be anywhere; `biwa build` writes the line with their paths as `<work>/build/runtime.rsp`, Clang's response file. Calls between modules are direct C calls ([04](04-cpu-recompiler.md)). `biwa build` then runs Ninja itself (`--ninja`), with no shell in between, so paths with spaces reach it whole; `--no-ninja` only writes the files. A Windows executable also carries the game's icon, from the work folder's `control/` (a JPEG, `icon_AmericanEnglish.jpg` or the first there is), written as a resource file, `gen/icon.res`, in the sizes Windows shows; SDL takes it for the game's window.

The game is built for the system the compiler builds for, not the one `biwa` runs on: before lifting, `biwa build` has the compiler (`--cc`, with `--cflags`, which may hold a `--target`) preprocess an empty file, and `_WIN32` among the macros it defines means Windows (`.exe`, CodeView, a PDB), anything else Linux. A compiler that cannot be started leaves `biwa`'s own system. So a `biwa` on Linux builds a Windows executable with llvm-mingw's Clang (`--cc x86_64-w64-mingw32-clang --cxx x86_64-w64-mingw32-clang++ --ar x86_64-w64-mingw32-llvm-ar`) and the runtime of a Windows build of Biwa (`--runtime build/cross-release-notests/lib/biwa-runtime.rsp`). For another system than its own, `biwa build` refuses its own runtime, which is for its own system.

`biwa build` finds the C headers that lifted code and hooks include, and the runtime, from where `biwa` itself is: `../include` (or `--include <dir>`) and `../lib` of its folder. A build folder has that layout (`bin/`, `include/`, `lib/`), and so has what `cmake --install <build folder> --component biwa --prefix <dir>` installs (`cmake/BiwaPackage.cmake`), with the licences of what the binaries hold; nothing in it names the machine it was built on. The test `package` installs it and builds a test program's game with it.

Debug info for lifted code is off by default: the PDB still names every function (`f_<guest address>`), and the runtime's host-to-guest table gives guest backtraces. `--debug-lifted` adds line tables for the lifted chunks. The runtime and the hooks always have full debug info, so changing a hook relinks quickly and the PDB stays far below its size limit (lld's `/pdbpagesize:8192` raises the limit for very large games).

The `dev` pre-release has `biwa`, the runtime and its headers built, so a player needs only the pinned toolchain (the runtime's libraries must be linked by the compiler that built them) and Ninja to build the game executable from their own dump.

## CI

- Commits stay small, one step each.
- GitHub Actions (`.github/workflows/ci.yml`) on every push to `main` and every pull request:
  - `linux-debug`, `linux-asan`, `linux-tsan`, `linux-release` on Ubuntu 24.04;
  - `win-release` natively on a `windows-2025` runner (llvm-mingw and Ninja downloaded and checked by SHA-256);
  - `lint`.
- The cross presets (the Windows build made on Linux, tests under Wine) are for local checks only: CI builds and tests Windows natively.
- `linux-release-notests`, `win-release-notests` and `cross-release-notests` build `biwa` and the runtime without the tests (`BIWA_BUILD_TESTS=OFF`), for building games rather than checking Biwa; a cross build without tests needs no Wine.
- When every job passes on `main`, a last job replaces the **`dev` pre-release** with `biwa-dev-windows-x64.tar.zst` and `biwa-dev-linux-x64.tar.zst`: the installed `biwa` component of `win-release` and `linux-release` (above; not the test programs), with `biwa`'s PDB on Windows, and the commit. The Linux `biwa` links libc++ statically, so it needs only glibc.
- Each preset has a workflow, so CI and a local check run the same command: `cmake --workflow --preset <name>`.

## Open questions

- Whether x86-64-v3 as the baseline leaves out CPUs people still play on; if so, a second build at v2 (SSE4.2).
- Whether to ship the runtime library and `biwa` as a release from CI once a first port is playable.
- Whether incremental links of a large game stay fast enough while working on hooks; if not, development builds can put the lifted code in one DLL beside the executable (same objects, another link).
