# 09 — Testing and debugging

## Where things run

| Where | What |
|---|---|
| Linux x64, native | Every unit and integration test, with AddressSanitizer + UBSan and ThreadSanitizer |
| Linux x64, Windows build under Wine | The same tests cross-built, plus the Win32-specific code that Wine can run |
| Linux x64, Mesa lavapipe | GPU image tests and shader tests (no physical GPU) |
| Windows with a GPU | Real games, real GPU, performance, controllers, audio |

Tests never read game files. Real games run only on their owner's machine.

## Test layers

### Formats ([03](03-extract.md))

Builders in the tests create PFS0, NCA, tickets, IVFC trees, BKTR patches, compressed sections, NSO and NPDM from made-up keys and data. Round trips, damage (bit flips → exit code 3), missing keys (exit code 4).

### CPU ([04](04-cpu-recompiler.md))

- **Decoder:** all 2^32 encodings against Capstone; an explicit list of what Biwa does not support.
- **Instruction semantics:** for each instruction form, random register, flag, FP-control and memory states run on Unicorn and on Biwa's semantics; every result must match: registers, flags, memory, FPSR. Unicorn runs at EL0 with the settings Horizon gives applications (`CTR_EL0` and `DC ZVA` allowed, counters readable at 19.2 MHz), so privileged instructions fault in both. Loads, stores and branches use a block of random memory that Unicorn maps at the block's host address, with the base register and pc pointing into it; the whole block must match afterwards. Exclusives also run as load-exclusive / store-exclusive sequences (with `CLREX` or another address in between, or neither), and four threads incrementing one counter through the interpreter check that store-exclusives are atomic. FP states carry edge values (NaNs with payloads, infinities, denormals, the ends of the normal range), and a table of hand-picked FP operands (tininess on either side of the smallest normal, invalid operations, signed zeros) runs under eight FPCR settings. Edge cases (NaNs, denormals, overflow, shifts by register width, unaligned pairs) are listed by hand on top of the random ones.
- **Interpreter runs:** whole programs (copies, recursive calls, a sort, FP and vector loops, an atomic counter, a switch through a table with `BLR`) run from guest memory through the interpreter's loop and on Unicorn, from random states and memory, until pc reaches their end; so do random straight-line sequences of forms that leave state for the next one (flags, `FPCR` changed in the middle, `FPSR`'s cumulative flags and `QC`, read and written in between). Registers and the memory block must match at the end.
- **Lifted C vs interpreter:** `a64_lowered_gen` writes every lowered form as the C lifted code uses (`CallWriter`): random encodings, plus variants with registers aliased (`Rt == Rn`, `Rt == Rt2`, `Ws == Xt`, `Rd == Rn`, `Rm == Rn`), one function each with the emitter's operations as macros. The file is built with the flags of lifted code (`-O2 -march=x86-64-v3 -fno-strict-aliasing -fexceptions`) at a fixed guest address (literal loads and pc-relative values are constants in it), and each function runs from random states and memory against the interpreter's `Step`: registers, flags, FP control registers, the exclusive monitor, memory and the outcome (completed, SVC, breakpoint, alignment fault) must match. Linux only (the fixed mapping); the counter is left out (two reads of a clock never agree). It also writes random sequences of the forms that touch only registers, one function each as a block is written: FP and saturating forms half the time, `MSR FPCR`, `MRS FPSR` and `MSR FPSR` among them, registers drawn from the first eight so the instructions feed each other; each runs against `Step` instruction by instruction. These catch what one instruction cannot, such as an `FPCR` write that does not move the host's rounding mode for the FP code after it. Both are written again with the FP fast path for the cases it changes (sequences without `MRS FPSR`) and compared on everything but `FPSR`, whose flags are best effort there; `fast_test.cpp` adds the operands random states rarely reach (a result tiny before rounding that rounds to the smallest normal, ARM's NaNs, an `FPCR` write moving DAZ and FTZ). Every build type runs the suite: optimisation-only bugs (a host FP operation speculated outside `FENV_ACCESS`) show in release and ASan builds, not in debug.
- **The emitter end to end:** a small hand-written module (`tests/lift/emit_program.cpp`) whose functions call, tail-call, return and branch in every way the emitter writes (`BL`, a jump table hit and missed, `RET` to the caller and elsewhere, a takeover called and tail-called, a hook, imports resolved, unresolved and bound to something their slot does not hold, `BLR`, code past a `BL` at its FDE's end, `BRK`, an undefined word, `MSR FPCR` in the middle of a block) is emitted strict and with the fast path, built with the flags of lifted code, and run at its fixed address with a small runtime (dispatch through the function table, the interpreter where the table has no function); the CPU state, traps and the calls of the hook and takeover must match the interpreter's alone.
  - Still to come with the forms they need: the FP and SIMD data-processing forms under both FP models (the fast path, value-exact, and `strict_fp`, value- and `FPSR`-exact), with directed cases for what the fast path gets wrong on the host (`Vd` aliasing a source when the slow path runs, `FMAXNM` / `FMINNM` with a signalling NaN or zeros, `FPCR.FZ` with denormal inputs and results at the smallest normal, narrowing `FCVT`); and straight-line and branching sequences compiled as one block, for state carried between instructions (`MSR FPCR` in the middle of FP code, flags, the monitor).

### Homebrew test programs

Small AArch64 programs in `tests/guest/`, compiled and linked with the same LLVM (`--target=aarch64-none-elf`, LLD, `tests/guest/link.ld`), with a start file that gives them a module's header (`crt0.S`: the branch to the entry and MOD0). `guest_pack` turns the ELF file into a work folder (the program as `exefs/main`, an NSO with the ELF's build ID) and the test port `ports/test` with that build ID. They then go through the real pipeline: `biwa build` lifts them, Ninja builds `lifted.a`, and `guest_<name>` links it with the runtime. They run on x86-64 Linux and on Windows, natively and cross-built under Wine, where the runtime's resumes unwind lifted C frames with Windows' SEH instead of DWARF. The runner maps the program at the code region's start (at an offset in AddressSanitizer builds), applies its relative relocations as `rtld` would, and runs it from its entry twice, through dispatch with the lifted code and on the interpreter alone: registers and memory must end alike, the lifted run must start the interpreter only as often as the test says, and the exit code is `main`'s. A program with code the analysis cannot find (`hidden`) runs once more after a build that read the first run's coverage file, and then must not start the interpreter at all. `longjmp` jumps across three lifted frames without resume sites to the function that called `setjmp`, a thousand times, then a hundred thousand times within one frame, where a host stack that grew with each resume would overflow. `exceptions` is C++ with its own small runtime for exceptions (`unwind.c`, `cxa.c`: the Itanium ABI's two phases over `.eh_frame`, and a personality that reads Clang's LSDAs), written for the tests as a game's SDK brings its own: an exception thrown across three frames without landing pads to a catch by type, one through a destructor's cleanup to a catch-all, and five hundred thrown and caught in a loop. The runner can also bound the guarded calls in progress at once (`--most-guards`), which a resume that left its own behind would exceed. `boot` is a game of two modules, shared objects as the SDK's are, built into a game executable by `biwa build` and Ninja as a player's game is, and run as that executable runs: the runtime reads the work folder (`guest_pack` also writes `modules/` and `npdm.json`), maps the modules, starts the main thread at `rtld` as Horizon starts a process, and `boot_rtld.c` does what Horizon's `rtld` does: it walks the address space with `svcQueryMemory` from address 0 until the address wraps, takes each block of code memory R-X with a MOD0 header as a module, relocates them, binds `main`'s import from `rtld` by symbol, and calls `main`, then ends the process with `svcExitProcess`. It runs with the lifted code and with `--interp`. Each one checks one behaviour and exits with a code:

