// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// NVN as a game reaches it, before any drawing (docs/notes/nvn-abi.md): the SDK's graphics memory
// (nv::SetGraphicsAllocator and its kin), which Biwa takes over and ignores; nvnBootstrapLoader, which
// Biwa takes over, gives nvnDeviceGetProcAddress, which gives every other function, each at one
// address however it is asked for. Builders and state objects are plain data the program copies;
// a device, a queue, a memory pool with a buffer and a texture in it, a sampler, texture and
// sampler pools with them registered, a window, a sync and a command buffer are initialised, read
// back, finalised and (the device) initialised again; recording twice gives two command handles.
// Returns 0 when all is as NVN does it, else the number of the check that failed.

#include "nv.h"
#include "nvn.h"

#define CHECK(number, condition) \
    do {                         \
        if (!(condition)) {      \
            return number;       \
        }                        \
    } while (0)

enum { kPoolSize = 0x10000, kTexturesAt = 0x2000, kTexturePoolAt = 0x4000, kSamplerPoolAt = 0x8000 };
enum { kCommandsAt = 0xC000, kDescriptors = 300, kFirstFreeId = 256 };

static uint8_t pool_memory[kPoolSize] __attribute__((aligned(0x1000)));
static uint8_t control_memory[0x400] __attribute__((aligned(8)));

// Objects the program allocates, as a game does; the large ones static.
static NVNdevice device;
static NVNqueue queue;
static NVNmemoryPool pool;
static NVNbuffer buffer;
static NVNtexture textures[2];
static NVNsampler sampler;
static NVNtexturePool texture_pool;
static NVNsamplerPool sampler_pool;
static NVNwindow window;
static NVNsync sync;
static NVNcommandBuffer commands;

static uint8_t graphics_memory[0x1000] __attribute__((aligned(0x1000)));
static void* Allocate(uint64_t size, uint64_t alignment, void* user) {
    (void)size;
    (void)alignment;
    return user;
}
static void Free(void* memory, void* user) {
    (void)memory;
    (void)user;
}
static void* Reallocate(void* memory, uint64_t size, void* user) {
    (void)size;
    (void)user;
    return memory;
}

static int Bootstrap(void) {
    // The SDK's graphics memory first, as a game sets it up: Biwa takes it over.
    NvSetGraphicsAllocator(Allocate, Free, Reallocate, 0);
    NvSetGraphicsDevtoolsAllocator(Allocate, Free, Reallocate, 0);
    NvInitializeGraphics(graphics_memory, sizeof graphics_memory);
    CHECK(8, nv_ran == 0);

    const PFNNVNDEVICEGETPROCADDRESSPROC get =
        (PFNNVNDEVICEGETPROCADDRESSPROC)(void*)nvnBootstrapLoader("nvnDeviceGetProcAddress");
    CHECK(1, get != 0);
    CHECK(2, (void*)nvnBootstrapLoader("nvnDeviceGetProcAddress") == (void*)get);  // the same each time
    CHECK(3, NvnLoad(get, 0));  // every function, before there is a device
    CHECK(4, (void*)get(0, "nvnDeviceGetProcAddress") == (void*)get);
    CHECK(5, (void*)nvnBootstrapLoader("nvnDeviceInitialize") == (void*)nvnDeviceInitialize);
    // A name Biwa does not implement still has an address (calling it stops: guest.stops).
    const void* const unknown = (void*)get(0, "nvnNoSuchFunction");
    CHECK(6, unknown != 0 && unknown != (void*)nvnDeviceInitialize);
    CHECK(7, (void*)get(&device, "nvnNoSuchFunction") == unknown);
    return 0;
}

