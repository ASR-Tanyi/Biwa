# 06 — GPU: NVN on Vulkan

Games draw through NVN, the Switch's native graphics API. Biwa replaces NVN at its API: every NVN function the game calls is a host function that records the work and replays it on Vulkan 1.3. No GPU command stream is emulated.

## Entry: `nvnBootstrapLoader`

- The game gets every NVN function from `nvnBootstrapLoader("nvnDeviceGetProcAddress")` and then `nvnDeviceGetProcAddress(device, name)`. Biwa takes over `nvnBootstrapLoader` (found by symbol in the game's modules; a core takeover, in every port).
- The game calls the pointers it receives from recompiled code, so each NVN function gets a **guest thunk address**: a 4-byte slot in a runtime-owned guest page that dispatch maps to a host adapter. The page is R-X static memory, not code memory, since `rtld` takes every block of code memory for one of the game's modules.
- An adapter reads the arguments from the CPU state (`x0`–`x7`, `v0`–`v7`, stack) according to the function's C signature, calls the typed host implementation, and writes the result back. Adapters are generated at compile time from each host implementation's own signature, so the table that names them cannot disagree with what they take.
- A name with no implementation still gets a slot; calling it stops with `[nvn] <name> is not implemented`, the caller and a backtrace.
- The SDK's graphics memory functions (`nv::InitializeGraphics`, `nv::SetGraphicsAllocator` and their kin), with which a game gives NVIDIA's driver memory before NVN, are core takeovers too, and do nothing: no `nvdrv` session is opened ([the ABI note](../notes/nvn-abi.md) lists their symbols).
- `nvnDeviceGetInteger` reports the API version the game's SDK expects: the ABI note's values for now, later read from the game's `sdk` module version (listed in the profile).

NVN's types and object sizes must match the game's, because the game allocates NVN objects itself. Biwa declares its own, written from what games call: the sizes are in the ABI note, and the guest tests declare the functions they call (`tests/guest/nvn.h`).

The ABI note, [`docs/notes/nvn-abi.md`](../notes/nvn-abi.md), fixes the ABI Biwa keeps with the game and with the ported shader recompiler:

- Object sizes and layouts. Objects the game may copy or abandon without finalising (state objects, builders, many descriptors) hold only plain data: no host pointers that would dangle or leak.
- Texture and sampler handles as compiled shaders decode them (texture ID in the low 20 bits, sampler ID above), returned by `nvnDeviceGetTextureHandle` and friends.
- The driver constant buffer each stage reads (bound textures, storage buffer addresses), kept per stage by Biwa with NVN's layout, so the recompiler's constant buffer reads find what they expect.
- Which recorded calls copy the caller's memory at record time (uniform buffer updates, inline data) rather than at submit.

## Objects

| NVN | Biwa | Vulkan |
|---|---|---|
| Device | Device, capabilities, handles | `VkDevice` |
| Queue | Submission, fences | `VkQueue`, timeline semaphore |
| MemoryPool | Range of guest memory + flags | Imported `VkDeviceMemory`, or a mirrored allocation |
| Buffer | Pool range | `VkBuffer` over the pool's memory |
| Texture, TextureView | Description + pool range (block-linear) | `VkImage` + `VkImageView`, kept by the texture cache |
| Sampler | Parameters | `VkSampler` (custom border colours) |
| TexturePool, SamplerPool | Descriptor tables in guest memory | Read when binding |
| Program | Shader stages (code address + control data) | Translated per pipeline ([07](07-shaders.md)) |
| State objects (blend, depth-stencil, polygon, multisample, channel mask, colour, vertex attribute / stream) | Plain structs the game owns, written by Biwa's setters | Dynamic state, or part of the pipeline key |
| CommandBuffer | Host command list | Translated into `VkCommandBuffer` at submit |
| Sync | Fence | Timeline semaphore value |
| Window | Game's textures + presentation | Swapchain, blit to present |

## Memory pools and GPU addresses

- A pool's storage is guest memory the game allocated. Where it lives on the host GPU depends on the pool's flags and use:
  - Pools the CPU writes often (uniforms, dynamic vertices, staging): imported with `VK_EXT_external_memory_host`, so the CPU and GPU see the same bytes, or mirrored where that extension is missing.
  - Render targets and textures the GPU writes or samples heavily: device-local memory, which a discrete GPU reads far faster than host memory over PCIe. The guest's bytes are uploaded when the guest wrote them and read back only when the guest reads data the GPU wrote.
  - Pages the guest writes in mirrored or device-local pools are tracked ([05](05-runtime-os.md)) and uploaded before each submit; `nvnMemoryPoolFlushMappedRange` marks ranges explicitly.
- A pool's GPU address is its guest address. GPU addresses are then unique and an interval map turns any GPU address into (pool, offset), which buffers, vertex streams, constant buffers and global memory accesses in shaders need.
- What is done so far: every pool a submission names gets a host-visible buffer of its size (`biwa/gpu/device.h`), into which the pool's bytes are copied whole before the submission; the ranges the GPU writes (uniform updates, copies to buffers) are copied back to the game's memory once the submission is known to be done (`nvnSyncWait`, `nvnQueueFinish`, or the next submission), and nothing else, so what the game wrote meanwhile stays. Render targets are images in device-local memory, made at their first use; their contents never leave the GPU except through copies. Write tracking and imported memory come with games whose pools are large.

## Textures

- NVN textures use the Tegra block-linear layout; Vulkan images are opaque. A texture cache keeps a `VkImage` per (pool range, format, size, layout) and:
  - uploads, de-swizzling block-linear to linear, when the guest wrote the range (`nvnTextureWriteTexels`, CPU writes, `CopyBufferToTexture`);
  - downloads only when the guest reads data the GPU wrote.
- Formats: a table from NVN formats to `VkFormat`. BC1–7 are native on desktop GPUs. Most desktop GPUs do not support ASTC, so ASTC textures are decoded on the GPU by a compute shader when the device lacks it.
- De-swizzling (yuzu's `textures/decoders.cpp`) and the ASTC compute decoder (`host_shaders/astc_decoder.comp`) are ported from yuzu at the same source commit as the shader recompiler; both are GPL-2.0-or-later. Biwa's own GLSL (`src/gpu/shaders/`: test shaders now, blits and ASTC later) is compiled to SPIR-V with glslang by the `biwa_shaders` target into `src/gpu/src/shaders.inc`, which is kept in the repository with each source's SHA-256, so builds need no glslang; `gpu_test` fails when a source no longer matches its SPIR-V, and runs `spirv-val` on it.

## Commands

- `nvnCommandBuffer*` calls append to a host command list. Biwa does not write the game's command memory, but it counts consumption the way NVN does and calls the game's out-of-memory callback at the same moments, so the game's bookkeeping stays right.
- `nvnCommandBufferEndRecording` returns a handle naming the recorded list; the game may submit it many times.
- `nvnQueueSubmitCommands` translates the lists into Vulkan command buffers:
  - Draws (arrays, elements, instanced, indirect), compute dispatches, copies, clears, barriers, queries and timestamps, transform feedback, conditional rendering.
  - Render targets: dynamic rendering, so no render pass objects.
  - State: as much as possible as dynamic state (`VK_EXT_extended_dynamic_state` 1–3, `VK_EXT_vertex_input_dynamic_state`), so the pipeline key holds only shaders and what must be static.
  - Textures and samplers for each draw: the handles the shaders read from constant buffers are looked up in the texture and sampler pools, and written with push descriptors.
- What is done so far (`src/gpu/src/submit.cpp`, `program.cpp`): render targets, with a depth-stencil target (D24S8, or D32FS8 where the device does not render to D24S8; drawn to, cleared, sampled through its depth, and copied to another depth-stencil texture unscaled (a blit between two copies depth and stencil), not yet cleared as a texture or copied to a buffer), colour and depth-stencil clears of whole targets (the scissor does not apply yet, nor do clears of some channels), uniform buffer updates, copies of textures to buffers, barriers, calls of other lists, and triangle draws, of vertices in order or through 16- or 32-bit indices: programs of Biwa's own shaders or of translated ones ([07](07-shaders.md)), uniform buffers bound per stage and index and a translated program's own constants (push descriptors), the vertex attributes the vertex shader reads from vertex buffers per stream, the viewport (with a depth range) and scissor (dynamic state), and a pipeline per program, set of colour target formats and vertex input, with the depth test, write and compare, the stencil test (each face's compare, ops, compare and write masks and reference), culling, the front face and the blend constants as dynamic state (Vulkan 1.3), and blending per colour target in the pipeline (Vulkan's factors and operations; a target whose format the device does not blend is refused). Textures are sampled through views (levels, layers, 2D/array/cube/3D type, swizzle) with samplers (filters, wrap, LOD range, bias, and a border colour where a coordinate clamps to the border: Vulkan's transparent black, opaque black and opaque white so far, others refused until custom border colours), bound per stage and index (BindTexture), each a combined image sampler in the program's push descriptors; where a program samples an index with nothing bound it reads zeros (a texture of one zero texel, seen as the shader's type: a retail game's compute shader samples textures it never binds, on a path its uniforms leave unused), except a shadow sample, which is refused. A texture's texels start out in its storage, block-linear in a pool ([block_linear.h](../../src/gpu/include/biwa/gpu/block_linear.h)): a draw sampling it untiles every level and layer through a staging buffer, again only when the storage's bytes changed (a hash of them). Once the GPU writes a texture (drawing, clearing or blitting into it) its texels are the GPU's: its storage is no longer uploaded, so a texture rendered and then sampled is sampled as rendered. A linear texture (`TextureStorage::pitch`: one level, one layer, rows of blocks a pitch apart) is uploaded as its rows are, the copy reading rows of the pitch. A 3D texture (`TextureDesc::depth` slices, one layer, block-linear with a block depth per level) is seen only through a 3D view, sampled or stored to; it is not drawn to, cleared, blitted or copied yet. A depth-stencil texture is sampled through its depth alone (a view of the stencil fails), in the DEPTH_STENCIL_READ_ONLY layout; its texels are the GPU's from the start (never uploaded). A shadow sample (`StageTexture::depth`) needs a depth texture and a sampler that compares (`SamplerDesc::compare`), and a sampler that compares serves only shadow samples. BC1–BC7 textures are sampled where the device has textureCompressionBC; ASTC textures (every 2D block size, linear or sRGB) are decoded to RGBA8 as their storage is uploaded (yuzu's decoder: desktop GPUs do not sample ASTC; a device that has textureCompressionASTC_LDR could take the blocks as they are, which is not done yet), so they are uploaded again only when their storage changes, as other textures are; samplers filter anisotropically as far as the device does (samplerAnisotropy), else not, and wrap mirrored and clamped to the edge where the device has samplerMirrorClampToEdge (else such a sampler is refused). Storage buffers are bound per stage and index (BindStorageBuffer, at the device's storage alignment) and read and written by translated stages; what a draw or dispatch may write is copied back to the game's memory once the submission is done, and a barrier makes it visible to every later command (after a dispatch, and when rendering ends after draws that wrote; draws in one rendering do not see each other's writes). Compute programs (a translated compute stage) are bound like others and run by Dispatch, outside rendering; a translated stage may read a uniform buffer bound at an index as a storage buffer (`StageStorage::uniform`, at the device's storage alignment), as a game's compute shaders read the uniform buffers past their constant buffers. Images are bound per stage and index (BindImage): one level of a texture made to be one (`TextureDesc::storage`), its view's base level (the console's surface instructions take no level, so a view of several levels is an image of its first), with a cube or cube array view seen as a 2D array of its faces, which has STORAGE usage only where the device stores to its format (VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT; not sRGB or BC formats, for example), as a storage image of no swizzle; translated stages store to them in the image's own format, which needs `shaderStorageImageWriteWithoutFormat`. Such a texture is kept in the GENERAL layout whenever shaders use it, sampled or stored to (so one dispatch can sample one level and store to another), and is the GPU's, every level and layer, once a shader stores to it; the barrier after storage writes covers images too. A translated stage may also read an image bound at an index as a texture (`StageTexture::image`: the image's view, with a sampler of the defaults), as a game's shader queries an image's size through its handle. The device needs `shaderImageGatherExtended` (translated shaders declare it), gives its float controls for translating shaders to it, and enables `uniformBufferStandardLayout` (translated shaders read uniform buffers as arrays of words) and `robustBufferAccess` (a draw reading past its buffers reads zeros or bytes of their pools: vertex buffers are bound to the end of their pools, as lavapipe leaks an allocation per draw from vertex buffers bound with sizes). The viewport is used as the game gives it: with NVN's lower-left origin, normalised device coordinates land on the same rows of memory as in Vulkan, so the flip the origin needs comes with translated shaders, and a triangle NVN winds counter-clockwise (GL's window coordinates) is clockwise in Vulkan's framebuffer coordinates: `SetCullState`'s front face is NVN's, given to Vulkan reversed. Rendering begins at the first clear or draw after `SetRenderTargets` and ends before the next transfer or barrier; each image's layout is tracked from submission to submission and changed with synchronization2 barriers, and an image written by a transfer or rendering gets one even when its layout stays, so that the write follows what came before. The state commands set (render targets, program, uniform buffers, viewport, depth range, scissor, depth, stencil, cull and blend state, vertex attributes, streams and buffers) lasts from list to list and from submission to submission, as the GPU's does. One submission runs at a time: the next waits for it first. A submission the device refuses (`Errc::kUnsupported` for what it cannot do yet) runs nothing and keeps none of the state it set; NVN stops the game with the reason.
- NVN conventions: window origin lower-left (a flipped viewport), depth range −1..1 (`VK_EXT_depth_clip_control`).
- Bound textures: NVN's driver places bound texture handles in a driver-owned constant buffer that compiled shaders read. Biwa keeps that buffer per stage with the same layout. Its exact slot and layout are confirmed from the first dumped shaders.

## Synchronisation and presentation

- Each submission signals the device's timeline semaphore with its number. `nvnQueueFenceSync` gives the sync the queue's last submission number; `nvnSyncWait` waits for that value on the CPU (without the NVN lock, so other threads go on), as does `nvnQueueFinish` for the queue's last submission; `nvnQueueWaitSync` will make the next submission wait on it.
- `nvnQueuePresentTexture` blits the game's texture into a swapchain image (FIFO, 60 Hz), letterboxed to 16:9. Borderless full screen on F11.
- What is done so far: a window is the game's textures (2 or more), which `nvnWindowAcquireTexture` gives in turn, its sync fenced on what the device runs then (the texture's last presentation among it); `nvnQueueWaitSync` has nothing to make the GPU wait for, as one queue runs in order. Presenting is headless: `nvnQueuePresentTexture` copies the texture, after what was submitted before, into the device's last frame (`gpu::Device::Present`, `LastFrame`), which tests read back, and then signals the display's vsync event (`vi`). The native window from `vi` is kept and not used. The swapchain, and a vsync at the display's rate when nothing is presented, come with the Windows window.
- The discrete GPU is chosen explicitly, and the game executable exports `NvOptimusEnablement = 1` (and `AmdPowerXpressRequestHighPerformance`).

## Vulkan requirements

The device (`biwa/gpu/device.h`) is a discrete GPU if the machine has one, else an integrated one, else any other (lavapipe in the tests). The Vulkan loader is opened through volk when NVN first needs the GPU, not when the executable starts, so a game runs up to that point on a machine without Vulkan and then stops saying why (`no Vulkan 1.3 device: ...`). Each device loads its own table of device functions. What the device must have: Vulkan 1.3 with dynamic rendering, synchronization2 and timeline semaphores, and `VK_KHR_push_descriptor`. Later, as the features that need them arrive: `VK_EXT_extended_dynamic_state2` / `3` (as far as available), `VK_EXT_vertex_input_dynamic_state`, `VK_EXT_depth_clip_control`, `VK_EXT_custom_border_color`, `VK_EXT_transform_feedback`, `VK_EXT_conditional_rendering`, `VK_EXT_provoking_vertex`, `VK_EXT_index_type_uint8`, and `VK_EXT_external_memory_host` (optional). A device without what is required is passed over, and when none is left the error names what each lacked.

## Threads

The first version translates on the thread that submits. A dedicated GPU thread comes when profiles show submission costs frame time.

## Tests

Headless image tests on Mesa lavapipe: test code calls Biwa's NVN implementation directly (no guest), draws small synthetic scenes, and compares the result with reference images kept in the repository. Every new NVN function gets one.

Before anything is drawn, `guest.nvn` calls NVN as a game does, through the bootstrap takeover, lifted and on the interpreter, natively and under Wine; `tests/rt/nvn_test.cpp` checks the adapters' arguments and results, the slots, the objects' headers and what recording copies.

## Open questions

- The bound-texture constant buffer's slot and layout.
- ASTC decoding is only needed by games that use ASTC; it can wait for the first one.
- Resolution scaling: a non-goal for the first playable version.
