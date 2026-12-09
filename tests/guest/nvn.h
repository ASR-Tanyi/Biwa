// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The NVN the guest test programs call, declared from docs/notes/nvn-abi.md: objects of NVN's sizes,
// which the program allocates, and the functions it gets from nvnBootstrapLoader and
// nvnDeviceGetProcAddress, as a game gets them.

#ifndef BIWA_TESTS_GUEST_NVN_H
#define BIWA_TESTS_GUEST_NVN_H

#include <stdint.h>

#define NVN_OBJECT(name, size)      \
    typedef struct name {           \
        uint64_t bytes[(size) / 8]; \
    } name
NVN_OBJECT(NVNdeviceBuilder, 0x40);
NVN_OBJECT(NVNqueueBuilder, 0x40);
NVN_OBJECT(NVNmemoryPoolBuilder, 0x40);
NVN_OBJECT(NVNbufferBuilder, 0x40);
NVN_OBJECT(NVNwindowBuilder, 0x40);
NVN_OBJECT(NVNtextureBuilder, 0x80);
NVN_OBJECT(NVNsamplerBuilder, 0x60);
NVN_OBJECT(NVNdevice, 0x3000);
NVN_OBJECT(NVNqueue, 0x2000);
NVN_OBJECT(NVNmemoryPool, 0x100);
NVN_OBJECT(NVNbuffer, 0x30);
NVN_OBJECT(NVNtexture, 0xC0);
NVN_OBJECT(NVNsampler, 0x60);
NVN_OBJECT(NVNtexturePool, 0x20);
NVN_OBJECT(NVNsamplerPool, 0x20);
NVN_OBJECT(NVNwindow, 0x180);
NVN_OBJECT(NVNcommandBuffer, 0xA0);
NVN_OBJECT(NVNsync, 0x40);
NVN_OBJECT(NVNprogram, 0xC0);
NVN_OBJECT(NVNdepthStencilState, 0x8);
NVN_OBJECT(NVNvertexStreamState, 0x8);
typedef struct NVNcolorState {
    uint32_t bits;
} NVNcolorState;
typedef struct NVNchannelMaskState {
    uint32_t bits;
} NVNchannelMaskState;
typedef struct NVNvertexAttribState {
    uint32_t bits;
} NVNvertexAttribState;
#undef NVN_OBJECT
typedef struct NVNcopyRegion {
    int xoffset;
    int yoffset;
    int zoffset;
    int width;
    int height;
    int depth;
} NVNcopyRegion;
typedef struct NVNshaderData {
    uint64_t data;        // the code's GPU address
    const void* control;  // the control data (for Biwa's own shaders, a BiwaShaderControl)
} NVNshaderData;
// A game's compiled shader (docs/notes/nvn-shader-control.md): its data in GPU memory, 0x30 bytes,
// the program header, the code from 0x80 and the compiler's constants after it; its control data,
// of which Biwa reads these words.
enum {
    NVN_SHADER_HEADER_OFFSET = 0x30,
    NVN_SHADER_CODE_OFFSET = 0x80,
    NVN_SHADER_CONTROL_SIZE = 0x880,
    NVN_SHADER_CONTROL_MAGIC = 0x98761234,
    NVN_SHADER_CONTROL_CONSTANTS_BEGIN = 0x700,
    NVN_SHADER_CONTROL_CONSTANTS_END = 0x704,
    NVN_SHADER_CONTROL_HEADER_OFFSET = 0x708,
};
// What names one of Biwa's own shaders (docs/notes/nvn-abi.md), in NVNshaderData's control.
typedef struct BiwaShaderControl {
    char magic[8];  // "BIWASHDR"
    uint32_t stage;
    uint32_t shader;  // 1: the corner triangle (vertex), 2: the uniform colour (fragment)
} BiwaShaderControl;
#define BIWA_SHADER_MAGIC {'B', 'I', 'W', 'A', 'S', 'H', 'D', 'R'}

