# NVN: the ABI Biwa keeps

Biwa replaces NVN at its API ([06](../design/06-gpu-nvn-vulkan.md)). The game still allocates every
NVN object, passes them by pointer, copies some of them, and later hands their handles to compiled
shaders. This note fixes what Biwa keeps of that contract, so that the runtime, the shader
recompiler ([07](../design/07-shaders.md)) and the tests agree. Where a value is Biwa's choice
pending confirmation from games, it says so.

## Calls

- Every NVN function the game gets (`nvnBootstrapLoader`, then `nvnDeviceGetProcAddress`) is the
  guest address of a 4-byte slot in a runtime-owned guest page of code, which dispatch maps to a
  host adapter. A name has one slot for the whole run; a name Biwa does not implement still gets
  one, and calling it stops with `[nvn] <name> is not implemented`.
- The slot page is R-X static memory (`svcQueryMemory` reports it so), not code memory: `rtld`
  takes every block of code memory for a module of the game's. Its words are `RET`s, never run.
- Adapters follow AAPCS64: integer and pointer arguments in `x0`–`x7`, then 8-byte stack slots;
  `float` and `double` arguments in `v0`–`v7`; results in `x0` or `v0`. 32-bit results are written
  zero-extended. `NVNboolean` is an `int`.
- Adapters run in the host's default FP environment (`HostFp`): the guest's `FPCR` never reaches
  the host's graphics driver.
- `nvnBootstrapLoader` is a takeover in every port (the runtime's own, `biwa_nvn_bootstrap_loader`):
  it gives the slot of any name, as `nvnDeviceGetProcAddress(NULL, name)` does.

## The SDK's graphics memory

Before NVN, a game gives NVIDIA's driver its memory and allocators; the SDK then opens `nvdrv` with
that memory as transfer memory. Biwa's NVN needs none of it, so the runtime takes these over in
every port, as it does `nvnBootstrapLoader`, and they do nothing; no `nvdrv` session is opened:

| Function | Symbol | Runtime |
|---|---|---|
| `nv::InitializeGraphics(void* memory, size_t size)` | `_ZN2nv18InitializeGraphicsEPvm` | `biwa_nv_initialize_graphics` |
| `nv::FinalizeGraphics()` | `_ZN2nv16FinalizeGraphicsEv` | `biwa_nv_finalize_graphics` |
| `nv::SetGraphicsAllocator(allocate, free, reallocate, void* user)` | `_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_` | `biwa_nv_set_graphics_allocator` |
| `nv::SetGraphicsDevtoolsAllocator(...)`, the same parameters | `_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_` | `biwa_nv_set_graphics_devtools_allocator` |

The allocators are `void* (*)(size_t size, size_t alignment, void* user)`, `void (*)(void* memory,
void* user)` and `void* (*)(void* memory, size_t size, void* user)`. The symbols are mangled from
these declarations and not yet checked against a game's SDK module: a game that exports them
under other names, or in another namespace, runs the SDK's own code and stops at `nvdrv`.

`nn::vi::SetLayerCrop(Layer*, int x, int y, int width, int height)`
(`_ZN2nn2vi12SetLayerCropEPNS0_5LayerEiiii`) is taken over too (`biwa_vi_set_layer_crop`). The SDK's
own puts the rectangle in the layer's native window (Android's `NATIVE_WINDOW_SET_CROP`), where
NVIDIA's driver finds it when it presents; it never reaches a service.

## Objects

Sizes are NVN's published object sizes, or smaller where a game's own SDK allocates less (an older
SDK's objects can be smaller than a newer header's); Biwa never writes past them. They are checked
against each game's allocations as its traces show: writing past what the game allocated
overwrites its stack.