static int Device(void) {
    NVNdeviceBuilder builder;
    nvnDeviceBuilderSetDefaults(&builder);
    nvnDeviceBuilderSetFlags(&builder, 5);
    const NVNdeviceBuilder copy = builder;  // plain data
    CHECK(10, nvnDeviceBuilderGetFlags(&copy) == 5);
    CHECK(11, nvnDeviceInitialize(&device, &copy) == 1);
    int value = 0;
    nvnDeviceGetInteger(&device, NVN_DEVICE_INFO_API_MAJOR_VERSION, &value);
    CHECK(12, value == 53);
    nvnDeviceGetInteger(&device, NVN_DEVICE_INFO_API_MINOR_VERSION, &value);
    CHECK(13, value == 312);
    nvnDeviceGetInteger(&device, NVN_DEVICE_INFO_TEXTURE_DESCRIPTOR_SIZE, &value);
    CHECK(14, value == 32);
    nvnDeviceGetInteger(&device, NVN_DEVICE_INFO_RESERVED_TEXTURE_DESCRIPTORS, &value);
    CHECK(15, value == kFirstFreeId);
    CHECK(16, nvnDeviceGetTextureHandle(&device, 300, 7) == ((7ULL << 20) | 300));
    CHECK(17, nvnDeviceGetTextureHandle(&device, 0xFFFFF, 0xFFF) == 0xFFFFFFFFULL);

    NVNqueueBuilder queue_builder;
    nvnQueueBuilderSetDevice(&queue_builder, &device);
    nvnQueueBuilderSetDefaults(&queue_builder);  // keeps the device
    CHECK(18, nvnQueueInitialize(&queue, &queue_builder) == 1);
    CHECK(19, nvnSyncInitialize(&sync, &device) == 1);
    return 0;
}

static int Memory(void) {
    NVNmemoryPoolBuilder builder;
    nvnMemoryPoolBuilderSetDevice(&builder, &device);
    nvnMemoryPoolBuilderSetDefaults(&builder);
    nvnMemoryPoolBuilderSetStorage(&builder, pool_memory, kPoolSize);
    nvnMemoryPoolBuilderSetFlags(&builder, 0x9);
    const NVNmemoryPoolBuilder copy = builder;
    CHECK(20, nvnMemoryPoolBuilderGetMemory(&copy) == pool_memory);
    CHECK(21, nvnMemoryPoolBuilderGetSize(&copy) == kPoolSize && nvnMemoryPoolBuilderGetFlags(&copy) == 0x9);
    CHECK(22, nvnMemoryPoolInitialize(&pool, &copy) == 1);
    CHECK(23, nvnMemoryPoolMap(&pool) == pool_memory);
    CHECK(24, nvnMemoryPoolGetBufferAddress(&pool) == (uint64_t)pool_memory);  // GPU address = guest address
    CHECK(25, nvnMemoryPoolGetSize(&pool) == kPoolSize && nvnMemoryPoolGetFlags(&pool) == 0x9);

    NVNbufferBuilder buffer_builder;
    nvnBufferBuilderSetDevice(&buffer_builder, &device);
    nvnBufferBuilderSetDefaults(&buffer_builder);
    nvnBufferBuilderSetStorage(&buffer_builder, &pool, 0x1000, 0x100);
    CHECK(26, nvnBufferInitialize(&buffer, &buffer_builder) == 1);
    CHECK(27, nvnBufferMap(&buffer) == pool_memory + 0x1000);
    CHECK(28, nvnBufferGetAddress(&buffer) == (uint64_t)pool_memory + 0x1000);
    CHECK(29, nvnBufferGetSize(&buffer) == 0x100);
    return 0;
}