enum { NVN_FORMAT_RGBA8 = 37, NVN_TEXTURE_TARGET_2D = 1 };
enum { NVN_SYNC_CONDITION_ALL_GPU_COMMANDS_COMPLETE = 0 };
enum { NVN_SHADER_STAGE_VERTEX = 0, NVN_SHADER_STAGE_FRAGMENT = 1 };
enum { NVN_SHADER_STAGE_VERTEX_BIT = 1, NVN_SHADER_STAGE_FRAGMENT_BIT = 2 };
enum { NVN_DRAW_PRIMITIVE_TRIANGLES = 4 };
enum { NVN_INDEX_TYPE_UNSIGNED_SHORT = 1, NVN_FORMAT_RG32F = 0x16, NVN_FORMAT_DEPTH24_STENCIL8 = 53 };
enum { NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS = 0 };
enum {
    NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED = 0,
    NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED = 1,
    NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED = 2,
};
#define NVN_WAIT_TIMEOUT_MAXIMUM 0xFFFFFFFFFFFFFFFFULL
enum {
    NVN_DEVICE_INFO_API_MAJOR_VERSION = 0,
    NVN_DEVICE_INFO_API_MINOR_VERSION = 1,
    NVN_DEVICE_INFO_TEXTURE_DESCRIPTOR_SIZE = 15,
    NVN_DEVICE_INFO_RESERVED_TEXTURE_DESCRIPTORS = 17,
};

typedef void (*NVNgenericFuncPtr)(void);
typedef NVNgenericFuncPtr (*PFNNVNDEVICEGETPROCADDRESSPROC)(const NVNdevice* device, const char* name);

