# 07 — Shaders

Switch games ship compiled Maxwell GPU code. Biwa finds each shader the game uses, translates it to SPIR-V with **yuzu's shader recompiler, ported in**, and builds Vulkan pipelines from it, with caches so that later runs compile everything before play.

## What a shader is in NVN

- `nvnProgramSetShaders(program, count, NVNshaderData[])`: each stage gives the GPU address of its code (in a memory pool created for shader code) and a pointer to its control data.
- The code is Maxwell machine code (SM 5.3, Tegra X1). Graphics stages start with the 0x50-byte shader program header (SPH) that yuzu's recompiler reads; compute stages take their workgroup size, shared memory and local memory sizes from the control data.
- Both layouts are confirmed on the first dumped shaders. The control data's layout is not public, so Biwa documents what it learns in `docs/notes/nvn-shader-control.md`.
- Seen in a retail game (`docs/notes/nvn-abi.md`): `nvnProgramSetShadersExt`, 24 bytes a stage; each stage's data is 0x30 bytes, then the SPH, then the code from 0x80, so the code's 32-byte bundles (a scheduling word and three instructions) are aligned from the data's start. `biwa::shader::Translate` takes a stage's bytes in that layout.
- A translation that fails names the stage, the instruction's offset and word, and its opcode, then the recompiler's message: `fragment, at 0x90: 0xf0b8000000070000 (B2R): Translate B2R: …`.

## The ported recompiler

Source: yuzu's `src/shader_recompiler/` at `7ffac53` ([02](02-dependencies.md)), kept under `third_party/yuzu/` with its notices and an `UPSTREAM.md` of every change.

```mermaid
flowchart LR
  E[Environment<br/>code, cbuf values,<br/>texture types] --> F[frontend/maxwell<br/>decode, translate to IR]
  F --> O[ir_opt<br/>passes]
  O --> B[backend/spirv<br/>via sirit]
  P[Profile<br/>device features] --> B
  R[RuntimeInfo<br/>pipeline state] --> B
  B --> SPV[SPIR-V + Info<br/>bindings]
```

- Kept: `frontend/`, `ir_opt/`, `backend/spirv/`, and the headers between them.
- Dropped: the GLSL and GLASM back ends.
- Port changes: `common/settings.h` replaced by a small Biwa config struct; the `common/` headers it uses come along ([02](02-dependencies.md)); Boost containers and fmt kept at first (both allowed), replaced only if that later helps; builds with Clang / MinGW; excluded from Biwa's `-Werror`.

What Biwa supplies, in `src/shader/`:

| Interface | Biwa's implementation |
|---|---|
| `Environment::ReadInstruction` | Reads the code from guest memory at the stage's GPU address (a pool's guest address, [06](06-gpu-nvn-vulkan.md)) |
| `ReadCbufValue` | Reads the bound constant buffer's current contents (bindless texture handles) |
| `ReadTextureType`, `ReadTexturePixelFormat`, `IsTexturePixelFormatInteger` | Look the handle up in the bound texture pool |
| `TextureBoundBuffer` | The driver constant buffer slot that holds bound texture handles ([06](06-gpu-nvn-vulkan.md)) |
| `LocalMemorySize`, `SharedMemorySize`, `WorkgroupSize` | From the SPH, or from compute control data |
| `ReadViewportTransformState`, `HasHLEMacroState`, `GetReplaceConstBuffer` | NVN state / false / none |
| `Profile` | Filled once from the Vulkan device's features and limits |
| `RuntimeInfo` | Per pipeline: previous stage's outputs, vertex attribute types, alpha test, point size, transform feedback |
| `Info` (output) | Constant buffers, storage buffers (global memory found through constant buffers), textures, images → the descriptor layout and per-draw bindings |

