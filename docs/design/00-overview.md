# 00 — Overview

## Goal

Run Switch games as native Windows x64 programs, built on the player's PC from the player's own dump:

- The game's AArch64 code is recompiled ahead of time: AArch64 → C → x64 with Clang.
- Biwa implements the Switch's operating system (Horizon) itself: the kernel's SVCs, the IPC services, and the NVN graphics API on Vulkan.
- Biwa is a framework, not an emulator: general tools and a runtime library, and for each game a **port** (a profile plus hand-written hook code), the way N64Recomp and XenonRecomp work. The runtime grows with what ports need; it does not try to cover every game in advance.

## Non-goals

- Platforms other than Windows x64. Linux x64 builds run the tests, and run games as far as SDL gives them a window and sound there (X11; PulseAudio or ALSA), as a convenience: problems only Linux has are not worked on.
- Switch 2 games (NVN2), online play, local wireless play.
- Games that generate code at run time (JIT).
- Running a game without a port, or covering services, NVN functions and audio features before a port's game needs them.
- Accuracy for its own sake: Biwa implements what games observe, and checks it against real behaviour.
- Shipping anything derived from a game.

## The pipeline

```mermaid
flowchart LR
  D[NSP or XCI base + update + DLC<br/>prod.keys] --> X[biwa extract]
  X --> W[(work folder)]
  P[port<br/>profile + hooks] --> A
  W --> A[biwa lift<br/>find functions,<br/>emit C]
  A --> B[biwa build<br/>clang → one executable]
  B --> R[game executable<br/>runtime + port + lifted code]
  W --> R
  R -- shader records --> S[biwa shaders<br/>Maxwell → SPIR-V]
  S --> R
  R -- code it had to interpret,<br/>NROs seen for the first time --> A
```

1. **Extract** ([03](03-extract.md)) decrypts and unpacks the game into a work folder: the ExeFS modules (`rtld`, `main`, `sdk`, `subsdk*`), one RomFS image with the update applied, DLC RomFS images, and metadata.
2. **Lift** ([04](04-cpu-recompiler.md)) finds every function it can in each module, guided by the port's profile, and writes C: one C function per guest function.
3. **Build** ([01](01-build-and-toolchain.md)) compiles the C, the port's hooks and the runtime library with the same Clang into one executable for the game.
4. **Run** ([05](05-runtime-os.md)): the game executable maps the modules at fixed guest addresses and starts the game's first thread.
5. Code that lifting missed runs on the **interpreter**. Its addresses go into a coverage file, and the next lift picks them up. NROs the port does not list, loaded through `nn::ro`, are saved the same way and lifted on the next build.
6. **Shaders** ([07](07-shaders.md)): each shader the game uses is translated to SPIR-V when first seen. Its environment (code and the state it read) is recorded, so later runs can rebuild and pre-compile every pipeline before play.

## The process at run time

```mermaid
flowchart TB
  subgraph guest [Guest code, recompiled]
    M[main / sdk / subsdk / NROs]
    H[port hooks and takeovers]
  end
  subgraph rt [runtime library]
    CPU[CPU support<br/>dispatch, interpreter,<br/>exclusives, FP]
    K[Kernel<br/>SVCs, threads, sync,<br/>memory, handles]
    IPC[IPC<br/>HIPC / CMIF / TIPC]
    SV[Services<br/>fs, hid, applet, time,<br/>audren, vi, ...]
    NVN[NVN API]
    VK[Vulkan backend<br/>+ shader recompiler]
    PL[Platform: Win32<br/>window, XInput, WASAPI]
  end
  M -- calls --> H
  M -- svc --> K
  M -- indirect branches --> CPU
  K --> IPC --> SV
  M -- nvnBootstrapLoader --> NVN --> VK
  SV --> PL
  VK --> PL
```

## Main decisions

| Decision | Choice | Where |
|---|---|---|
| Target | Windows x64; Linux x64 builds for tests, which also play games as SDL allows | [01](01-build-and-toolchain.md) |
| Toolchain | CMake + Ninja, Clang (llvm-mingw, MinGW target with UCRT), PDB debug info | [01](01-build-and-toolchain.md) |
| Games | One port per game (profile + hooks) on a general core; one executable per game | [10](10-game-bring-up.md) |
| CPU | Static recompilation AArch64 → C; interpreter fallback; identity-mapped guest memory | [04](04-cpu-recompiler.md) |
| OS level | Kernel at the SVC level, services at the IPC level, both implemented as ports need them; NVN replaced at its API; takeovers where a port gains from them | [05](05-runtime-os.md) |
| Graphics | Vulkan 1.3; NVN objects translated to Vulkan | [06](06-gpu-nvn-vulkan.md) |
| Shaders | yuzu's shader recompiler (Maxwell → SPIR-V), ported in | [07](07-shaders.md) |
| Extraction | Biwa's own code (written fresh) | [03](03-extract.md) |
| Third-party code | Well-established projects only, pinned, GPL-3.0-compatible | [02](02-dependencies.md) |

## Principles

- **Small steps.** Each change is small, builds, and has a test or a run that shows it works. The [roadmap](11-roadmap.md) is written as such steps.
- **Fail fast and loudly.** An unimplemented SVC, service command or NVN function stops the game with one line naming it, its caller and a guest backtrace. Silent success-stubs hide bugs for weeks.
- **One source of truth for instruction semantics.** The lifter's generated C and the interpreter call the same semantic functions, so they cannot disagree.
- **General core, per-game ports.** The core holds what any game could use: the console's behaviour, the tools, the runtime. Anything specific to one game (missed functions, jump tables, takeovers, hooks, fps patches, shader sources) lives in that game's port, never in the core.
- **On demand.** A service command, NVN function or audio feature is implemented when a port's game reaches it, behaving as the console does, so the next game can use it too.
- **Measured optimisation.** Correct first, then profile real games on real hardware, then optimise what the profile shows.

## Data policy

- The repository and releases contain no game code, assets, keys, firmware, generated C, shaders or caches.
- Tests use synthetic inputs: formats built by the tests themselves, and small AArch64 test programs assembled from source in this repository ([09](09-testing-and-debugging.md)).
- Runs on real games happen on the owner's machine. Logs shared in issues must not contain game data beyond addresses and names.

## Glossary

| Term | Meaning |
|---|---|
| Module | An executable image: NSO (`rtld`, `main`, `sdk`, `subsdk*`) or NRO (loaded at run time through `nn::ro`) |
| Guest | The game's code and data, as on the Switch |
| Host | Biwa and Windows |
| Lift | Translating guest machine code to C |
| Port | Everything one game needs beyond the core: its profile and its hook code. Contains no game code |
| Game executable | The runtime, a port's hooks and the lifted code of the game's modules, built on the player's PC |
| SVC | A Horizon kernel call (`svc #n`) |
| HIPC / CMIF / TIPC | Horizon's IPC message format, its command layer, and the simpler command layer `sm` uses on newer firmware |
| NVN | The Switch's native graphics API |
| Takeover | A guest function replaced by host code: `nvnBootstrapLoader` in the core, others in ports |
| Hook | Host code a port runs at a guest address inside a function, before the instruction there |
| Shader record | A shader's code plus everything the translator read while translating it, enough to translate it again offline |
| Work folder | Per-game folder holding the extracted game and everything Biwa builds from it |
