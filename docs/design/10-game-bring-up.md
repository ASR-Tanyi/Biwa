# 10 — Ports: bringing up a game

Biwa works like N64Recomp and XenonRecomp: the core (the tools and the runtime library) is general, and each game is a **port**. A port holds everything that game needs beyond the core: a profile that guides lifting and sets runtime switches, and hook code that the game executable links in. Ports contain no game code or data; players lift their own dumps.

## Core or port

| Goes into the core | Goes into a port |
|---|---|
| How the console behaves: an SVC, a service command, an NVN function, an audio feature, implemented as the console does it, when a port's game first needs it | What only this game needs: missed functions and jump tables, data inside `.text`, takeovers and hooks, patches (frame rate, resolution), commands it may have accepted, runtime switches |
| What every port uses: the profile format, the hook interface, glue such as libvpx for movie takeovers; takeovers of the NintendoSDK's own libraries (NVN's loader, the movie decoder), in every port | The implementations behind its takeovers of the game's or a third party's code (a middleware's movie API or codec); one several ports use is shared among the ports, which each name it |

When unsure, a fix starts in the port and moves into the core once a second game needs it.

## Port layout

Ports live in their own repositories, since each names a game. This repository has one, `ports/test`, for the homebrew test programs ([09](09-testing-and-debugging.md)); its `port.json.in` gets each program's build ID when the program is packed.

```
<port>/
  port.json   the profile
  hooks/      C or C++: takeovers, mid-function hooks, anything else the game needs from the host
  notes.md    what was learned at each milestone
```

`biwa port init <work> <port>` starts one: a `port.json` with the work folder's title ID, one version named by the game's display version (else the update's version number, else `base`) and each ExeFS module's build ID, which is all a game needs until it needs more; it never writes over an existing `port.json`. `biwa build <port> <work>` lifts the work folder's modules with the profile and links the hooks, the runtime and the lifted code into the game executable ([01](01-build-and-toolchain.md)).

## Profile

`port.json`, for example:

```json
{
  "title_id": "0100000000000000",
  "versions": [{ "version": "1.2.0", "modules": { "main": "<build id>", "sdk": "<build id>" } }],
  "entries": [{ "module": "main", "offset": "0x123450" }],
  "ignored": [{ "module": "main", "offset": "0x200000", "size": "0x40" }],
  "jump_tables": [{ "module": "main", "branch": "0x12f000", "table": "0x1a0000", "entry_size": 2,
                    "signed": false, "base": "0x12f010", "shift": 2, "count": 17 }],
  "takeovers": [{ "symbol": "memcpy", "with": "port_memcpy" },
                { "module": "main", "offset": "0x456780", "with": "port_decode_frame" }],
  "hooks": [{ "module": "main", "offset": "0x789ab0", "call": "port_frame_pacing" }],
  "patches": [{ "module": "main", "offset": "0x234560", "words": ["0x52800020"] }],
  "nros": [{ "path": "/module/plugin.nro" }],
  "accept": [{ "service": "prepo:u", "command": 10101 }],
  "runtime": { "core_model": false, "safepoints": false, "strict_fp": false, "strict_state": false, "nvn_api": "from-sdk",
               "report_system_version": "from-cnmt", "shader_discovery": null }
}
```

| Field | Meaning |
|---|---|
| `title_id`, `versions` | The game, and the versions (with each module's build ID) the port was made for; a build from any other stops and names the module |
| `entries` | Function entries the analysis misses ([04](04-cpu-recompiler.md)) |
| `ignored` | Data inside `.text`, never decoded |
| `jump_tables` | Tables the backward slice misses: the `BR`, the table, its entry size and signedness, the base label and shift, the number of entries |
| `takeovers` | Guest functions replaced by a hook function, by dynamic symbol or by module and offset ([05](05-runtime-os.md)); a symbol's takeover comes before every module's export of it |
| `hooks` | Hook functions called with the CPU state before the instruction at a guest address |
| `patches` | Instruction words replaced before lifting, and in guest memory at start (a frame-rate limit, a resolution) |
| `nros` | NROs in the RomFS, lifted ahead of time |
| `accept` | Service commands this game may have answered with success, each one logged when it happens |
| `runtime` | `core_model` and `safepoints` ([05](05-runtime-os.md)), `strict_fp` and `strict_state` ([04](04-cpu-recompiler.md)); the NVN API version ([06](06-gpu-nvn-vulkan.md)) and system version to report; an optional shader discovery plugin ([07](07-shaders.md)) |

The profile is read strictly (`biwa/lift/port.h`), because a mistake in it would otherwise show up much later as a wrong lift:

- An unknown key anywhere is an error, so a misspelt field fails instead of being ignored.
- Offsets and sizes are hex strings and multiples of 4; module names are the ExeFS's; build IDs are the 64 hex digits `biwa info` prints.
- Every module a place names is pinned by every version, since an offset means nothing without its build.
- Patches do not overlap; an address has at most one hook and at most one takeover, and a symbol at most one takeover; no function is both a hook and a takeover (they have different signatures).
- `entry_size`, `count`, `signed` and `shift` of a jump table: 1, 2 or 4 bytes; at least one entry; false and 0 when left out.
- `runtime` and every list may be left out; the switches are then off and the versions `from-sdk` and `from-cnmt`.

Before lifting, `biwa build` checks the work folder's title ID and build IDs against `versions`, and each place against its module: code addresses in `.text`, a jump table's entries anywhere in the image. A takeover by address is a function entry, so the function it replaces is known even when nothing else leads to it.

## Hooks

- Hook code is C or C++ compiled into the game executable. It sees the same `BiwaCpu` and guest memory as lifted code, and the runtime's interface for ports: calling guest functions, logging, the platform.
- A takeover has the signature of a lifted function (`void (BiwaCpu *restrict, uint64_t ret)`) and takes its arguments from the registers by the AArch64 calling convention; helpers give typed access.
- A mid-function hook runs before the instruction at its address and may change registers and memory; the instruction then runs as usual.
- Takeovers and hooks run in the host's default FP environment (round to nearest, no flush to zero), whatever the guest's `FPCR` says; the guest's comes back when they return ([04](04-cpu-recompiler.md)).

## What to learn about a game first

Answered by `biwa extract`, `biwa info`, `biwa lift --explain` and the first traced runs, and written down in the port's notes:

- Modules: which `subsdk*` exist, their sizes and build IDs; whether the game loads NROs through `nn::ro`, and how many.
- Whether it uses C++ exceptions, `setjmp` / `longjmp`, or fibers ([04](04-cpu-recompiler.md)).
- NVN API version, texture formats (ASTC or not), how many shaders it compiles.
- Movies: codec, and whether they go through the hardware decoder or a library inside the game ([08](08-audio-input-media.md)).
- Audio: renderer revision and effects; Opus through `hwopus` or the game's own decoder.
- DLC: how add-on content is listed and mounted.
- The required system version, and which services it opens.

## Milestones

The same ladder for every port. Each step ends with something visible on a Windows machine with the game.

| # | Milestone | Done when |
|---|---|---|
| G0 | Inventory | `biwa extract` on base + update + DLC succeeds; `biwa info` lists the modules, sizes, build IDs, NPDM values |
| G1 | Lifted | The game executable builds from the port and every ExeFS module; functions found, coverage and build time reported |
| G2 | SDK starts | `rtld` relocates, the SDK initialises, `nnMain` runs; the trace shows the SVC sequence until the first stop |
| G3 | Services | RomFS mounted, settings, time, applet, account and HID answered; the game reaches NVN initialisation |
| G4 | First frame | NVN device, queue and window up; a cleared frame presented in Biwa's window |
| G5 | Title screen | Textures, buffers, shaders, draws; the title screen renders; sound starts |
| G6 | Menus | Navigation with a controller and the keyboard; save data created; music and sound effects |
| G7 | Gameplay | NROs, if any, load (interpreted, then lifted after a rebuild); a play session of a few minutes without a stop |
| G8 | Everything | Movies, DLC, every offline mode checked once |
| G9 | Fast | Full frame rate on mid-range hardware; all pipelines compiled before play; a 30-minute session without a stop |

## Open questions

- The profile's format: JSON (already a dependency) or TOML (easier to edit by hand, a new dependency).
- How stable the hook interface must be: ports pin the Biwa version they build with, so changes can break them only when they move.
- Save data: start fresh, or import from the console with a `biwa save import` command.