So far (P6.2d): shaders are translated when the game sets them, before any texture is bound, so the
bound handles' constant buffer (2, where NVN's driver keeps them; a stand-in, 18, until P6.4) holds
"handles" that are their own offsets; each bound texture is reported by that offset and its binding (after the constant
buffers'), sampled with its handle's sampler. The recompiler asks for the type of a 2D texture it
samples (to tell rectangles apart) and is told 2D; the texture is marked so a draw can check what is
bound there. Bindless textures, separate samplers, depth comparison, texture arrays of descriptors
and images fail as not implemented yet.

Storage buffers (P6.3): the recompiler turns global memory reached through an address in constant
buffer 0 into storage buffers, where NVN's driver keeps each stage's: 16 of 16 bytes (address,
size) from 0x110 (vertex), 0x510 (fragment) or 0x310 (compute), as yuzu reads them. Each is
reported by that offset, with its binding (after the constant buffers') and whether it is written;
the shader reads constant buffer 0 for them too, and any other read of constant buffer 0 (the rest
of the driver's) fails, as does a constant buffer chosen as the shader runs. Compute stages have no
program header: their code starts at an offset the control data gives, with the workgroup size it
gives; local and shared memory, whose sizes are not known yet, fail. A compute stage has fewer
constant buffers than uniform buffers: its shaders read those past them as global memory through
their addresses, which NVN's driver keeps from 0x210 of constant buffer 0 (16 bytes each, as for
storage buffers); the recompiler reports them as storage buffers marked uniform, and a store to one
fails.

Shadow samples (TEX.DC and the like, P6.5) are reported with their texture marked `depth`: a draw
must bind a texture with a depth there, which the sample compares with whatever the sampler says
([06](06-gpu-nvn-vulkan.md)).

Textures in an unsigned integer format (so far a depth-stencil texture's stencil, through a view of
it) are sampled as unsigned integers, and the shader gets their bits as the GPU's registers hold
them: a stage is translated with the handles of such textures (`StageCode::integer_textures`), which
the recompiler is told are integer, and declares those as images of unsigned integers, its samples,
gathers and fetches of them bitcast to the floats the IR expects (a change to yuzu's back end,
third_party/yuzu/UPSTREAM.md); a depth comparison with one fails. A program is first translated
sampling every texture as floats; a draw or dispatch that binds a stencil gets a variant translated
again for it ([06](06-gpu-nvn-vulkan.md)), as one with integer vertex attributes does.

Vulkan has no alpha test, so a draw with one gets a variant whose fragment stage ends with it
(`StageCode::alpha_test`: the function and the reference, both constants of the shader). Both are in
the variant's key (`gpu::ProgramVariant`), in the translation's in `cache/shaders.bin`, and in the
pipeline's in `cache/pipelines.bin` through the variant's SPIR-V, so shaders with and without a test,
or with different ones, never stand for each other. A reference that changes every frame would
translate every frame: the reference would then have to be given at the draw instead.

Images (P6.4): a bound image is named, like a bound texture, by its handle's offset in constant
buffer 2 (NVN keeps images' from 0x120), whether the instruction names the offset or a register
loaded from there, and reported with its binding (after the textures'), its type and whether it is
written. Only stores without a format of the shader's own (SUST.P, in the bound image's format) are
handled: the recompiler is told the image is not in an integer format, and the GPU checks that of
what is bound. Typed accesses and loads (which need a format, or a device that reads without one)
fail; so does a shader reading constant buffer 2 as data (the rt's check).

The profile asks for no float controls the device does not have: a stage keeps denormals, signed
zeros, infinities and NaNs only where the device's float controls allow it (none by default, so the
device's own behaviour). The rest of the profile is fixed: among it, 64-bit integers are kept as
they are (a retail game's shaders convert floats to them and pack register pairs into them), so the
device needs `shaderInt64`; the console's instance IDs, which count from 0 whatever the draw's
first instance, are Vulkan's instance index less the base instance, so the device needs
`shaderDrawParameters`; storage buffers in vertex and fragment stages ask for
`vertexPipelineStoresAndAtomics` and `fragmentStoresAndAtomics` even where they are only read, and the
functions 64-bit loads, atomics and stores of bytes go through for `variablePointersStorageBuffer`,
each enabled where the device has it; discarded fragments are demoted
(`shaderDemoteToHelperInvocation`, which every Vulkan 1.3 device has); and the warp is read through the subgroup (votes, ballots, lane masks
and shuffles, which the device must have in fragment and compute stages), which may be wider than the console's 32
threads (the recompiler takes each 32-thread part of it as a warp) but where it is narrower (a
software device of 4 or 8) a vote or shuffle sees fewer threads than on the console.

The compiler's constants (constant buffer 1, part of the shader's own data) come with the stage's
code, and the recompiler reads them while translating where it needs them then: the jump tables of
indirect branches (BRX), which NVN's compiler writes for switches.

## Recognising shaders

1. **At run time, always.** A program is translated when the game sets its shaders (`nvnProgramSetShaders`), through the translation cache: its key hashes each stage's code and constants (up to the end of its constants, as its control data gives them) with everything else the translation depends on, and a program found there is not translated again. The first draw that uses a (shaders, state) combination makes its pipeline, waiting for it (no skipped draws), from shaders compiled since they were set (5).
2. **Shader records.** While translating, the Environment logs every value it handed out: instruction words, constant buffer values, texture types and formats. Code plus log is a *shader record*, enough to translate the shader again offline with the same result (yuzu's disk cache keeps the same information). Records go to `<work>/shaders/records/`.
3. **Pipeline record.** Every pipeline the device makes is recorded in `<work>/cache/pipelines.bin`, with what makes it: its program's shape (each stage's SPIR-V and the descriptors its layout has, shared by every program with the same; a shape's pipelines are kept by it, not by the program) and its key (the colour targets' and depth target's formats, the vertex input, the blends, the channels written of each target, the logic op, depth clamp and the primitive).
4. **Ahead of the draws.** When the device starts, it makes every recorded shape and gives every recorded pipeline, in the order the game first used them, to worker threads (half the host's hardware threads), which make them through the `VkPipelineCache` while the game boots and loads; a draw whose pipeline a worker is still making waits for it, and one the record does not have is made as the draw needs it and recorded. A scene seen for the first time draws with tens of new ones (a retail game: 65 in one frame, 32 ms each), so a submission is recorded through with the draws whose pipelines are missing left out, the workers and the submitting thread make those side by side, before any of the record's, and the submission is recorded again with all of them. Nothing is skipped, so a run's frames are the same cold or warm. The window's title tells how many are made until all are ("preparing shaders 1200 of 2264"), and `--stats` how many were made ahead and for draws, and how long draws waited. Still to come: translating from shader records before the game starts (`biwa shaders build`), so that what the record names never waits on the game setting its shaders.
5. **Stages compiled ahead.** What the record cannot name, the first visit to a place, waits for the driver to compile shaders (a retail game: 70 to 190 ms for a pipeline, almost all of it that). So when the game sets a program's shaders, which is while it loads, the workers begin to compile them (`Device::MakeAhead`): a vertex stage and a fragment stage as libraries (`VK_EXT_graphics_pipeline_library`), which need none of the state that only a draw tells, or a compute program's pipeline. A draw then links its pipeline from the two and the libraries of its vertex input and its targets, which hold no shader, without the driver compiling anything; stages no worker has begun yet are made as it needs them, first. They come after all that the record names, the last set first, and take no more than half the workers, so that others are there for what a draw waits for. A program with recorded pipelines is left out (its shaders are compiled), and one never drawn with is not recorded. Linked pipelines may run a little slower on the GPU than ones made whole, so they are used in the run that first needs them only: the next makes them whole, from the record, ahead of the draws. Pipelines are made whole too where the device does not link quickly, and for a variant of a program (above), whose shaders only a draw tells. `gpu_test` draws with both kinds and compares the texels.
6. **Offline discovery (optional, per game).** A port's profile may name a plugin that finds shader containers in the RomFS (some games keep them inside their own archive formats) to warm the caches before the first play. Correctness never depends on it: run-time capture finds everything that is drawn.

## Caches

| File | Key | Invalidated by |
|---|---|---|
| `shaders/records/<hash>.bin` (not yet) | Code hash + logged values | Never (it is input) |
| `cache/shaders.bin`: each program's stages, translated (SPIR-V and the resources each reads) | SHA-256 of the translator's ID (Biwa's version, a hash of every source the translation is built from: `src/shader`, the ported recompiler, the dependencies' pins; the file's format), the stages' code and constants, the vertex stage's inputs, the depth mode and the device's float controls | Any change to those sources: a file of another translator is started again. A record damaged (a run stopped while writing it) ends what is read: the file is written again with the records before it |
| `cache/pipelines.bin`: the shapes and pipelines the device made, in the order it made them | Biwa's version, the device's vendor and device IDs, its depth format and float controls, and the features Biwa enables of it (the formats in keys, and what the SPIR-V uses, are the device's). Not the driver: a new one makes the same pipelines ahead of the draws, where Vulkan's own cache has nothing for it | Another Biwa or GPU, or a feature gained or lost: started again. A record the device cannot use (a pipeline of a shape it does not have) is dropped, and the file written again without it |
| `cache/pipeline_cache.bin`: Vulkan's pipeline cache, which every pipeline is made through | Biwa's version, the device's vendor and device IDs, the driver's version, Vulkan's pipeline cache UUID and the device's and driver's UUIDs (and Vulkan's own header inside) | A Biwa, driver or GPU of another version: the file is not given to the driver, and is written again. Written when the device ends, and before the process ends any other way (the game ending, the window closed, a stop) |

All of these are made from the game, so they stay in the work folder and are never committed or shared. Deleting `<work>/cache` makes the next run a cold one.

## Tests

- Synthetic Maxwell programs, encoded by a small test-only encoder for the instructions each test needs, translated, checked with `spirv-val`, then run on lavapipe and checked pixel by pixel.
- Each change to the ported recompiler re-runs that suite; a record's SPIR-V must stay identical unless the change is meant to alter it.
- Shader records from real games stay on the machine that made them; a local check re-translates them all and reports failures and changes.

## Open questions

- NVN's compute control data layout and the code start offset, from the first dumps.
- Whether to bring in later fixes made in yuzu's successors.