- Calls, tail calls, jump tables, indirect calls into unknown code (interpreter fallback and coverage file).
- C++ exceptions across three frames, `setjmp` / `longjmp`.
- Threads, priorities, mutexes, condition variables, address arbiter, events, timeouts.
- Memory SVCs: heap, `MapMemory` move semantics, permissions, `QueryMemory`.
- Stops and crash reports (`stops`): a game that must stop, once per case, each case with a work folder whose program ID ends in its number, which the guest reads with `svcGetInfo`: a read of a lent page, a read of a page with no access, a write to a read-only one, `BRK`, an unimplemented SVC, an unreported `svcGetInfo` type and a fault on a second thread, each two calls deep. `check_stop.cmake` checks the exit code (3) and the report against `stops_expect.cmake`, lifted and with `--interp`, natively and under Wine.
- IPC: a session to a test service, every descriptor type, domains, handles.

They are written from scratch for Biwa and contain no Nintendo code.

Under `linux-tsan`, the guest's own synchronisation is invisible to ThreadSanitizer: lifted code reads and writes guest memory with plain volatile accesses, so a spin loop on a flag another thread sets, correct on the console, is reported as a data race. So TSan builds (`BIWA_TSAN`) reach aligned guest memory with relaxed atomics, in the interpreter and the runtime; unaligned accesses stay volatile. Lifted code is not instrumented, so TSan sees the runtime's own races there, and the guest's through the interpreter (`--interp`).