static int Textures(void) {
    NVNtextureBuilder builder;
    nvnTextureBuilderSetDevice(&builder, &device);
    nvnTextureBuilderSetDefaults(&builder);
    nvnTextureBuilderSetTarget(&builder, NVN_TEXTURE_TARGET_2D);
    nvnTextureBuilderSetFormat(&builder, NVN_FORMAT_RGBA8);
    nvnTextureBuilderSetSize2D(&builder, 16, 8);
    CHECK(30, nvnTextureBuilderGetStorageSize(&builder) == 0x200);  // 16 x 8 x 4 bytes
    CHECK(31, nvnTextureBuilderGetStorageAlignment(&builder) == 0x200);
    nvnTextureBuilderSetLevels(&builder, 2);
    CHECK(32, nvnTextureBuilderGetStorageSize(&builder) == 0x400);  // and 8 x 4 x 4, rounded up
    nvnTextureBuilderSetLevels(&builder, 1);
    for (int i = 0; i < 2; ++i) {
        NVNtextureBuilder copy = builder;
        nvnTextureBuilderSetStorage(&copy, &pool, kTexturesAt + (i * 0x200));
        CHECK(33, nvnTextureInitialize(&textures[i], &copy) == 1);
    }
    CHECK(34, nvnTextureGetWidth(&textures[1]) == 16 && nvnTextureGetHeight(&textures[1]) == 8);
    CHECK(35, nvnTextureGetFormat(&textures[0]) == NVN_FORMAT_RGBA8);

    NVNsamplerBuilder sampler_builder;
    nvnSamplerBuilderSetDevice(&sampler_builder, &device);
    nvnSamplerBuilderSetDefaults(&sampler_builder);
    CHECK(36, nvnSamplerInitialize(&sampler, &sampler_builder) == 1);

    CHECK(37, nvnTexturePoolInitialize(&texture_pool, &pool, kTexturePoolAt, kDescriptors) == 1);
    CHECK(38, nvnSamplerPoolInitialize(&sampler_pool, &pool, kSamplerPoolAt, kDescriptors) == 1);
    nvnTexturePoolRegisterTexture(&texture_pool, kFirstFreeId, &textures[0], 0);
    nvnTexturePoolRegisterTexture(&texture_pool, kDescriptors - 1, &textures[1], 0);
    nvnSamplerPoolRegisterSampler(&sampler_pool, kFirstFreeId, &sampler);

    NVNwindowBuilder window_builder;
    NVNtexture* const window_textures[2] = {&textures[0], &textures[1]};
    nvnWindowBuilderSetDevice(&window_builder, &device);
    nvnWindowBuilderSetDefaults(&window_builder);
    nvnWindowBuilderSetTextures(&window_builder, 2, window_textures);
    CHECK(39, nvnWindowInitialize(&window, &window_builder) == 1);
    return 0;
}