// Every function the tests call: its name, result and parameters.
#define NVN_FUNCTIONS(X)                                                                                  \
    X(nvnDeviceBuilderSetDefaults, void, (NVNdeviceBuilder*))                                             \
    X(nvnDeviceBuilderSetFlags, void, (NVNdeviceBuilder*, int))                                           \
    X(nvnDeviceBuilderGetFlags, int, (const NVNdeviceBuilder*))                                           \
    X(nvnDeviceInitialize, int, (NVNdevice*, const NVNdeviceBuilder*))                                    \
    X(nvnDeviceFinalize, void, (NVNdevice*))                                                              \
    X(nvnDeviceGetInteger, void, (const NVNdevice*, int, int*))                                           \
    X(nvnDeviceGetTextureHandle, uint64_t, (const NVNdevice*, int, int))                                  \
    X(nvnQueueBuilderSetDevice, void, (NVNqueueBuilder*, NVNdevice*))                                     \
    X(nvnQueueBuilderSetDefaults, void, (NVNqueueBuilder*))                                               \
    X(nvnQueueInitialize, int, (NVNqueue*, const NVNqueueBuilder*))                                       \
    X(nvnQueueFinalize, void, (NVNqueue*))                                                                \
    X(nvnQueueSubmitCommands, void, (NVNqueue*, int, const uint64_t*))                                    \
    X(nvnQueueFlush, void, (NVNqueue*))                                                                   \
    X(nvnQueueFinish, void, (NVNqueue*))                                                                  \
    X(nvnQueueFenceSync, void, (NVNqueue*, NVNsync*, int, int))                                           \
    X(nvnQueueWaitSync, void, (NVNqueue*, const NVNsync*))                                                \
    X(nvnQueuePresentTexture, void, (NVNqueue*, NVNwindow*, int))                                         \
    X(nvnSyncInitialize, int, (NVNsync*, NVNdevice*))                                                     \
    X(nvnSyncFinalize, void, (NVNsync*))                                                                  \
    X(nvnSyncWait, int, (const NVNsync*, uint64_t))                                                       \
    X(nvnMemoryPoolBuilderSetDevice, void, (NVNmemoryPoolBuilder*, NVNdevice*))                           \
    X(nvnMemoryPoolBuilderSetDefaults, void, (NVNmemoryPoolBuilder*))                                     \
    X(nvnMemoryPoolBuilderSetStorage, void, (NVNmemoryPoolBuilder*, void*, uint64_t))                     \
    X(nvnMemoryPoolBuilderSetFlags, void, (NVNmemoryPoolBuilder*, int))                                   \
    X(nvnMemoryPoolBuilderGetFlags, int, (const NVNmemoryPoolBuilder*))                                   \
    X(nvnMemoryPoolBuilderGetMemory, void*, (const NVNmemoryPoolBuilder*))                                \
    X(nvnMemoryPoolBuilderGetSize, uint64_t, (const NVNmemoryPoolBuilder*))                               \
    X(nvnMemoryPoolInitialize, int, (NVNmemoryPool*, const NVNmemoryPoolBuilder*))                        \
    X(nvnMemoryPoolFinalize, void, (NVNmemoryPool*))                                                      \
    X(nvnMemoryPoolMap, void*, (const NVNmemoryPool*))                                                    \
    X(nvnMemoryPoolGetBufferAddress, uint64_t, (const NVNmemoryPool*))                                    \
    X(nvnMemoryPoolGetSize, uint64_t, (const NVNmemoryPool*))                                             \
    X(nvnMemoryPoolGetFlags, int, (const NVNmemoryPool*))                                                 \
    X(nvnBufferBuilderSetDevice, void, (NVNbufferBuilder*, NVNdevice*))                                   \
    X(nvnBufferBuilderSetDefaults, void, (NVNbufferBuilder*))                                             \
    X(nvnBufferBuilderSetStorage, void, (NVNbufferBuilder*, NVNmemoryPool*, int64_t, uint64_t))           \
    X(nvnBufferInitialize, int, (NVNbuffer*, const NVNbufferBuilder*))                                    \
    X(nvnBufferFinalize, void, (NVNbuffer*))                                                              \
    X(nvnBufferMap, void*, (const NVNbuffer*))                                                            \
    X(nvnBufferGetAddress, uint64_t, (const NVNbuffer*))                                                  \
    X(nvnBufferGetSize, uint64_t, (const NVNbuffer*))                                                     \
    X(nvnTextureBuilderSetDevice, void, (NVNtextureBuilder*, NVNdevice*))                                 \
    X(nvnTextureBuilderSetDefaults, void, (NVNtextureBuilder*))                                           \
    X(nvnTextureBuilderSetTarget, void, (NVNtextureBuilder*, int))                                        \
    X(nvnTextureBuilderSetFormat, void, (NVNtextureBuilder*, int))                                        \
    X(nvnTextureBuilderSetSize2D, void, (NVNtextureBuilder*, int, int))                                   \
    X(nvnTextureBuilderSetLevels, void, (NVNtextureBuilder*, int))                                        \
    X(nvnTextureBuilderSetStorage, void, (NVNtextureBuilder*, NVNmemoryPool*, int64_t))                   \
    X(nvnTextureBuilderGetStorageSize, uint64_t, (const NVNtextureBuilder*))                              \
    X(nvnTextureBuilderGetStorageAlignment, uint64_t, (const NVNtextureBuilder*))                         \
    X(nvnTextureInitialize, int, (NVNtexture*, const NVNtextureBuilder*))                                 \
    X(nvnTextureFinalize, void, (NVNtexture*))                                                            \
    X(nvnTextureGetWidth, int, (const NVNtexture*))                                                       \
    X(nvnTextureGetHeight, int, (const NVNtexture*))                                                      \
    X(nvnTextureGetFormat, int, (const NVNtexture*))                                                      \
    X(nvnSamplerBuilderSetDevice, void, (NVNsamplerBuilder*, NVNdevice*))                                 \
    X(nvnSamplerBuilderSetDefaults, void, (NVNsamplerBuilder*))                                           \
    X(nvnSamplerBuilderSetMinMagFilter, void, (NVNsamplerBuilder*, int, int))                             \
    X(nvnSamplerInitialize, int, (NVNsampler*, const NVNsamplerBuilder*))                                 \
    X(nvnSamplerFinalize, void, (NVNsampler*))                                                            \
    X(nvnTexturePoolInitialize, int, (NVNtexturePool*, NVNmemoryPool*, int64_t, int))                     \
    X(nvnTexturePoolFinalize, void, (NVNtexturePool*))                                                    \
    X(nvnTexturePoolRegisterTexture, void, (NVNtexturePool*, int, const NVNtexture*, const void*))        \
    X(nvnSamplerPoolInitialize, int, (NVNsamplerPool*, NVNmemoryPool*, int64_t, int))                     \
    X(nvnSamplerPoolFinalize, void, (NVNsamplerPool*))                                                    \
    X(nvnSamplerPoolRegisterSampler, void, (NVNsamplerPool*, int, const NVNsampler*))                     \
    X(nvnWindowBuilderSetDevice, void, (NVNwindowBuilder*, NVNdevice*))                                   \
    X(nvnWindowBuilderSetDefaults, void, (NVNwindowBuilder*))                                             \
    X(nvnWindowBuilderSetTextures, void, (NVNwindowBuilder*, int, NVNtexture* const*))                    \
    X(nvnWindowBuilderSetNativeWindow, void, (NVNwindowBuilder*, void*))                                  \
    X(nvnWindowBuilderSetPresentInterval, void, (NVNwindowBuilder*, int))                                 \
    X(nvnWindowInitialize, int, (NVNwindow*, const NVNwindowBuilder*))                                    \
    X(nvnWindowFinalize, void, (NVNwindow*))                                                              \
    X(nvnWindowAcquireTexture, int, (NVNwindow*, NVNsync*, int*))                                         \
    X(nvnProgramInitialize, int, (NVNprogram*, NVNdevice*))                                               \
    X(nvnProgramFinalize, void, (NVNprogram*))                                                            \
    X(nvnProgramSetShaders, int, (NVNprogram*, int, const NVNshaderData*))                                \
    X(nvnCommandBufferInitialize, int, (NVNcommandBuffer*, NVNdevice*))                                   \
    X(nvnCommandBufferFinalize, void, (NVNcommandBuffer*))                                                \
    X(nvnCommandBufferAddCommandMemory, void, (NVNcommandBuffer*, NVNmemoryPool*, int64_t, uint64_t))     \
    X(nvnCommandBufferAddControlMemory, void, (NVNcommandBuffer*, void*, uint64_t))                       \
    X(nvnCommandBufferBeginRecording, void, (NVNcommandBuffer*))                                          \
    X(nvnCommandBufferEndRecording, uint64_t, (NVNcommandBuffer*))                                        \
    X(nvnCommandBufferSetRenderTargets, void,                                                             \
      (NVNcommandBuffer*, int, NVNtexture* const*, const void* const*, NVNtexture*, const void*))         \
    X(nvnCommandBufferClearColor, void, (NVNcommandBuffer*, int, const float*, int))                      \
    X(nvnCommandBufferClearDepthStencil, void, (NVNcommandBuffer*, float, int, int, int))                 \
    X(nvnCommandBufferUpdateUniformBuffer, void,                                                          \
      (NVNcommandBuffer*, uint64_t, uint64_t, int64_t, uint64_t, const void*))                            \
    X(nvnCommandBufferCallCommands, void, (NVNcommandBuffer*, int, const uint64_t*))                      \
    X(nvnCommandBufferCopyTextureToBuffer, void,                                                          \
      (NVNcommandBuffer*, const NVNtexture*, const void*, const NVNcopyRegion*, uint64_t, int))           \
    X(nvnCommandBufferBarrier, void, (NVNcommandBuffer*, int))                                            \
    X(nvnCommandBufferBindProgram, void, (NVNcommandBuffer*, const NVNprogram*, int))                     \
    X(nvnCommandBufferBindUniformBuffer, void, (NVNcommandBuffer*, int, int, uint64_t, uint64_t))         \
    X(nvnCommandBufferSetViewport, void, (NVNcommandBuffer*, int, int, int, int))                         \
    X(nvnCommandBufferSetScissor, void, (NVNcommandBuffer*, int, int, int, int))                          \
    X(nvnCommandBufferDrawArrays, void, (NVNcommandBuffer*, int, int, int))                               \
    X(nvnCommandBufferDrawElementsBaseVertex, void, (NVNcommandBuffer*, int, int, int, uint64_t, int))    \
    X(nvnCommandBufferSetTexturePool, void, (NVNcommandBuffer*, const NVNtexturePool*))                   \
    X(nvnCommandBufferSetSamplerPool, void, (NVNcommandBuffer*, const NVNsamplerPool*))                   \
    X(nvnCommandBufferBindTexture, void, (NVNcommandBuffer*, int, int, uint64_t))                         \
    X(nvnCommandBufferBindVertexAttribState, void, (NVNcommandBuffer*, int, const NVNvertexAttribState*)) \
    X(nvnCommandBufferBindVertexStreamState, void, (NVNcommandBuffer*, int, const NVNvertexStreamState*)) \
    X(nvnCommandBufferBindVertexBuffer, void, (NVNcommandBuffer*, int, uint64_t, uint64_t))               \
    X(nvnCommandBufferSetViewports, void, (NVNcommandBuffer*, int, int, const float*))                    \
    X(nvnCommandBufferSetScissors, void, (NVNcommandBuffer*, int, int, const int*))                       \
    X(nvnCommandBufferSetDepthRange, void, (NVNcommandBuffer*, float, float))                             \
    X(nvnCommandBufferBindColorState, void, (NVNcommandBuffer*, const NVNcolorState*))                    \
    X(nvnCommandBufferBindChannelMaskState, void, (NVNcommandBuffer*, const NVNchannelMaskState*))        \
    X(nvnCommandBufferBindDepthStencilState, void, (NVNcommandBuffer*, const NVNdepthStencilState*))      \
    X(nvnColorStateSetDefaults, void, (NVNcolorState*))                                                   \
    X(nvnColorStateSetBlendEnable, void, (NVNcolorState*, int, int))                                      \
    X(nvnColorStateGetBlendEnable, int, (const NVNcolorState*, int))                                      \
    X(nvnChannelMaskStateSetDefaults, void, (NVNchannelMaskState*))                                       \
    X(nvnChannelMaskStateSetChannelMask, void, (NVNchannelMaskState*, int, int, int, int, int))           \
    X(nvnChannelMaskStateGetChannelMask, void, (const NVNchannelMaskState*, int, int*, int*, int*, int*)) \
    X(nvnDepthStencilStateSetDefaults, void, (NVNdepthStencilState*))                                     \
    X(nvnDepthStencilStateSetDepthTestEnable, void, (NVNdepthStencilState*, int))                         \
    X(nvnDepthStencilStateGetDepthTestEnable, int, (const NVNdepthStencilState*))                         \
    X(nvnDepthStencilStateSetDepthWriteEnable, void, (NVNdepthStencilState*, int))                        \
    X(nvnDepthStencilStateGetDepthWriteEnable, int, (const NVNdepthStencilState*))                        \
    X(nvnDepthStencilStateSetDepthFunc, void, (NVNdepthStencilState*, int))                               \
    X(nvnDepthStencilStateGetDepthFunc, int, (const NVNdepthStencilState*))                               \
    X(nvnVertexAttribStateSetDefaults, void, (NVNvertexAttribState*))                                     \
    X(nvnVertexAttribStateSetFormat, void, (NVNvertexAttribState*, int, int64_t))                         \
    X(nvnVertexAttribStateGetFormat, void, (const NVNvertexAttribState*, int*, int64_t*))                 \
    X(nvnVertexAttribStateSetStreamIndex, void, (NVNvertexAttribState*, int))                             \
    X(nvnVertexAttribStateGetStreamIndex, int, (const NVNvertexAttribState*))                             \
    X(nvnVertexStreamStateSetDefaults, void, (NVNvertexStreamState*))                                     \
    X(nvnVertexStreamStateSetStride, void, (NVNvertexStreamState*, int64_t))                              \
    X(nvnVertexStreamStateGetStride, int64_t, (const NVNvertexStreamState*))                              \
    X(nvnVertexStreamStateSetDivisor, void, (NVNvertexStreamState*, int))                                 \
    X(nvnVertexStreamStateGetDivisor, int, (const NVNvertexStreamState*))

// The SDK's bootstrap loader, exported by the program as a game's SDK module exports it. Biwa takes
// it over (the runtime's takeover of nvnBootstrapLoader), lifted and on the interpreter, so this
// body never runs; were it to, it would give no functions.
NVNgenericFuncPtr nvnBootstrapLoader(const char* name);
__attribute__((noinline)) NVNgenericFuncPtr nvnBootstrapLoader(const char* name) {
    NVNgenericFuncPtr none = 0;
    __asm__ volatile("" : "+r"(none) : "r"(name) : "memory");  // nothing the compiler may assume of it
    return none;
}

#define NVN_POINTER(name, result, parameters) static result(*name) parameters;
NVN_FUNCTIONS(NVN_POINTER)
#undef NVN_POINTER

// Gets every function above through `get`; 0 when one is missing.
static inline int NvnLoad(PFNNVNDEVICEGETPROCADDRESSPROC get, const NVNdevice* device) {
    int all = 1;
#define NVN_LOAD(name, result, parameters)                  \
    name = (result(*) parameters)(void*)get(device, #name); \
    all &= name != 0;
    NVN_FUNCTIONS(NVN_LOAD)
#undef NVN_LOAD
    return all;
}

#endif  // BIWA_TESTS_GUEST_NVN_H