### Runtime and services ([05](05-runtime-os.md))

Unit tests for the HIPC / CMIF parser and builder, each service's commands with hand-built messages, the RomFS reader on built images, save data commits.

### GPU and shaders ([06](06-gpu-nvn-vulkan.md), [07](07-shaders.md))

NVN calls made directly by test code render synthetic scenes on lavapipe, compared with reference images in `tests/gpu/ref/`. Synthetic Maxwell programs go through the ported recompiler, `spirv-val`, and lavapipe.

## Debugging tools

| Tool | What it gives |
|---|---|
| Logs | Per subsystem (`cpu`, `svc`, `ipc`, `fs`, `nvn`, `vk`, `audio`, `hid`), levels, one file per run under `<work>/logs/` |
| Stops | Unimplemented SVC (named), `svcGetInfo` type, service command or NVN function, a guest `BRK` (with its immediate), an undefined instruction: one line naming it and where (`main+0x1a4`, with the module symbol whose function holds it, `[_ZN2nn2os4WaitEv+0x24]`, else the lifted function), the registers, a guest backtrace and the thread's last 16 SVCs with their arguments and results (`biwa/rt/report.h`). Exit code 3 |
| Crash reports | Host faults (`biwa/platform/fault.h`): on Windows a vectored exception handler that only looks at fault codes (access violations, illegal instructions, integer division, stack overflow; C++ exceptions, breakpoints, debug output and guard pages pass through) and claims only faults of guest code, so a driver's own `__try` still works, plus the unhandled exception filter as the last chance; on Linux `SIGSEGV`, `SIGBUS`, `SIGILL` and `SIGFPE` with `SA_ONSTACK` on a 256 KiB alternate stack per thread, passed on to what was there before (a sanitizer's handler, or the default). A fault in lifted code, or an access to a guest address while a thread runs guest code, is a guest data abort: the address and its memory block, the guest function, registers, backtrace and last SVCs, then exit code 3. Other faults on a thread running guest code print the guest context, then the host's own handling follows. The report is built in a fixed buffer and written with `write` / `WriteFile`; the memory map is read with a lock it only tries to take, frame records only where the map says the guest may read them, aligned, each above the one before, at most 64. One report at a time: another thread that faults meanwhile waits for the end. Backtrace frames and SVC call sites are named the same way. Still to come: the last IPC calls |
| `--trace=svc,ipc,nvn,thread` | Every call of the chosen kinds, with arguments and results, one per line in a fixed format so two runs (or a run and another implementation's log, converted) can be compared with a diff |
| `biwa lift --explain <module>:<offset> <work>` | How an address was found, its functions, their blocks, and the code of its block |
| `--interp=<module or range>` | Run chosen code on the interpreter instead of its compiled version, to bisect lifter bugs |
| `--compare=<range>` | Run a function both ways from the same state and report the first difference |
| RenderDoc | GPU captures (F12 starts a capture through RenderDoc's in-app API when RenderDoc is attached) |
| PDBs | WinDbg, Visual Studio, PIX and Superluminal |

## CI

GitHub Actions on every push to `main`: `linux-debug` + tests, `linux-asan`, `linux-tsan`, `cross-release` + tests under Wine, `lint`. A red build is fixed before the next step.
