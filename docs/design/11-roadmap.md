# 11 — Roadmap

Every step below is one small commit with its own test, small enough to check quickly. Steps marked **(hardware)** need a Windows machine with a GPU and a game; everything else runs on Linux. Game milestones (G0–G9) are in [10](10-game-bring-up.md); they are reached with a first port, and its game decides which services, NVN functions and audio features come first.

## P0 — Skeleton

1. `CMakeLists.txt`, `CMakePresets.json`, `cmake/Dependencies.cmake`; a `biwa` command that prints its version; GoogleTest wired.
2. `.clang-format`, `.clang-tidy`, the `lint` preset.
3. `cross-*` presets with the pinned llvm-mingw; tests under Wine.
4. GitHub Actions: `linux-debug`, `linux-asan`, `linux-tsan`, `cross-release`, `lint`.
5. `src/core`: logging, errors, files, hashing (SHA-256 via Mbed TLS), JSON.
6. **(hardware)** `win-debug` builds on Windows; start-up checks for CPU features ([01](01-build-and-toolchain.md)) and Vulkan extensions ([06](06-gpu-nvn-vulkan.md)).

## P1 — Extract ([03](03-extract.md))

1. `Storage`: file, sub-range, memory; parallel copy.
2. PFS0 reader.
3. `prod.keys` / `title.keys` parser (values never printed).
4. NCA header (AES-XTS), section headers.
5. AES-CTR sections; ExeFS through HierarchicalSha256.
6. IVFC; RomFS reader; `biwa romfs ls/cat`.
7. Tickets and title keys.
8. BKTR: indirect storage and AES-CTR-Ex.
9. Compressed sections (LZ4).
10. NSO (decompression, MOD0), NPDM, CNMT, NACP.
11. Work folder writer and `manifest.json`.
12. `biwa info`, `biwa extract`, exit codes.
13. **(hardware)** G0 on a first game.

## P2 — A64 core ([04](04-cpu-recompiler.md))

1. Decoder table from `a64.inc`; the 2^32 encoding test against Capstone.
2. Unicorn test harness (random states, comparison).
3. Semantics, one group per step: integer arithmetic and logic (with CRC32) → loads and stores → branches and system → exclusives and barriers → FP scalar → AdvSIMD (several steps) → crypto.
4. Interpreter over the semantics.
5. Fixes from review: `LDXP` as two loads (the store's compare-and-swap catches a torn pair), `SVC` clears the exclusive monitor, `RBIT` / `REV` through builtins.

## P3 — Lifter ([04](04-cpu-recompiler.md))

1. Module loader for analysis (image, symbols, relocations, `.eh_frame`).
2. Entry discovery and recursive descent (address constants inside FDEs are not entries); `biwa lift --explain`.
3. Jump tables: Clang's patterns by backward slice; PLT stubs.
4. Lowering: operand decoding and reserved-field checks written once, as typed register reads and writes around value-level semantic cores; the interpreter moved onto it group by group, the Unicorn tests unchanged.
5. Differential tests of the lowering: the C that `CallWriter` writes for each lowered form, compiled and run against the interpreter on random states.
6. C emitter, phase 1: `restrict` state, the `ret` argument and the `RET` check, `X30` on every call, port overrides and hooks.
7. FP and SIMD fast path with the exact helpers out of line; `strict_fp`; differential tests both ways.
8. Port format: `port.json` read strictly and checked against the work folder; hooks.
9. `biwa build <port> <work>`: imports resolved between modules, C in files by guest address, `build.ninja` for the C and the hooks. (The link into one executable with the runtime comes with P4.2.)
10. Homebrew test program toolchain (`tests/guest/`), first program runs end to end.
11. Dispatch with per-thread cache; interpreter fallback; coverage file.
12. Non-local resume: guarded calls returning the resume address; C++ exceptions and `longjmp` test programs.
13. Same tests cross-built and run under Wine.
14. **(hardware)** G1 with a first port.

## P4 — Kernel ([05](05-runtime-os.md))

1. Address space window (reserved from the first TLS callback; a base offset for sanitizer builds) and region layout; `QueryMemory`, `GetInfo`.
2. Loader for runtime: map modules, check build IDs against the executable, register its function table, main thread, boot through `rtld`; `biwa build` links the game executable and runs Ninja.
3. Threads: create, start, exit, sleep, priorities, core masks; reserved host stacks; thread-local regions.
4. Handles and events; `WaitSynchronization`, cancel.
5. Mutexes and condition variables (guest-memory words).
6. Address arbiter.
7. Memory SVCs: heap, `MapMemory` move, permissions, attributes, physical memory.
8. Stops and crash reports with guest backtraces.
9. **(hardware)** G2.
10. Safepoints, `SetThreadActivity`, `GetThreadContext3`: when a port's game needs them.

## P5 — IPC and services ([05](05-runtime-os.md), [08](08-audio-input-media.md))

1. HIPC / CMIF / TIPC parser and builder; domains; the service framework, with the port's accepted commands.
2. `sm:`.
3. `fsp-srv`: RomFS; then save data; then DLC storages.
4. `set`, `set:sys`, `time:u`, `acc:u0`, `apm`, `psm`, `lm`.
5. `appletOE` and its interfaces.
6. `hid` shared memory; XInput and keyboard.
7. `vi` (with the minimal `IHOSBinderDriver`), `nvdrv` minimum, `aoc:u`, offline and accept-only services.
8. **(hardware)** G3.

## P6 — GPU and shaders ([06](06-gpu-nvn-vulkan.md), [07](07-shaders.md))

1. The NVN ABI note: object layouts, handles, the driver constant buffer, record-time copies ([06](06-gpu-nvn-vulkan.md)).
2. Win32 window, Vulkan instance and device (discrete GPU), swapchain; lavapipe on Linux.
3. NVN guest thunks and generated adapters; `nvnBootstrapLoader` takeover.
4. Device, queue, memory pools (imported for CPU-written pools, device-local for render targets, write tracking), buffers, sync.
5. Window and present → **(hardware)** G4.
6. Import yuzu's shader recompiler unchanged into `third_party/yuzu/`; make it build; `UPSTREAM.md`.
7. Environment, Profile, RuntimeInfo; shader records; synthetic shader tests.
8. Textures (swizzle, formats, pools, samplers), state, draws, pipeline cache.
9. **(hardware)** G5.

## P7 — Sound, movies, the rest

1. Audio renderer, first stage (PCM16 and ADPCM voices, final and sub-mixes, effects passed through, device sink), WASAPI → sound in G5.
2. `audout:u`; `hwopus`; effects the port's game needs.
3. **(hardware)** G6, G7.
4. Movies: the SDK's movie library taken over in the core (each movie ends at once first, then decoded), a third party's in the port with the core's libvpx glue (nvdec only if no takeover point exists); DLC → **(hardware)** G8.

## P8 — Performance

1. Profile on real hardware (Superluminal / PIX).
2. Lifter phase 2: registers in locals, flag liveness.
3. Asynchronous pipeline compilation; GPU thread if needed.
4. **(hardware)** G9.

## P9 — More ports

For each game: start its port (profile and notes), then implement in the core the services and NVN functions it stops on, and in the port what only it needs ([10](10-game-bring-up.md)).
