# 04 — CPU recompiler

The game's AArch64 code becomes C ahead of time; Clang compiles that C to x64. The runtime supplies what C cannot express by itself: indirect branches, system calls, exclusive monitors, the FP environment, and an interpreter for code the lifter did not find.

## Scope

The A64 instructions a Switch game can execute at EL0 on the Cortex-A57 (ARMv8.0-A):

- Integer, loads and stores (all addressing modes, pairs, exclusives, acquire/release), branches.
- FP and AdvSIMD (NEON), including FP16 conversions.
- The crypto extension (AES, SHA-1, SHA-256, PMULL) and CRC32, which the SDK's crypto code may use.
- EL0 system registers: `TPIDR_EL0`, `TPIDRRO_EL0`, `CNTPCT_EL0`, `CNTVCT_EL0`, `CNTFRQ_EL0`, `FPCR`, `FPSR`, `NZCV`, `DCZID_EL0`, `CTR_EL0`.
- Not needed: ARMv8.1+ (LSE atomics, RDM), SVE, A32/T32.

## Pieces

```mermaid
flowchart LR
  IMG[module image<br/>+ symbols, relocations,<br/>.eh_frame, coverage] --> AN[analysis<br/>functions, CFG,<br/>jump tables]
  PRO[port profile] --> AN
  DEC[decoder] --> AN
  AN --> EM[C emitter]
  LOW[lowering<br/>operands, checks] --> EM
  LOW --> INT[interpreter]
  SEM[a64_sem.h<br/>instruction semantics] --> LOW
  EM --> GEN[gen/*.c] --> CL[clang] --> EXE[game executable]
```

### Decoder

- Generated from a table of bit patterns, starting from dynarmic's `a64.inc` (0BSD), with each entry naming an instruction and its fields. `third_party/dynarmic/a64_extra.inc` adds the ARMv8.0 entries `a64.inc` leaves commented out (scalar and vector SQDMLAL, SQDMLSL, SQRSHL, UQRSHL, scalar SQDMULL and the saturating rounding narrows).
- Checked against Capstone: every encoding Capstone decodes either decodes in Biwa or is on an explicit "not supported" list (`tests/a64/sweep.cpp`), each entry with its reason: an extension after ARMv8.0 (LSE, RDM, pointer authentication, half-precision arithmetic, dot product, MTE, SVE, SME, ...), not available at EL0 (`tlbi`, `at`, `hvc`, system registers outside op0 2–3, ...), `udf`, or bits the architecture says should be one or zero set otherwise (Capstone ignores them; compilers never emit them). `a64_test` checks a spread-out sample of 2^20 encodings on every run; `a64_sweep` checks all 2^32 (about ten minutes on two cores).
- Biwa's table accepts some encodings Capstone rejects: reserved field values (a vector arrangement that does not exist, a shift type of 3, ...) that the A64 manual makes UNDEFINED. The semantics reject them, so they raise an undefined-instruction exception like on hardware.

### Semantics: one source of truth

- `src/a64/a64_sem.h` is C17 with `static inline` functions, one per instruction form: `sem_add_ext`, `sem_ldp_post`, `sem_fmla_vec`, …
- Each form's semantics is a **value-level core** that takes and returns values (`uint64_t`, vectors, flags) and never reads or writes registers. Register reads and writes are typed operations of the lowering (below), which each backend carries out: the interpreter on `BiwaCpu`, the C emitter as `c->x[n]` (phase 1) or C locals (phase 2). Memory and the FP control state (`FPCR`, `FPSR`'s cumulative flags) are not registers to promote; cores reach them directly.
- The C emitter writes calls to them, and the interpreter calls the same functions, so lifted code and the interpreter cannot disagree.
- Clang inlines the small ones in generated code. Large ones (most FP and SIMD, crypto) stay out of line as the exact slow path behind a fast path (below), so code size and compile time stay bounded; the slow version stays the reference in tests.

### Lowering: one decoder for the interpreter and the emitter