| Object | Size | Biwa keeps in it |
|---|---|---|
| `NVNdeviceBuilder`, `NVNqueueBuilder`, `NVNmemoryPoolBuilder`, `NVNbufferBuilder`, `NVNwindowBuilder` | 0x40 | its settings |
| `NVNtextureBuilder` | 0x80 | its settings |
| `NVNsamplerBuilder` | 0x40 (0x60 in newer SDKs; a retail game's own SDK allocates 0x40) | its settings |
| `NVNtextureView` | 0x10 (0x28 in newer SDKs; a retail game's own SDK allocates 0x10) | its settings, and which of them are set |
| `NVNblendState`, `NVNdepthStencilState`, `NVNvertexStreamState` | 0x8 | its settings |
| `NVNcolorState`, `NVNchannelMaskState`, `NVNpolygonState`, `NVNvertexAttribState` | 0x4 | its settings |
| `NVNmultisampleState` | 0x18 | its settings |
| `NVNdevice` 0x3000, `NVNqueue` 0x2000, `NVNmemoryPool` 0x100, `NVNbuffer` 0x30, `NVNtexture` 0xC0, `NVNsampler` 0x30, `NVNtexturePool` 0x20, `NVNsamplerPool` 0x20, `NVNwindow` 0x180, `NVNcommandBuffer` 0xA0, `NVNsync` 0x40, `NVNprogram` 0xC0 | | its table entry (below) |

- **Builders and state objects** hold only plain data, in Biwa's own layout inside their size:
  integers, and guest addresses the game gave (a device, a pool, its storage). No host pointer and
  no table entry, so the game may copy them, keep them on its stack or drop them without
  finalising, as NVN allows.
- **Initialised objects** start with an 8-byte header: `"BNV"` and the object's kind in the first
  word, its entry in the runtime's table of that kind in the second. Each kind has its own table
  (device, queue, memory pool, buffer, texture, sampler, texture pool, sampler pool, window, command
  buffer, sync, program). `Finalize` frees the entry and clears the header; a call with an object
  whose header does not name a live entry of the right kind stops (`[nvn] <function>: <address> is
  not an initialized <object>`).

## Memory and addresses

- A memory pool's storage is the game's memory, and its GPU address is the storage's guest address,
  so GPU addresses are unique (an interval map turns one into pool and offset). A buffer's address
  is its pool's address plus its offset; `nvnBufferMap` and `nvnMemoryPoolMap` give the storage's
  guest address. `nvnBufferFlushMappedRange` and `InvalidateMappedRange` (`buffer, offset, size`),
  for CPU-cached pools, have nothing to do; a flush only says that the game wrote there.
- A pool's flags say how the CPU reaches it, `CPU_NO_ACCESS` (1), `CPU_UNCACHED` (2) or `CPU_CACHED`
  (4), and how the GPU does, `GPU_NO_ACCESS` (8), `GPU_UNCACHED` (0x10) or `GPU_CACHED` (0x20);
  `SHADER_CODE` (0x40), `COMPRESSIBLE` (0x80) and others follow. A retail game fills a model's or a
  texture file's memory first, then makes it a `CPU_NO_ACCESS` pool (0x21, or 0x61 with shaders):
  every texture its opening samples is in one, and none changes after its first upload.
- Render targets and textures the GPU writes or reads often are `VkImage`s in `DEVICE_LOCAL` memory;
  their guest storage is read back only where the game reads what the GPU wrote.
- A texture's storage size is its block-linear size, as the GPU lays it out: rows of GOBs (64 bytes
  by 8 rows) stacked into blocks of 1 to 16 GOBs. Level 0's block height is the packaged texture
  layout's (its first byte, log2 GOBs) or the largest halving of 16 that the rows more than half
  fill; each smaller level fits its own from level 0's. A level is whole blocks; layers are whole
  blocks of level 0 apart; the total is a multiple of 0x200. A retail game's texture packages place
  their single-level textures exactly these sizes apart. Within a GOB, rows go in pairs, each row in
  16-byte quarters, its 32-byte halves 256 bytes apart; a compressed format's rows are rows of its
  blocks. `src/gpu/include/biwa/gpu/block_linear.h` lays textures out and untiles them by these
  rules.

## Handles

- `NVNtextureHandle` is `(sampler_id << 20) | texture_id`: the texture ID in the low 20 bits, the
  sampler ID above, as compiled shaders decode it; `nvnDeviceGetTextureHandle` gives it.
- A texture registered in a texture pool is what shaders see of it through its view, as registered:
  the view's levels and layers, its target (2D, 2D array, cube, cube array; others stop) and its
  swizzle (`NVNtextureSwizzle` `ZERO` = 0, `ONE` = 1, `R` to `A` = 2 to 5): the view's, else the
  texture's own (`nvnTextureBuilderSetSwizzle`, read back by `nvnTextureBuilderGetSwizzle` and
  `nvnTextureGetSwizzle`; the identity if never set), as a view's other settings replace the
  texture's (Biwa's reading). A font atlas of one channel is sampled as (1, 1, 1, R) that way. A
  view in another format stops, as do render targets with a view that selects part of a texture or
  swizzles; rendering into a texture ignores its own swizzle. A sampler
  registered is its settings as registered: `NVNminFilter` `NEAREST` 0, `LINEAR` 1, then
  `{NEAREST,LINEAR}_MIPMAP_NEAREST` 2–3 and `_MIPMAP_LINEAR` 4–5; `NVNmagFilter` 0–1; `NVNwrapMode`
  `REPEAT` 1, `CLAMP_TO_BORDER` 5, `MIRRORED_REPEAT` 6, `CLAMP_TO_EDGE` 7 (GL's `CLAMP` 0 and the
  mirrored clamps 2–4 stop, as do depth comparison and reduction); from the SDK's enums.