static int Commands(void) {
    CHECK(40, nvnCommandBufferInitialize(&commands, &device) == 1);
    nvnCommandBufferAddCommandMemory(&commands, &pool, kCommandsAt, 0x1000);
    nvnCommandBufferAddControlMemory(&commands, control_memory, sizeof control_memory);

    nvnCommandBufferBeginRecording(&commands);
    NVNtexture* const targets[1] = {&textures[0]};
    nvnCommandBufferSetRenderTargets(&commands, 1, targets, 0, 0, 0);
    float color[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    nvnCommandBufferClearColor(&commands, 0, color, 0xF);
    color[0] = 0;  // recorded already: the list keeps its own copy
    uint32_t uniforms[4] = {1, 2, 3, 4};
    nvnCommandBufferUpdateUniformBuffer(&commands, nvnBufferGetAddress(&buffer), 0x100, 0x10, sizeof uniforms,
                                        uniforms);
    uniforms[0] = 0;
    const uint64_t first = nvnCommandBufferEndRecording(&commands);

    nvnCommandBufferBeginRecording(&commands);
    nvnCommandBufferCallCommands(&commands, 1, &first);
    const uint64_t second = nvnCommandBufferEndRecording(&commands);
    CHECK(41, first != 0 && second != 0 && first != second);
    return 0;
}

static int States(void) {
    NVNcolorState color;
    nvnColorStateSetDefaults(&color);
    nvnColorStateSetBlendEnable(&color, 2, 1);
    const NVNcolorState color_copy = color;
    CHECK(50, nvnColorStateGetBlendEnable(&color_copy, 2) == 1 && nvnColorStateGetBlendEnable(&color_copy, 1) == 0);

    NVNchannelMaskState mask;
    nvnChannelMaskStateSetDefaults(&mask);
    nvnChannelMaskStateSetChannelMask(&mask, 1, 1, 0, 1, 0);
    const NVNchannelMaskState mask_copy = mask;
    int r = 0;
    int g = 0;
    int b = 0;
    int a = 0;
    nvnChannelMaskStateGetChannelMask(&mask_copy, 0, &r, &g, &b, &a);
    CHECK(51, r == 1 && g == 1 && b == 1 && a == 1);  // all channels by default
    nvnChannelMaskStateGetChannelMask(&mask_copy, 1, &r, &g, &b, &a);
    CHECK(52, r == 1 && g == 0 && b == 1 && a == 0);

    NVNdepthStencilState depth;
    nvnDepthStencilStateSetDefaults(&depth);
    CHECK(53,
          nvnDepthStencilStateGetDepthTestEnable(&depth) == 0 && nvnDepthStencilStateGetDepthWriteEnable(&depth) == 1);
    CHECK(54, nvnDepthStencilStateGetDepthFunc(&depth) == 2);  // LESS
    nvnDepthStencilStateSetDepthTestEnable(&depth, 1);
    nvnDepthStencilStateSetDepthWriteEnable(&depth, 0);
    nvnDepthStencilStateSetDepthFunc(&depth, 4);
    const NVNdepthStencilState depth_copy = depth;
    CHECK(55, nvnDepthStencilStateGetDepthTestEnable(&depth_copy) == 1);
    CHECK(56, nvnDepthStencilStateGetDepthWriteEnable(&depth_copy) == 0 &&
                  nvnDepthStencilStateGetDepthFunc(&depth_copy) == 4);

    NVNvertexAttribState attribute;
    nvnVertexAttribStateSetDefaults(&attribute);
    nvnVertexAttribStateSetFormat(&attribute, 0x2A, 12);
    nvnVertexAttribStateSetStreamIndex(&attribute, 3);
    const NVNvertexAttribState attribute_copy = attribute;
    int format = 0;
    int64_t offset = 0;
    nvnVertexAttribStateGetFormat(&attribute_copy, &format, &offset);
    CHECK(57, format == 0x2A && offset == 12 && nvnVertexAttribStateGetStreamIndex(&attribute_copy) == 3);

    NVNvertexStreamState stream;
    nvnVertexStreamStateSetDefaults(&stream);
    nvnVertexStreamStateSetStride(&stream, 24);
    nvnVertexStreamStateSetDivisor(&stream, 1);
    const NVNvertexStreamState stream_copy = stream;
    CHECK(58, nvnVertexStreamStateGetStride(&stream_copy) == 24 && nvnVertexStreamStateGetDivisor(&stream_copy) == 1);
    return 0;
}

static int Finalize(void) {
    nvnCommandBufferFinalize(&commands);
    nvnSyncFinalize(&sync);
    nvnWindowFinalize(&window);
    nvnSamplerPoolFinalize(&sampler_pool);
    nvnTexturePoolFinalize(&texture_pool);
    nvnSamplerFinalize(&sampler);
    nvnTextureFinalize(&textures[1]);
    nvnTextureFinalize(&textures[0]);
    nvnBufferFinalize(&buffer);
    nvnMemoryPoolFinalize(&pool);
    nvnQueueFinalize(&queue);
    nvnDeviceFinalize(&device);

    // The device again, at the same address.
    NVNdeviceBuilder builder;
    nvnDeviceBuilderSetDefaults(&builder);
    CHECK(60, nvnDeviceInitialize(&device, &builder) == 1);
    int value = 0;
    nvnDeviceGetInteger(&device, NVN_DEVICE_INFO_API_MAJOR_VERSION, &value);
    CHECK(61, value == 53);
    CHECK(62, nvnCommandBufferInitialize(&commands, &device) == 1);
    nvnCommandBufferBeginRecording(&commands);
    CHECK(63, nvnCommandBufferEndRecording(&commands) != 0);
    nvnCommandBufferFinalize(&commands);
    nvnDeviceFinalize(&device);
    NvFinalizeGraphics();
    CHECK(64, nv_ran == 0);
    return 0;
}

int main(void) {
    int failed = Bootstrap();
    if (failed == 0) {
        failed = Device();
    }
    if (failed == 0) {
        failed = Memory();
    }
    if (failed == 0) {
        failed = Textures();
    }
    if (failed == 0) {
        failed = Commands();
    }
    if (failed == 0) {
        failed = States();
    }
    if (failed == 0) {
        failed = Finalize();
    }
    return failed;
}