- For each decoded form, one **lowering** function reads its operand fields, rejects reserved values (an undefined instruction, as on hardware) and names the semantic call with its arguments. It is written once, against a backend: the interpreter's backend makes the call; the emitter's backend writes the same call as C.
- So the interpreter and lifted code cannot disagree on operands or on what is undefined either, and the Unicorn tests of the interpreter cover the emitter's decoding too.
- `biwa/a64/lowering.h`: `Lower(backend, op, word, pc)` describes a form with typed operations:
  - register reads (`ReadX`, `ReadXsp`, `ReadFlags`, `ReadV`) and writes (`WriteX`, `WriteXsp`, `WriteFlags`, `WriteV`);
  - calls of value-level cores on those values and on decode-time constants (immediates, field values; a PC-relative value is computed from `pc`): `Call` for a value alone;
  - `Access` for a value from guest memory, the exclusive monitor or FPSR (loads, a store-exclusive's status, an FP operation that raises FPSR flags, a saturating integer operation that sets FPSR.QC), made exactly once and in order, even when the value goes unused (a load or an FCVTZS into XZR); `Do` for an effect alone (stores); `kState` passes the CPU state to the cores that keep the monitor, FPCR and FPSR;
  - `TrapIf` for a guest exception raised by the operands (an unaligned exclusive access): nothing after it happens;
  - branches, the instruction's last operation: `Jump`, `JumpIf`, `JumpIndirect`, `CallDirect`, `CallIndirect`, `Return`, so the emitter knows a call from a jump and a return from both.
  - `SupervisorCall` (SVC, after the exclusive monitor is cleared) and `Raise` (BRK); `ReadSystem` / `WriteSystem` for the system registers that need the emitter's own code: `MSR FPCR` (a barrier for FP code around it, MXCSR kept in step: rounding, and DAZ / FTZ in the fast path), `MRS FPSR` (the host's flags folded in first), `MSR FPSR` (the host's flags cleared), the counter (`CNTPCT_EL0` / `CNTVCT_EL0`, from the runtime) and the thread pointers.
- Every read comes before the first write, so an instruction whose destination is also a source reads the old value in every backend. Flags are their own core call (`sem_addsub_flags` beside `sem_addsub`), so phase 2 can leave it out where nothing reads them.
- The interpreter's backend reads and writes `BiwaCpu`. `CallWriter` writes phase 1's C one instruction at a time: `c->x[0] = sem_addsub(true, false, c->x[1], 16);`, an access as `const uint64_t t0 = sem_load(c->x[1], 3, 1);` before the writes, branches and traps as macros (`BIWA_CALL(0x2004ull, 0x1008ull);`) that the emitter, or a test, defines. With `locals` (phase 2) it writes the same calls on the function's C locals (`x0 = sem_addsub(true, false, x1, 16);`), with no change to the lowering, and records the registers each instruction read and wrote for the emitter (below).
- Every form the decoder knows is lowered (later extensions' forms are undefined), so the interpreter is `Step` and `Run` over `CpuBackend`. A vector core takes its operands as values and returns all of Vd; a form passes Vd's old value only when it keeps or combines it (TBX, BSL, MLA, the "2" narrowing forms, ...), a zero vector otherwise.

### CPU state

```c
typedef struct BiwaCpu {
    uint64_t x[31], sp, pc;
    uint32_t nzcv, fpcr, fpsr;
    __attribute__((aligned(16))) uint8_t v[32][16];
    uint64_t tpidr_el0, tpidrro_el0;
    struct { uint64_t addr, lo, hi; uint8_t size, valid; } excl;   /* exclusive monitor */
    struct BiwaThread *thread;                                     /* runtime side */
} BiwaCpu;
```

One per guest thread, owned by the runtime, reached through a host `thread_local` (1.4 ns per access with Clang).

## Analysis: finding functions

The analysis starts from the module's memory image (the decompressed NSO): its segments, and from MOD0 the `.bss` range, `.dynamic` and `.eh_frame_hdr`. `.dynamic` gives the dynamic symbols (counted from `DT_HASH`, or `DT_GNU_HASH` when a module has only that) and the relocations: `RELA`, `RELR` (newer SDKs pack the relative relocations this way; their addends are in the image) and the PLT's. `.eh_frame_hdr`'s search table lists the FDEs; each one's CIE says how its pointers are encoded, and gives its function's start, size and LSDA (the C++ exception table, if any). An LSDA's call-site table gives the function's landing pads (inside the function, or the module does not load).

Entry points, in order of trust:

1. The module entry and exported dynamic symbols in `.text`: `STT_FUNC`, and the `STT_NOTYPE` ones hand-written assembly exports (`memcpy`, `setjmp`).
2. `.eh_frame` FDEs: each `pc_begin` is a function start (the SDK and most games are built with unwind tables).
3. Direct call targets (`BL`).
4. Relocation targets in `.text`: `R_AARCH64_RELATIVE` and `ABS64` values that point at code, such as vtables and function-pointer tables.
5. `ADR` / `ADRP + ADD` constants that point into `.text` and decode as code, outside every FDE or at an FDE's start. Inside an FDE they are labels of that function (jump-table bases, mostly), not entries: FDE ranges are authoritative.
6. Addresses from `coverage/<module>.tsv`, written by earlier runs (below).
7. Extra entries from the port's profile, and the functions it takes over by address.

Then recursive descent builds each function's control-flow graph:

- `B` to another known entry is a tail call; conditional branches stay inside the function. With unwind data, "another" means outside the branch's FDE, or an entry that starts an FDE: a label inside the FDE that is also an entry (one the profile lists) stays a branch.
- Blocks also end where an FDE ends, so code after a call that does not return is not followed into the next function. All entries are found first; the final pass then builds every function knowing them all.
- An entry whose first word is not an instruction is set aside and reported: data at the start of `.text`, or the trap word some SDK functions begin with. Reaching one at run time raises the undefined-instruction exception, as on the console.
- `BR` is a jump table when a backward slice (the code the descent went through to reach the `BR`, up to 1024 instructions, since the compiler moves a table's code away from its bounds check) finds Clang's pattern: an index bounded by `CMP` with an immediate and a `B.cond` that leaves the table code for larger indices (`B.HI` / `B.HS` not taken, or `B.LS` / `B.LO` taken), where the index is the compared register or a copy or low-bit mask of the same value; or, with no `CMP`, an index of at most 8 bits of a value, kept by a mask (`AND #2^k-1`, or `UBFM #0`: Clang bounds `switch (x & 3)` over every value by the `AND` alone) or taken out by a `UBFX` or a shift (of a loaded byte, say); a table address from `ADRP + ADD` or `ADR`; an element load (`LDRB` / `LDRH` for Clang's compressed tables of 1- or 2-byte entries, `LDRSW` for 32-bit offsets); a base from `ADR` (or the table itself, for 32-bit offsets); and `ADD Xd, Xbase, Xelem{, LSL #2}` before the `BR`. Every target must be an instruction of `.text` in the `BR`'s FDE. The emitted `BR` is a `switch` on the computed address with the table's targets as labels and dispatch as the default, so a table found incompletely, or not at all, costs speed but never correctness; the port's profile can name a table the slice misses.
- PLT stubs (`ADRP x16; LDR x17, [x16, …]; ADD x16, …; BR x17`) are recognised: the block ends in a tail call to what their GOT slot holds, which the build resolves the way `rtld` does (below), except that a port's takeover of the symbol comes before every module's export. Any other `BR` (mostly tail calls through a loaded function pointer) is an indirect jump through dispatch, and `biwa lift` counts them, so a port can describe one if it matters.
- `RET` returns. Code shared by two functions is emitted in both.
- The port's patches are applied to the image before analysis, and its ignored ranges (data inside `.text`) are never decoded.

`biwa lift <work>` lists, for each module, the functions and blocks found, the indirect branches left, and the entries set aside. `biwa lift --explain <module>:<offset> <work>` prints how that address was found, the functions it belongs to with their blocks, and the code of its block (disassembled with Capstone).

## Generated C

One C function per guest function: `void f_0000000008123450(BiwaCpu *restrict c, uint64_t ret)`, named by its guest address (the module's base plus the analysis's offset, as every address in the C is), with a label at each block something branches to and each instruction in braces of its own, so its temporaries end with it. `c` is `restrict`: guest memory never holds the CPU state, so guest stores do not force registers to be reloaded. `ret` is the guest address the function must return to: the address after the `BL` that called it, passed on unchanged through tail calls. `rt_jump` and a port's takeovers have the same signature (the target goes in `c->pc`), as `musttail` requires. `biwa/a64/lifted.h` declares the runtime's side (`rt_jump`, `rt_call`, `rt_svc`, `rt_trap`, `rt_counter`) and the function table (guest address, host function) the emitter (`biwa/lift/emit.h`) writes for dispatch; each file of lifted code declares only the functions and hooks it names, so a change elsewhere leaves it alone. The executable's tables are a file of their own (`gen/functions.c`): the modules with their addresses and build IDs, the function table, the hooks by address (the interpreter runs them too) and the FP model.

| Guest | Generated C |
|---|---|
| Register | Phase 1 (`strict_state`): `c->x[n]`. Phase 2: C locals inside the function, written back before calls and exits and read again after calls (below) |
| Flags | Phase 1: computed and stored at each flag-setting instruction. Phase 2: a local like the registers, not written back at calls and returns, so Clang drops a computation nothing reads |
| Load / store | `sem_load(addr, size, opc)`, `sem_store(addr, size, v)`: identity-mapped, volatile, `may_alias` and unaligned-safe, compiled to one `mov` |
| `BL` known target | `c->x[30] = next; f_target(c, next);` then the next block. `X30` is always written: callees save it, and the unwinder and backtraces read it |
| `BLR` | `c->x[30] = next; rt_call(c, target, next);` through dispatch |
| `B`, `B.cond`, `CBZ`, ... in the function | `goto L_<address>;` |
| `B` to another function | `__attribute__((musttail)) return f_target(c, ret);` |
| `BR` through a jump table | `switch (target)` with a `goto` per target found and `default:` dispatch |
| PLT stub's `BR` | A tail call to what the build bound the GOT slot's symbol to, when the slot holds that address; dispatch through the slot otherwise (an unresolved symbol, or `rtld` binding it differently) |
| `BR` (other) | `c->pc = target; __attribute__((musttail)) return rt_jump(c, ret);` |
| `RET Xn` | `const uint64_t r = Xn; if (r == ret) return;` otherwise `c->pc = r;` and dispatch: `longjmp` and the unwinder return through a restored `X30` |
| Code past the end of its block (after a call that does not return, at its FDE's end) | `c->pc = end;` and dispatch, as the CPU would run on; never into the next label |
| Port override | The port's host function instead of a lifted body, for direct calls, PLT stubs and dispatch alike |
| Port hook | A call to the port's hook function, with `c`, before the instruction at that address |
| `SVC #n` | The exclusive monitor cleared (as returning from the kernel does on the console), `c->pc` past it, `rt_svc(c, n);` |
| `LDXR` / `STXR` and pairs | Monitor in `c->excl`; the store is a compare-and-swap against the loaded value (`cmpxchg16b` for 128-bit pairs); unaligned addresses raise an alignment fault, as on the A57 |
| `LDAR` / `STLR` | Acquire load; sequentially consistent store, since `STLR` may not pass a later `LDAR` (a C release store could) |
| `DMB` / `DSB` / `ISB` | `atomic_thread_fence` of the matching strength |
| `DC ZVA` | Zero the 64-byte block (`DCZID_EL0` reports 64 bytes) |
| `DC` / `IC` maintenance, `YIELD`, `WFE`, `SEV` | No-ops or `_mm_pause` |
| `BRK`, undefined, an alignment fault | `c->pc = pc; rt_trap(c, kind); return;`: a stop with a report (the `return` in case it returns) |
| `MSR FPCR` | An out-of-line call taking `c` (`biwa_write_fpcr` / `_fast`): no FP operation moves across it |
| `MRS CNTPCT_EL0` | Host counter scaled to 19.2 MHz |

Generated code is GNU C17 (`return f(c, ret);` of a `void` call, which `musttail` needs, is a GNU extension) compiled with `-fno-strict-aliasing`, so guest memory accesses and the CPU state never break type-based alias rules, and with `-fexceptions`, so a guest resume can unwind through it (below).

### Registers in locals (phase 2)

Phase 1 keeps every register in `c`. `restrict` lets Clang keep them in host registers between calls, but each guest access is volatile, and Clang reloads `c`'s fields after every one; every flag-setting instruction also packs and stores NZCV, even when only the next `B.cond` reads it. Phase 2, the default, keeps the guest registers (`X0`–`X30`, `SP`, NZCV, `V0`–`V31`) in C locals of each function: `uint64_t x19 = c->x[19];` at its start, then the lowering's calls on them. FPCR, FPSR and `TPIDR_EL0` stay in `c`.

Where the function meets code that reads or changes the registers in `c`, it syncs:

| Where | Written back to `c` before | Read again after |
|---|---|---|
| `BL`, `BLR`, a guarded call | what may have changed, but the flags | what is read later, the flags included (from `c`) |
| `SVC`, a port's hook | what may have changed | what is read later |
| `MSR FPCR` (a barrier: below) | what may have changed, but the flags | what is read later, but the flags |
| Dispatch, a tail call, a trap | what may have changed | |
| `RET` to the caller | what may have changed, but the flags | |

- What "may have changed" and "is read later" comes from two passes over the function's blocks, at instruction level since a call is in the middle of a block: forward, the registers written since the last sync on some path (from the function's entry and from the resume sites, where nothing has: a guarded call reads everything it needs again before it goes there); backward, the registers a later instruction reads, or a later sync writes back while they may still hold the value read here, before anything writes them. So a call writes back only what the function changed and reads again only what it uses after; a register written on one path is written back where the paths meet, and read again after the call so that the value written back is never stale.
- The flags are not kept across calls and returns: AAPCS64 leaves NZCV undefined after a call and on entry, and compiled code never reads it before setting it. So a call or return does not write the flags back, and the local's computation is dead unless a `B.cond`, `CSEL` and the like, a dispatch, a tail call, a trap, an SVC or a hook reads it; Clang removes it then. Dispatch and tail calls write them back: their target may be code in the middle of a function (a jump table's case run by the interpreter, an entry from coverage) that reads flags set before the branch. A test (`WritesTheFlagsBackForDispatch`) branches to code with no function that reads them.
- The emitter writes placeholders while it lowers a function and fills them in once the passes have run (`Emitter::Analyze`, `Fill`), so it lowers each instruction once.
- Resumes: the guest's unwinder (lifted code too) writes the registers it restores back to `c` before its final branch, as every exit does, and the guarded call that catches the resume reads them all again before it goes to the landing pad. Frames that the host unwinds in between had written back what they changed before their calls.
- What a report shows: a data abort in lifted code (a host access violation) reports the registers as they were in `c` at the function's last sync; a trap writes them back first. The interpreter's are exact.
- `strict_state` (a profile switch, [10](10-game-bring-up.md)) writes phase 1's C: every register in `c`, the flags stored at every flag-setting instruction. For a game that relies on flags across calls, or to bisect.

The differential test writes every lowered form and every sequence again with its registers in locals, written back at each way out and around `MSR FPCR` ([09](09-testing-and-debugging.md)); the emitter's end-to-end test runs its program in both phases, with a loop that keeps values in callee-saved registers across calls.

## Floating point and SIMD

The exact model below is what the interpreter and the slow path implement. Lifted code takes a fast path first.

- The rounding mode follows `FPCR`: writing `FPCR` sets the rounding field of the thread's MXCSR. In this exact model the host's FTZ and DAZ stay off (the fast path below turns them on with `FPCR.FZ`).
- The host computes; the helpers make the result ARM's. NaN operands are handled before the host sees them (the first signalling NaN, else the first quiet one; `FPCR.DN`); an invalid operation's NaN becomes ARM's default NaN (x86's is negative); fused multiply-add uses FMA3, never a separate multiply and add.
- Flush-to-zero is done by the helpers: a denormal operand reads as zero and raises `IDC`; a tiny result becomes zero and raises `UFC` alone (x86 would add `IXC`). ARM detects tininess before rounding, x86 after: a result that rounded to the smallest normal is recomputed rounding towards zero to tell, which costs nothing on other results. With `FZ` set, the helpers save and restore MXCSR's flags around each operation to tell its own flags apart.
- `FPSR`'s cumulative flags: those the host raises gather in MXCSR and are folded into `FPSR` when it is read and when guest code stops; those only the helpers know go to `FPSR` directly. The runtime saves the guest's MXCSR and restores the host's when it leaves guest code (an SVC, a host callback).
- The helpers' host operations are compiled with `#pragma STDC FENV_ACCESS ON` and contraction off, so the compiler neither folds them nor moves them past changes of the rounding mode or flags.
- AdvSIMD uses Clang vector types (`uint8x16`, `float32x4`, …) and SSE / AVX2 intrinsics where Clang does not pick the right instruction.
- Crypto: AES-NI and SHA-NI when the CPU has them, portable C otherwise.

### Fast path in lifted code

- Lifted code computes FP and SIMD with the host's scalar and vector instructions directly, then makes a cheap check (a vector compare and a mask test). Only when the check fires does it call the exact helper, out of line, on the original operands:
  - a NaN in the result (ARM's NaN propagation and default NaN differ from x86's);
  - with `FPCR.FZ` set, a result that is the smallest normal, positive or negative (below), from arithmetic and from narrowing conversions (`FCVT` and `FCVTN` from double to single: `CVTSD2SS` also detects tininess after rounding);
  - a float-to-integer conversion that saturates (x86 returns `0x80…0`);
  - `FMAX`, `FMIN`, `FMAXNM`, `FMINNM` with a NaN operand or zeros of both signs. x86's `MAXSS` / `MINSS` return the second operand then, even for a signalling NaN (`maxss(SNaN, 5.0)` is 5.0, where ARM returns a quiet NaN and raises `IOC`), so a NaN check on the result is not enough. Their check looks at the operands: an unordered compare, or both operand orders compared bitwise (`max(a, b) != max(b, a)` catches a NaN and zeros of different signs; two identical NaNs give a NaN result, which the result check catches);
  - `FRECPE`, `FRSQRTE` and the other estimates, and half-precision conversions, always use the helpers.
- Flush-to-zero: in the fast path, writing `FPCR` also sets MXCSR's DAZ and FTZ from `FPCR.FZ`. DAZ reads denormal operands as zero of the same sign, as ARM does (also in compares and conversions). FTZ flushes results that are tiny after rounding; ARM flushes those tiny before rounding, which also takes in results that round up to the smallest normal, hence that one check. The exact helpers, the interpreter and `strict_fp` run with DAZ and FTZ off, so the slow path switches them off around its call, and the interpreter does while it runs.
- Values are bit-exact for every `FPCR`: the rounding mode comes from MXCSR, which follows `FPCR` at run time, and the `DN` / `FZ` cases the host gets wrong go to the exact helper. Integer saturation sets `QC` exactly.
- The emitter computes into a temporary and writes `Vd` only after the check, so the slow path still has the original operands when `Vd` is also a source.
- The fast path is compiled without `FENV_ACCESS`, so Clang may vectorise and schedule it. Two consequences:
  - An `FPCR` write is a barrier: registers that may have changed are written back to `c` before the runtime call that sets MXCSR and those read later are read again after it, so no operation moves across it. The call must be out of line (`biwa_write_fpcr_fast`): Clang sees through an inline one, forwards the reload from the write-back, and moves FP operations across it (the differential test caught this when its harness used the inline core). Clang may fold constant expressions assuming round-to-nearest; guest code rarely computes on two constants (the differential test meets one: `UCVTF` of an `FCMGE`'s mask, constant -1 or 0, folded in round to nearest whatever `FPCR` says).
  - `FPSR`'s cumulative flags are best effort: they come from MXCSR's view (no `IDC`; x86's rules for `UFC` and `IXC`), and an operation whose result is never used may not run at all.
- `strict_fp` (a profile switch, and always the interpreter) sends every operation through the exact helpers with `FENV_ACCESS`, so `FPSR` is bit-exact too. Differential tests run both ways.
- Host code that guest code calls (an SVC's handler, a port's takeover or hook, later the GPU's adapters) runs in the host's default FP environment, not the guest's: `rt_host_enter` folds the flags guest code raised into `FPSR` and sets round to nearest without DAZ, FTZ or flags; `rt_host_leave` gives the guest's environment back, without the flags host code raised. Takeovers are entered through `f_takeover_<name>`, which the executable's tables define around the port's function; lifted code and the interpreter put each hook call between the two, and the runtime its SVC handler (`biwa::rt::HostFp`). Generated C uses them as a scope (`BIWA_HOST_FP_SCOPE`, Clang's cleanup attribute), so the guest's environment also comes back when an exception unwinds through it. It costs two MXCSR writes a call. Host code that has to run guest code, such as a takeover signalling a game's event with the SDK's own `nn::os::SignalEvent`, calls it with `rt::CallGuest`: a nested run on the same thread, below the caller's stack pointer, that leaves the caller's registers as they were.
- Where it lives: `biwa/a64/a64_fast.h` has a `sem_fast_X` for each exact FP core `sem_X` that does host arithmetic (and the conversions), with the same signature and value; `CallWriter` writes those names when its `fast_fp` is set. The slow paths are compiled once, in `fast.c`, cold and out of line. Scalar `FADD`, `FSUB`, `FMUL`, `FDIV`, `FSQRT`, the fused forms, `FCVT` between single and double, `FRINT*` but `FRINTA`, `FCVT*` to integers but `FCVTA*` and 64-bit unsigned results (`ROUNDSD` then `CVTTSD2SI` to 64 bits, range-checked), and `SCVTF` / `UCVTF` (a 64-bit unsigned value converted by halves with a sticky bit: Clang's own sequence gives -0 for 0 when rounding downwards) have their fast path. Scalar `FMAX` / `FMIN` need none: their exact core compares the bits as integers and inlines. AdvSIMD FP works on Clang vector types over the 128-bit register, checking only the form's active lanes (two of four for 2S, one for the scalar forms) and clearing the rest of Vd: `FADD`, `FSUB`, `FMUL`, `FDIV`, `FABD`, `FMLA`, `FMLS`, the pairwise forms (even lanes against odd ones), `FMAX` / `FMIN` / `FMAXNM` / `FMINNM` (an operand selected in both orders, operands flushed first with FZ since a selected operand is not flushed by DAZ), the compares (no check: a NaN compares false, DAZ reads denormals as zero), `FABS`, `FNEG`, `FSQRT`, `FRINT*` but `FRINTA`, `FCVTZS` and its rounding forms and `SCVTF` on 32-bit lanes, `FCVTL` from single and `FCVTN` to single, and scalar `FADDP`. The estimates, `FMULX`, `FRECPS`, `FRSQRTS`, half precision, `FCVTXN`, `FCVTA*`, unsigned and 64-bit lane conversions, and the other reductions are only the slow path. On hosts without SSE (an aarch64 test host) every `sem_fast_X` calls its slow path, the exact core out of line: inlined at every instruction with its operands known, each core's lanes and cases multiply lifted code (about six times the compile time of a retail module's busiest files).

## The game executable

- The lifted C of every module of a game links with the runtime and the port's hooks into one executable ([01](01-build-and-toolchain.md)). Module addresses are fixed, so the lifter knows them all.
- Imports between modules are resolved at lift time the way `rtld` resolves them at run time (its lookup order, the same fixed addresses): a call through a PLT stub to a function another module defines becomes a direct C call. A symbol binds to the first module in load order that exports it with `STB_GLOBAL`, else to the first that exports it with `STB_WEAK`; `STB_LOCAL` symbols are never exported (`biwa/lift/link.h`). A port's takeover takes precedence: a symbol it names resolves to the takeover, not to any module's export, and the function's own address maps to it too (direct calls inside its module, dispatch). `rtld` still performs the relocations in guest memory, so data pointers and the GOT hold what the game expects.
- One sorted table of (guest address, host function) covers all modules. Lifted functions are compiled into a section of their own (`BIWA_LIFTED_CODE`: `.text$biwa_lifted_m` on Windows, between the runtime's markers `$biwa_lifted_a` and `$biwa_lifted_z`, which the linker sorts around it; `biwa_lifted` with the linker's `__start_` / `__stop_` symbols on Linux), so the runtime sorts the table by host address once and maps a host pc back to its guest function: the nearest function below it in that section. Crash reports and profilers use it. Clang may inline a lifted callee into its caller, whose function the report then names. The executable also lists the modules' defined function symbols (`biwa_symbols`: address, size, name as the module spells it), which reports name addresses by.

## Dispatch

`rt_call` / `rt_jump` map a guest address to a host function (and pass `ret` on) (`biwa/rt/dispatch.h`):

1. A per-thread direct-mapped cache (4,096 entries, keyed by address bits; misses are cached too, and every cache starts again when the code changes).
2. On a miss, binary search in the executable's sorted table.
3. Not found: the interpreter.

The interpreter, started at an address with no function, runs until the code returns to the `ret` it was given. A call it makes to a lifted function runs that function with `X30` as its return address, and it continues there. A branch it takes to one runs it in place of the function it is in, returning where that one does, which it knows from the calls it has made: in the middle of a function (an interpreted case of a jump table that goes on to an address coverage made an entry) `X30` is only what an earlier call left, and a function given the wrong `ret` would return through dispatch, on top of the host frames it should have left, once each time round. The port's hooks run before their instructions here too. Lifted code and the interpreter each have their FP environment (the fast path's or the exact one, and the exact one), and the flags raised so far are folded into `FPSR` at every handover. Traps, and SVCs while no kernel handles them, unwind to whoever started the guest code as a `GuestStop`.

Calls into guest code from the runtime (a thread's entry, host callbacks into the game) set `X30` and `ret` to a runtime-owned guest address, so the function's `RET` returns to the host.

## Interpreter and coverage

- The interpreter runs guest instructions from guest memory with the same semantics. When it reaches an address with compiled code, it calls that code; compiled code that reaches an unknown address enters the interpreter.
- Its loop (`biwa::a64::Run`) fetches and steps until an instruction does not complete (SVC, `BRK`, undefined, alignment fault), pc is not a multiple of 4 (PC alignment fault), pc reaches a given stop address, or a step limit runs out. It sets the guest's FP environment from `FPCR` on entry, and on exit folds the raised flags into `FPSR` and restores the host's.
- Each address where the interpreter starts is recorded and added to `coverage/<module>.tsv` (`biwa/rt/coverage.h`: one offset from the module's base a line, in hex, merged with what the file already holds). The next `biwa build` treats them as entries, so the slow path shrinks with every run. A game run writes each one into its work folder as it finds it (so a run that stops, exits or is killed keeps what it found) and says it on its output (`biwa: the interpreter started at main+0x1a0; coverage/main.tsv has it for the next biwa build`); a run with `--interp` writes nothing, since every function would be a start there.
- The interpreter is also the reference for differential tests ([09](09-testing-and-debugging.md)).

## NROs (modules loaded at run time)

- When the game loads an NRO through the `ro` service, the runtime hashes the image (build ID) and maps it at a fixed address chosen from that build ID in the NRO region ([05](05-runtime-os.md)), so code lifted for that address is valid on every run.
- NROs the port lists (found in the RomFS) are lifted ahead of time at their slots and linked into the executable like the other modules.
- An NRO not lifted yet is saved as `nro/<build id>.nro` and runs on the interpreter. `biwa build` lifts every saved NRO next time.
- A second simultaneous instance of the same NRO would need another address. Until a game does that, it stops with a report.

## Leaving functions other than by `RET`

C++ exceptions, `longjmp`, and fibers resume at a guest address with a guest `SP` belonging to a caller further up. In lifted code, those callers are C frames on the host stack. Games built with C++ exceptions need this from the start.

- The guest's own unwinder (recompiled with the SDK) still does the work: it reads `.eh_frame`, finds the landing pad, restores registers and branches there. The final branch (`BR`, or `RET` through the restored `X30`, as LLVM's unwinder and `longjmp` do) arrives at `rt_jump`: a `BR` always does, and a `RET` does because its target is not `ret`.
- The lifter knows every landing pad (from each FDE's LSDA) and every `setjmp` return site (the instruction after a `BL` to `setjmp`, `_setjmp`, `sigsetjmp` or `__sigsetjmp`, defined in the module or reached through a PLT stub). Both start blocks of their function (`Function::resume_sites`), since only the unwinder or `longjmp` goes there. In a function that contains one, calls go through `rt_guarded_call(c, function, target, next, owner)`, a small C++ wrapper with a `try` / `catch` that records the guest `SP` of the call and the calling function; the executable's tables list every resume site with its function (`biwa_resume_sites`).
- `rt_jump` looks the target up in the table of resume sites (landing pads and `setjmp` return sites) first, before any dispatch:
  - A resume site with a guarded call of that `SP` on the host stack: it throws a host `GuestResume{sp, pc}` exception. Host unwinding removes the C frames in between (generated C is compiled with `-fexceptions`, and every x64 Windows function has unwind data). The guarded call returns the resume address (0 for a normal return), and its function jumps to that landing pad's label: the same C frame, its locals intact, and no host stack growth when a loop throws and catches again.
  - A resume site without such a call: a stop with a report. A resume never falls into the interpreter silently, on top of host frames that should have been unwound.
  - Anything else: ordinary dispatch. A guarded call's `SP` alone does not decide it, since a tail call through `BR` can run with the same `SP`.
- A resume out of interpreted code works as out of lifted code: the interpreter checks every branch it takes against the table, and its host frames unwind like the others. To come: when the interpreter runs a function and makes calls, its frame counting as a guarded call, so a resume into interpreted code unwinds to the interpreter's loop, which continues at the resume address. Until then the table only has the resume sites of lifted functions; every function with an FDE is lifted, and coverage lifts the rest on the next build.
- Cost: only functions with landing pads or `setjmp` sites pay for the guarded calls; every `RET` pays one compare.
- A homebrew test that throws across three frames, and one that `longjmp`s, are among the first CPU tests.

## Memory accesses

- Guest addresses are host addresses ([05](05-runtime-os.md)): no translation in generated code. The semantics read and write with plain host accesses through one pair of accessors; unaligned ones are allowed, as for normal memory on the console.
- Every guest access is volatile, so the compiler keeps each one the guest makes: a load whose value goes unused still faults where the console would, and a load in a loop stays in the loop, so a spin loop sees another thread's store. On x86 a volatile access is still one `mov`; what it gives up (merging and removing accesses) is rare in already-optimised game code. Sanitizer builds on Linux add a base to every access instead (AddressSanitizer reserves the address range the window uses): with `BIWA_GUEST_OFFSET`, on in every build with AddressSanitizer, the accessors and the interpreter reach guest address + `biwa_guest_offset`, which whoever maps guest memory sets. Game executables never do.
- CONSTRAINED UNPREDICTABLE forms that compilers do not emit (writeback with `Rt == Rn`, `LDP` with `Rt == Rt2`) behave as Unicorn does: the access first, then the writeback; for `LDP`, `Rt` is written last.
- The module's `.text` stays mapped read-only at its guest address, for literal pools, jump tables and the interpreter.
- An access to an unmapped or protected page raises a host access violation. The runtime's fault handler turns it into a guest data abort report ([09](09-testing-and-debugging.md)): the guest address and its memory block (state, permission, attributes: a lent page shows as locked), the guest function (from the host-to-guest map; lifted code does not keep the guest pc, the interpreter does), registers, guest backtrace.

## Performance plan

1. Correct first: registers in the struct, flags always computed, every indirect branch through dispatch. From the start: `restrict` state, direct calls between modules, and the FP fast path (it bounds code size as much as it saves time).
2. Registers in locals, flag liveness (above): measured on a retail game before and after ([11](11-roadmap.md)).
3. Guided by profiles on real hardware: hottest functions at `-O3`, hand-written semantic fast paths, possibly per-module LTO.
4. Guest accesses are volatile (above). Each is still one `mov`, but the compiler can no longer merge, forward or remove them: a store to `[sp, #off]` and its reload stay two memory accesses. Profiles decide whether some may be relaxed, for example stack accesses the function never lets escape; until then correctness comes first.

Compile time matters: a large game's main module can turn into hundreds of megabytes of x64 code, so chunked parallel builds and per-chunk caching ([01](01-build-and-toolchain.md)) are part of the design from the start.

## Open questions

- Whether some game code relies on flags surviving calls or returns, which phase 2 does not keep (AAPCS64 does not either). `strict_state` (all state in the struct, flags always stored) stays available to test that.
- What the `RET` compare costs on real games; it is one predictable branch per return.
- Fibers: games that use `nn::os` fibers need them as host fibers (`CreateFiber`) holding a guest stack.