- `nvnCommandBufferBindTexture(s)` binds a handle at a stage's index: the descriptors the command
  buffer's texture and sampler pools hold for its IDs as the call is recorded. The pools are the
  queue's state when the commands run, and a retail game binds textures in command buffers that set
  no pools, which it calls from others that do: a command buffer that set no pool reads the one set
  last by any command buffer, while it is the only pool of its kind (else it stops).
- A compiled shader names a bound texture by its handle's offset in the driver's constant buffer
  of bound textures. Every offset a retail game's shaders use is 0x20 + 8n, n up to 27: Biwa takes
  the handle bound at index n to be at 0x20 + 8n (from the shaders alone; to be confirmed against
  the game's first textured draw).
- A texture flagged `LINEAR` (0x10) is pitch, not block-linear: rows of blocks `nvnTextureBuilderSetStride`
  bytes apart, its storage size the stride times its rows (aligned as other textures). Biwa takes it
  for one level of a 2D texture whose stride holds a row and is a multiple of the 32 bytes the device
  reports as `LINEAR_TEXTURE_STRIDE_ALIGNMENT`; others stop, as do textures flagged
  `LINEAR_RENDER_TARGET` (0x40). A retail game makes one: 1024 × 2048 `R8`, stride 0x400,
  flagged `LINEAR | IMAGE`. `nvnTextureWriteTexels` writes into its rows.
- `NVNcommandHandle` names a recorded command list in the runtime; the game may submit it many
  times and from other command buffers (`nvnCommandBufferCallCommands`).

## What recording copies and keeps

Recorded commands copy the caller's memory at record time where NVN does, so the game may change
or reuse that memory once the call returns: `nvnCommandBufferUpdateUniformBuffer`'s data,
`nvnCommandBufferCallCommands`' and `nvnCommandBufferCopyCommands`' handle lists, clear colours,
and the arrays of pointers calls take (render targets, viewports, scissors). Pool memory a
command names (vertex, index and uniform buffers, copies) is read when the command runs.

Recording also resolves what a call names, once: an `NVNtexture` to the runtime's texture, a GPU
address to its pool and offset, a command handle to its list (`biwa/gpu/commands.h`). A list
holds them by reference count, so a texture, pool or command buffer the game finalises after
recording and before submitting lives on until the last list that names it is gone; nothing in
a list points into the game's NVN objects. A name that resolves to nothing stops the call that
gives it (`[nvn] <function>: ... which no memory pool holds`, `... is not a recorded command list`).

## Windows

A game's window starts in `vi` (docs/design/05): the application's layer (appletOE's
`CreateManagedDisplayLayer`), opened with `OpenLayer` into a native window, which the game gives
`nvnWindowBuilderSetNativeWindow`. The native window is the parcel Horizon's vi writes (from yuzu's
and Ryujinx's, pending confirmation from a game): data size 0x28 at 0x10, objects 4 bytes at 0x38;
the data a flat binder object (`s32` type 2, `u32` flags 0, `u64` binder, `u64` cookie 0, the
service `"dispdrv"`, padding), the objects its offset, 0. 0x3C bytes in all. Biwa's binder IDs are
the layers' IDs. `NVNwindowBuilder` in Biwa's layout: the device at 0x0, the texture count at 0x8,
the array of `NVNtexture` pointers at 0x10, the native window at 0x18, the present interval at 0x20
(1 after `SetDefaults`); a window has 1 to 8 textures. `nvnWindowAcquireTexture` returns
`NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS` = 0 (pending confirmation). Biwa's NVN draws the window itself and never transacts on the binder; a game that
does stops (`vi: binder <n>: transaction <code> (TransactParcel) is not implemented`).

## Programs

A program holds the game's own shaders, translated, or Biwa's own (`src/gpu/shaders/`), which test
programs name in `NVNshaderData`'s control: `"BIWASHDR"`, then the stage (`u32`, 0 vertex, 1
fragment) and the shader (`u32`: 1, the triangle with corners (-1, -1), (1, -1), (-1, 1); 2, the
colour in the uniform buffer at fragment index 0). `nvnProgramSetShaders` and
`nvnProgramSetShadersExt` with any other control data translate the game's vertex and fragment
shaders together (`biwa::shader::TranslateProgram`, docs/design/07-shaders.md) into the program;
what the recompiler cannot translate stops there, and so do other stages. Every generic attribute
the vertex stage reads is taken as a float one, which the draw's vertex attributes must give it; a
draw whose attributes are integers (R8UI, RG8UI, RGBA8UI, R32UI to RGBA32UI: a retail game's), or that has no attribute
at a location the stage reads (which then reads (0, 0, 0, 1), as a retail game's shaders read
locations its draws leave without one), runs the program with its vertex stage translated again for
them, from copies of both stages' code kept for it. The
vertex stage converts the depth it writes from OpenGL's range to Vulkan's when the program's device
is in `NVN_DEPTH_MODE_NEAR_IS_MINUS_W` (0, the default), and not in `NEAR_IS_ZERO` (1).
Each stage reads its compiler's constants as constant buffer 1, which Biwa binds itself; a stage
reading any other constant buffer (the game's uniform buffers, whose slots are not known yet)
stops.

A retail game sets its shaders with `nvnProgramSetShadersExt`, whose `NVNshaderDataExt` is 24
bytes: an `NVNshaderData`, then 8 bytes (0 in that game's). Each stage's data in GPU memory is 0x30
bytes (the first word 0x12345678), the Maxwell shader program header (0x50 bytes; bits 10-13 of its
first word the stage: 1 vertex, 5 fragment), then the code. Its control data begins with the word
0x98761234; what Biwa has learned of the control data, and reads (the program header's offset,
the compiler's constants, which the stage reads as constant buffer 1), is in
`docs/notes/nvn-shader-control.md`.

## Draws

`nvnCommandBufferBindVertexAttribState` binds attributes 0 to n-1 (`NVNvertexAttribState` in
Biwa's layout: the format in bits 0-11, the stream in bits 12-16, the offset in bits 17-31; format
0 leaves the attribute off), in R32F, RG32F, RGB32F, RGBA32F, RG16F, RGBA16F, RG8, RGBA8, RG16,
RGBA16, RG16SN, RGBA8SN or RGB10A2SN (R in the low 10 bits: Vulkan's A2B10G10R10), read as
floats, or R8UI, RG8UI, RGBA8UI or R32UI to RGBA32UI, read as unsigned integers, so far: the formats a retail game uses
(a device that does not read one from vertex buffers refuses the draw);
`nvnCommandBufferBindVertexStreamState` binds streams 0 to n-1 (`NVNvertexStreamState`: the stride
at 0x0, the divisor at 0x4: 0 for a vertex each stride, 1 for an instance each; more is not drawn
yet); `nvnCommandBufferBindVertexBuffer` and `BindVertexBuffers` (`NVNbufferRange`: the address,
then the size) bind a stream's buffer. `nvnCommandBufferDrawElements`, `DrawElementsBaseVertex`
and `DrawElementsInstanced` (`mode, type, count, indices, baseVertex, baseInstance, instanceCount`)
draw through 16- or 32-bit indices (8-bit ones fail as the list is submitted), and `DrawArrays` and
`DrawArraysInstanced` (`mode, first, count, baseInstance, instanceCount`) without, the
`NVNdrawPrimitive`s `LINES` 1, `LINE_STRIP` 3, `TRIANGLES` 4, `TRIANGLE_STRIP` 5 and
`TRIANGLE_FAN` 6 (points, line loops, quads, polygons, adjacency and patches stop);
per-instance streams start at the base instance, and shaders see instance IDs from 0 (Vulkan's
instance index less the base instance). `nvnCommandBufferDrawElementsIndirect` (`mode, type,
indices, indirect`) reads its count, instance count, first index, base vertex and base instance
(`NVNdrawElementsIndirectData`, 32 bits each, 20 bytes: a retail game keeps an array of them 0x14
apart) from the buffer at `indirect` as the GPU draws. `nvnCommandBufferDownsample` (`source,
destination`) resolves a multisampled texture into one of the same size, and copies one of one sample a texel.
A texture of target `2D_MULTISAMPLE` (5) or `2D_MULTISAMPLE_ARRAY` (6) has the samples
`nvnTextureBuilderSetSamples` sets (2, 4 or 8; ignored for other targets), laid out in its storage as
texels, 2 x 1, 2 x 2 or 4 x 2 of them a texel as the GPU's surfaces are; Biwa only sizes the storage so.
`nvnCommandBufferSetViewports` and `SetScissors` keep the first viewport and scissor (the others
are for shaders that pick one, not translated yet), a viewport in whole texels;
`nvnCommandBufferSetDepthRange` sets the depth range, as does the first of
`nvnCommandBufferSetDepthRanges` (`first, count, ranges`: each range its near and far depth, two
floats). `nvnCommandBufferSetRenderTargets` takes a
`DEPTH24_STENCIL8` depth target (its view selecting the whole texture), which
`nvnCommandBufferClearDepthStencil` clears (its stencil whole or not at all);
`nvnCommandBufferBindDepthStencilState` sets the depth test, write and function (`NVNdepthFunc`
`NEVER` = 1 … `ALWAYS` = 8, GL's order, from the SDK's enums) and the stencil test with each face's
function (`NVNstencilFunc`, the same order) and fail, depth-fail and depth-pass ops (`NVNstencilOp`
`KEEP` 1, `ZERO` 2, `REPLACE` 3, `INCR` 4, `DECR` 5, `INVERT` 6, `INCR_WRAP` 7, `DECR_WRAP` 8, Vulkan's
order from 1); `nvnCommandBufferSetStencilValueMask`, `SetStencilMask` and `SetStencilRef` set a
face's compare mask, write mask and reference (`NVNface` 1–3); `nvnCommandBufferBindPolygonState`
culls faces (`NVNface` `NONE` 0, `FRONT` 1, `BACK` 2, `FRONT_AND_BACK` 3) with the front face
`NVNfrontFace` (`CW` 0, `CCW` 1) as GL winds it in the lower-left origin's window coordinates,
and offsets filled polygons' depths where its `NVNpolygonOffsetEnable` has `FILL` (4), lines' where
it has `LINE` (2; `POINT` 1 does not matter, as points are not drawn), by what
`nvnCommandBufferSetPolygonOffsetClamp(factor, units, clamp)` sets, GL's polygon offset (Vulkan's
depth bias: units of the depth target's smallest step, which on a device rendering D24S8 as D32FS8
is a float's step at the polygon's depth, not D24's).
`nvnCommandBufferBindColorState` sets the colour targets blended into and the logic op (`NVNlogicOp`
`CLEAR` 0 … `SET` 15, GL's order and Vulkan's; `COPY`, 3, is none), which takes blending's place on
normalized formats, and the alpha test's function (`NVNalphaFunc` `NEVER` 1 … `ALWAYS` 8, which is
none), which compares the first colour output's alpha with `nvnCommandBufferSetAlphaRef`'s;
`nvnCommandBufferBindChannelMaskState` the channels written of each target, and
`nvnCommandBufferBindBlendState` one target's blending: `NVNblendFunc` `ZERO` 1 …
`SRC_ALPHA_SATURATE` 11 and the constant colour's `CONSTANT_COLOR` 0x61 … `ONE_MINUS_CONSTANT_ALPHA`
0x64, with `NVNblendEquation` `ADD` 1, `SUB` 2, `REVERSE_SUB` 3, `MIN` 4, `MAX` 5;
`nvnCommandBufferSetBlendColor` the constant colour. Draws into multisampled targets write the
samples of `nvnCommandBufferSetSampleMask` (bit i, sample i), and with
`nvnCommandBufferBindMultisampleState`'s alpha to coverage as many as the alpha says; their count is
the targets', not the state's. Debug groups and markers (`Push`/`PopDebugGroup`
and `InsertDebugMarker`, static, dynamic or plain) record nothing. Fixed-function state Biwa does not draw with yet
records nothing while it is off and stops when it is on: the second source's blend functions
(0x10–0x13) and advanced blend modes, polygon modes other than fill, coverage to colour, programmable sample
locations, raster samples other than the targets', the depth bounds test, rasterizer discard and conservative
rasterization. `nvnCommandBufferSetDepthClamp` clamps depths to the depth range instead of clipping
at the near and far planes (the device's depthClamp; refused without it).

## Constant buffers (P6.2)

A game's shaders read what NVN's driver keeps for each stage in constant buffer 0. As the shaders
use it (and as the shader recompiler Biwa builds on assumes for NVN):

| Offset | What | |
|---|---|---|
| 0x110 + 16n | vertex storage buffer n: its GPU address (`u64`), its size (`u32`), 0 | from the shaders |
| 0x200, 0x204, 0x208 | a compute dispatch's workgroups' count in x, y and z | x and y from the shaders, which scale them by the workgroup's size; z assumed |
| 0x210 + 16n | compute uniform buffer n, the same | from the shaders, which read the uniform buffers past their constant buffers (uniform buffer 11 seen, at 0x2c0) as global memory through it |
| 0x310 + 16n | compute storage buffer n, the same | from the shaders |
| 0x510 + 16n | fragment storage buffer n, the same | from the shaders |

Biwa keeps that buffer per stage in a pool of its own (0x610 bytes, bound as the shaders'
constant buffer 0). `nvnCommandBufferBindStorageBuffer(s)` (`NVNbufferRange`: address, then size,
8 bytes each) writes a buffer's entry there, ordered with the rest of the commands, and binds the
buffer itself from its address rounded down to 16 bytes, as the shaders' accesses count from
there; a buffer of no bytes writes a zero entry and binds nothing.
`nvnCommandBufferDispatchCompute` writes the workgroups' count there before it dispatches, and
`nvnCommandBufferBindUniformBuffer` for the compute stage writes the buffer's entry too (the
shaders that read it as global memory read it as a storage buffer). A shader that reads constant
buffer 0 anywhere else, uses shared or local memory in a compute stage, or indexes a constant
buffer stops when translated.

Constant buffer 2 holds a stage's bound handles, which shaders name textures and images by
(the recompiler is told it is where bound textures are, and that each handle is its offset):

| Offset | What | |
|---|---|---|
| 0x20 + 8n | the handle of the texture bound at index n (32) | from the shaders (offsets 0x20–0xf8 seen); to be confirmed at a textured draw |
| 0x120 + 8n | the handle of the image bound at index n (8) | a retail game's compute shader loads its images' handles from 0x120–0x148, and queries the size of the first with TXQ through 0x120 (so the handles name texture descriptors too) |

Biwa binds textures and images by index, not through this buffer.

Images: a texture made with `NVN_TEXTURE_FLAGS_IMAGE` (0x4) may be one;
`nvnTexturePoolRegisterImage` registers it by ID as its view sees it, as
`nvnTexturePoolRegisterTexture` does: an ID names one descriptor of the pool, texture or image (a
retail game registers a texture only with `RegisterTexture` and binds its ID as an image).
`nvnDeviceGetImageHandle` gives the ID itself as the handle (Biwa's choice), and
`nvnCommandBufferBindImage(s)` binds the texture the command buffer's texture pool holds for that
ID at the stage's index (handle 0 unbinds); a texture made without the flag is not bound. An
image is its view's base level (a retail game prefilters a cube map's levels through views of
each face from a level to the last, bound as images), a cube's faces a 2D array. A shader that reads a texture whose handle is
an image's (as the game's queries an image's size) reads the image bound at that index.

Constant buffer 1 is the shader's compiler's constants (docs/notes/nvn-shader-control.md); from 3
on, constant buffer 3 + n is the uniform buffer `nvnCommandBufferBindUniformBuffer` binds at
index n of the stage (a retail game's compute shader reads constant buffer 4), up to index 13.
A shader reading constant buffer 2 as data, or one past the uniform buffers, stops.

## Shadow samplers and depth textures

`nvnSamplerBuilderSetCompare(mode, func)`: `NVN_COMPARE_MODE_NONE` = 0,
`COMPARE_R_TO_TEXTURE` = 1; `NVNcompareFunc` `NEVER` = 1 … `ALWAYS` = 8, in Vulkan's order one past
`VkCompareOp` (a retail game's shadow sampler compares LESS, 2, filtering linearly). Such a sampler
serves only shadow samples (TEX.DC and the like). A depth-stencil texture is seen through its depth,
or through its stencil with `nvnTextureViewSetDepthStencilMode(STENCIL)` (1; the game registers
some such views of its DEPTH24_STENCIL8 targets; sampling one stops for now).

## ZCull

ZCull, the GPU's coarse depth culling, is not Biwa's to do: `nvnTextureGetZCullStorageSize` gives
a page (0x1000; a retail game allocates memory of that size for a depth target's data, which 0
would make empty), and `nvnCommandBufferSaveZCullData` and `RestoreZCullData` record nothing.

## Values

Confirmed against NVN:

- `nvnDeviceGetInteger`: descriptor sizes (32 bytes each), reserved texture and sampler
  descriptors (256 each).
- `NVN_FORMAT_R8` = 1, `NVN_FORMAT_R32F` = 10, `NVN_FORMAT_RG8` = 13 (2 bytes a texel), `NVN_FORMAT_RGBA8` = 37,
  `NVN_FORMAT_RGBA32F` = 46 (16 bytes a texel), `NVN_FORMAT_RGBA8_SRGB` = 56, `NVN_FORMAT_RGB565` = 60 (2 bytes a texel: R in
  the low 5 bits, G in the next 6, B in the top 5, Vulkan's B5G6R5; Metal's B5G6R5, packed from
  the low bits up, needs R and B swapped to sample a retail game's RGB565 textures in place, by
  another runtime's finding with the game's heart icons; not yet seen on screen in Biwa's runs),
  `NVN_FORMAT_R11G11B10F` = 63, `NVN_FORMAT_DEPTH24_STENCIL8` = 53,
  `NVN_FORMAT_RGBA_DXT1_SRGB` = 70,
  `NVN_FORMAT_RGTC1_UNORM` = 73, `NVN_FORMAT_RGTC2_SNORM` = 76 (their sizes match a retail game's
  packages); the BC formats in order from `NVN_FORMAT_RGB_DXT1` = 65 to `NVN_FORMAT_BPTC_UFLOAT` = 80:
  `RGB_DXT1`, `RGBA_DXT1`, `RGBA_DXT3`, `RGBA_DXT5` and their `_SRGB` forms (BC1, BC1, BC2, BC3),
  `RGTC1_UNORM`/`_SNORM` (BC4), `RGTC2_UNORM`/`_SNORM` (BC5), `BPTC_UNORM`/`_UNORM_SRGB` (BC7),
  `BPTC_SFLOAT`/`_UFLOAT` (BC6H): 8 bytes a 4 x 4 block for BC1 and BC4, 16 for the others (a retail
  game loads BC5 and BC7 sRGB textures); the ASTC formats from `NVN_FORMAT_RGBA_ASTC_4x4` = 121 to `_12x12` = 134 and their
  `_SRGB` forms from 135 to 148, in the order 4x4, 5x4, 5x5, 6x5, 6x6, 8x5, 8x6, 8x8, 10x5, 10x6,
  10x8, 10x10, 12x10, 12x12: 16 bytes a block of those texels across and down (a retail game makes
  textures in 4x4 and 10x10 sRGB),
  `NVN_TEXTURE_TARGET_2D` = 1,
  `NVN_DEPTH_FUNC_LESS` = 2 (a depth-stencil state's default).

- The other formats of single texels, whose numbers a retail game's own table (from its texture
  containers' formats to NVN's) gives: `NVN_FORMAT_R8SN` = 2, `R16F` = 5, `R16` = 6, `RG8SN` = 14, `RG16F` = 17,
  `RG16` = 18, `RG32F` = 22, `RGBA8SN` = 38, `RGBA16F` = 41, `RGBA16` = 42, `RGB10A2` = 61 (R in the low
  10 bits). The table has more that Biwa stops at, by number, until a game uses them: the integer formats (`R8UI` = 3
  to `RGBA32I` = 48 among them), `RGBA4` = 57, `RGB5A1` = 59, `RGB9E5F` = 64, `DEPTH16` = 50, `DEPTH32F` = 52,
  `DEPTH32F_STENCIL8` = 54, and the BGR orders from 149.

Pending confirmation, each checked against the first game that relies on it:

- The API version: major 53, minor 312, what consoles on that SDK line report. A game checks that
  the major version is its own and the minor version at least its own, so a newer game may need a
  higher minor version or major 55.
- `nvnDeviceGetInteger`'s other values (`NVNdeviceInfo` 2–95): what a retail console answers, as
  measured by calling it for every device info in a retail game — binding counts, alignments,
  limits (`MAX_TEXTURE_POOL_SIZE` 0x100000 and `MAX_SAMPLER_POOL_SIZE` 0x1000, what a texture
  handle's 20-bit texture ID and 12-bit sampler ID can name), queue memory sizes, and 1 for every
  `SUPPORTS_*` hardware feature. `SUPPORTS_DEBUG_LAYER` (90), which that measurement lacks, is 0
  as on a retail console (unmeasured). 96 and 97 are not answered yet.
- `NVNblendState`'s defaults: `ONE`, `ZERO` for colour and alpha, `ADD` for both, no advanced
  mode, `UNCORRELATED` overlap, premultiplied source and normalized destination on (GL's
  defaults); `NVNblendFunc` `ZERO` = 1, `ONE` = 2, `NVNblendEquation` `ADD` = 1 (from the SDK's
  enums).
- `NVNdepthStencilState`'s defaults: depth test off, depth write on, `LESS`, stencil test off,
  `ALWAYS` for both faces, `KEEP` for every op (GL's defaults); `NVNstencilFunc` `ALWAYS` = 8,
  `NVNstencilOp` `KEEP` = 1, `NVNface` `FRONT` = 1, `BACK` = 2, `FRONT_AND_BACK` = 3 (from the
  SDK's enums).
- `NVNpolygonState`'s defaults: no face culled, `CCW` front face (1), `FILL` (2), no polygon
  offset. `NVNmultisampleState`'s: multisampling on, 0 samples, alpha to coverage off with its
  dither on, everything else off or 0 (GL's defaults where GL has the setting).
- `NVNdepthMode`: `NEAR_IS_MINUS_W` = 0 (a device's default), `NEAR_IS_ZERO` = 1, kept per device
  for the draws that will read it.
- `NVNwindowOriginMode`: `LOWER_LEFT` = 0 (a device's default), `UPPER_LEFT` = 1 (pending
  confirmation; a retail game keeps the default), kept per device: a window presents with its
  device's.
- `NVNsamplerBuilder`'s defaults: `NEAREST_MIPMAP_LINEAR` (4) and `LINEAR` (1) filters, `REPEAT`
  (1) for every axis, LOD clamp -1000 to 1000, no bias, no compare with `LEQUAL` (4), a 0 border,
  anisotropy 1, `AVERAGE` reduction, no LOD snap (GL's defaults where GL has the setting); the
  border colour keeps the bits the game gave, whichever of the float, int and uint setters it used.
- `NVNsyncCondition`: `ALL_GPU_COMMANDS_COMPLETE` = 0, `GRAPHICS_WORLD_SPACE_COMPLETE` = 1 (Biwa waits
  for the whole submission for both). `NVNsyncWaitResult`: `ALREADY_SIGNALED` = 0,
  `CONDITION_SATISFIED` = 1, `TIMEOUT_EXPIRED` = 2, `FAILED` = 3.
- `NVNshaderStage`: `VERTEX` = 0, `FRAGMENT` = 1, `COMPUTE` = 5 (others stop);
  `nvnCommandBufferDispatchCompute` takes the workgroups' count in x, y and z; `NVNdrawPrimitive`:
  `TRIANGLES` = 4, as GL's; `NVNindexType`: `UNSIGNED_BYTE` = 0, `UNSIGNED_SHORT` = 1,
  `UNSIGNED_INT` = 2; vertex formats `NVN_FORMAT_R32F` = 0xA, `RG32F` = 0x16, `RGB32F` = 0x22,
  `RGBA32F` = 0x2E (from the SDK's enums). `NVNshaderData`: the code's GPU address (`u64`), then the control's
  address.
- Block-linear sizes of mipmapped, array and 1D textures (computed by the same rules, not yet
  checked against a package that has them). A 3D texture (`NVN_TEXTURE_TARGET_3D` = 2) is one layer
  of its depth's slices, whose blocks also stack GOBs deep: Biwa fits level 0's block depth to the
  slices from 32 (log2 5), as it fits the block height from 16, and each smaller level its own. A
  game sizes such a texture by Biwa's storage size, so the choice need only agree with itself; a
  packaged 3D texture stops until a package that has one shows its block depth. A 3D texture is
  seen only as 3D, as a texture or an image. The packaged layout's other bytes are not read.
- `NVNcounterType` `TIMESTAMP` = 0, `SAMPLES_PASSED` = 1: a report is 16 bytes, the counter's value
  then a timestamp; Biwa writes 0 for both until it counts them. `NVN_COPY_FLAGS_LINEAR_FILTER_BIT`
  = 1 (copies between textures scale and convert as blits), `NVN_COPY_FLAGS_MIRROR_Y_BIT` = 8: a
  retail game copies a texture with flag 8 where, for its other kind of object, it turns the
  region's y into height − y − rows itself and copies with no flags. Shader scratch memory is checked, not
  used: Biwa's shaders spill into their own.
- `NVNcopyRegion`: x, y, z offsets, then width, height, depth, as `int`s; a copy to a buffer packs
  rows (width × 4 bytes for RGBA8) when the game set no row stride.
- `nvnTextureWriteTexels(texture, view, region, data)` and `nvnTextureWriteTexelsStrided(…, rowStride,
  imageStride)`: the CPU writes the region's texels (packed rows and images when a stride is 0) into
  the texture's storage, which Biwa tiles as it lays the texture out; the view (or none) picks the
  level and first layer, and the region's z is a 3D texture's slice or a layer. A retail game fills
  a 3D texture this way, then calls `nvnTextureFlushTexels(texture, view, region)`, which has nothing
  to do in Biwa but be counted (a draw uploads a texture whose storage changed). A texture the GPU has already written keeps the GPU's texels: storage
  written after that is not seen yet.
