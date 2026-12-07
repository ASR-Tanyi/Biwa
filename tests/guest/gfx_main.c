// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// NVN on the GPU as a game drives it, with the guest's FPCR rounding toward zero with flush-to-zero
// throughout: render targets cleared and read back exactly with nvnCommandBufferCopyTextureToBuffer
// into a memory pool; two command handles in one submission, one calling a list through a handle
// array the program then overwrites, with a uniform update whose data the program also overwrites
// after recording, and one rendering to a texture finalised after recording and before submitting;
// nvnQueueFenceSync and nvnSyncWait, then nvnQueueFinish, before reading what the GPU wrote; pool
// memory the GPU did not write left as the program wrote it; a triangle drawn with Biwa's test
// shaders in the colour of a uniform buffer; then, after the SDK's graphics memory (taken over), a
// window as a game sets one up through vi and NVN, two frames acquired, rendered, presented and
// waited for on the display's vsync event, each frame checked as presented. The program's FPCR is its own again
// after every call. Returns 0 when all is as NVN does it, else the number of the check that failed.
// Without a Vulkan device the game stops ("no Vulkan 1.3 device"), and the test is skipped.

#include "nv.h"
#include "nvn.h"
#include "vi.h"

#define CHECK(number, condition) \
    do {                         \
        if (!(condition)) {      \
            return number;       \
        }                        \
    } while (0)

enum { kPoolSize = 0x10000, kA = 0x0, kB = 0x400, kC = 0x800, kD = 0x1000, kE = 0x1400, kF = 0x1800 };
enum { kUniforms = 0x2000, kColor = 0x2100, kTimedOut = 0xEA01 };
enum { kReadA = 0x4000, kReadC = 0x5000, kReadB = 0x6000, kReadD = 0x7000, kCommands = 0xC000 };
// RGBA8 texels as little-endian words: red in the low byte.
static const uint32_t kRed = 0xFF0000FFu;
static const uint32_t kBlue = 0xFFFF0000u;
static const uint32_t kYellow = 0xFF00FFFFu;
static const uint32_t kGreen = 0xFF00FF00u;
static const uint32_t kMagenta = 0xFFFF00FFu;
static const uint64_t kGuestFpcr = (3u << 22) | (1u << 24);  // round toward zero, flush to zero

static uint8_t pool_memory[kPoolSize] __attribute__((aligned(0x1000)));
static uint8_t control_memory[0x400] __attribute__((aligned(8)));

static NVNdevice device;
static NVNqueue queue;
static NVNsync sync;
static NVNmemoryPool pool;
static NVNtexture a;  // 16 x 16
static NVNtexture b;  // 8 x 8
static NVNtexture c;  // 4 x 4, finalised before its list is submitted
static NVNtexture d;  // 16 x 16, drawn to
static NVNtexture e;  // 16 x 16 each, the window's
static NVNtexture f;
static NVNprogram program;
static NVNwindow window;
static NVNsync acquired;
static uint8_t native_window[0x100];
static uint8_t frame_texels[16 * 16 * 4];
static NVNcommandBuffer commands;

static void SetFpcr(uint64_t value) { __asm__ volatile("msr fpcr, %0" : : "r"(value) : "memory"); }
static uint64_t Fpcr(void) {
    uint64_t value;
    __asm__ volatile("mrs %0, fpcr" : "=r"(value) : : "memory");
    return value;
}

static uint32_t Texel(uint32_t offset) { return *(volatile const uint32_t*)(pool_memory + offset); }
static void SetTexel(uint32_t offset, uint32_t value) { *(volatile uint32_t*)(pool_memory + offset) = value; }
static uint64_t Gpu(uint32_t offset) { return nvnMemoryPoolGetBufferAddress(&pool) + offset; }

static int InitTexture(NVNtexture* texture, int width, int height, int offset) {
    NVNtextureBuilder builder;
    nvnTextureBuilderSetDevice(&builder, &device);
    nvnTextureBuilderSetDefaults(&builder);
    nvnTextureBuilderSetTarget(&builder, NVN_TEXTURE_TARGET_2D);
    nvnTextureBuilderSetFormat(&builder, NVN_FORMAT_RGBA8);
    nvnTextureBuilderSetSize2D(&builder, width, height);
    nvnTextureBuilderSetStorage(&builder, &pool, offset);
    return nvnTextureInitialize(texture, &builder);
}

static uint8_t graphics_memory[0x1000] __attribute__((aligned(0x1000)));

static int Setup(void) {
    NvInitializeGraphics(graphics_memory, sizeof graphics_memory);  // as a game does before NVN
    CHECK(8, nv_ran == 0);
    const PFNNVNDEVICEGETPROCADDRESSPROC get =
        (PFNNVNDEVICEGETPROCADDRESSPROC)(void*)nvnBootstrapLoader("nvnDeviceGetProcAddress");
    CHECK(1, get != 0 && NvnLoad(get, 0));
    NVNdeviceBuilder device_builder;
    nvnDeviceBuilderSetDefaults(&device_builder);
    CHECK(2, nvnDeviceInitialize(&device, &device_builder) == 1);
    NVNqueueBuilder queue_builder;
    nvnQueueBuilderSetDevice(&queue_builder, &device);
    nvnQueueBuilderSetDefaults(&queue_builder);
    CHECK(3, nvnQueueInitialize(&queue, &queue_builder) == 1);
    NVNmemoryPoolBuilder pool_builder;
    nvnMemoryPoolBuilderSetDevice(&pool_builder, &device);
    nvnMemoryPoolBuilderSetDefaults(&pool_builder);
    nvnMemoryPoolBuilderSetStorage(&pool_builder, pool_memory, kPoolSize);
    CHECK(4, nvnMemoryPoolInitialize(&pool, &pool_builder) == 1);
    CHECK(5, InitTexture(&a, 16, 16, kA) == 1 && InitTexture(&b, 8, 8, kB) == 1 && InitTexture(&c, 4, 4, kC) == 1 &&
                 InitTexture(&d, 16, 16, kD) == 1);
    CHECK(6, nvnSyncInitialize(&sync, &device) == 1);
    CHECK(7, nvnCommandBufferInitialize(&commands, &device) == 1);
    nvnCommandBufferAddCommandMemory(&commands, &pool, kCommands, 0x1000);
    nvnCommandBufferAddControlMemory(&commands, control_memory, sizeof control_memory);
    return 0;
}

static int FirstSubmission(void) {
    const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    const float yellow[4] = {1.0f, 1.0f, 0.0f, 1.0f};

    // A list that clears A, which the main list calls.
    NVNtexture* const to_a[1] = {&a};
    nvnCommandBufferBeginRecording(&commands);
    nvnCommandBufferSetRenderTargets(&commands, 1, to_a, 0, 0, 0);
    nvnCommandBufferClearColor(&commands, 0, red, 0xF);
    const uint64_t clear_a = nvnCommandBufferEndRecording(&commands);

    // The main list: the call, a uniform update, and A read back. The handle array and the uniform
    // data change after recording: the list keeps what they were.
    uint64_t called[1] = {clear_a};
    uint32_t uniforms[4] = {1, 2, 3, 4};
    const NVNcopyRegion all_of_a = {0, 0, 0, 16, 16, 1};
    nvnCommandBufferBeginRecording(&commands);
    nvnCommandBufferCallCommands(&commands, 1, called);
    nvnCommandBufferUpdateUniformBuffer(&commands, Gpu(kUniforms), 0x100, 0, sizeof uniforms, uniforms);
    nvnCommandBufferBarrier(&commands, 0);
    nvnCommandBufferCopyTextureToBuffer(&commands, &a, 0, &all_of_a, Gpu(kReadA), 0);
    const uint64_t main_list = nvnCommandBufferEndRecording(&commands);
    *(volatile uint64_t*)&called[0] = 0xDEAD;
    *(volatile uint32_t*)&uniforms[0] = 9;

    // C, cleared and read back, then finalised before the list is submitted.
    NVNtexture* const to_c[1] = {&c};
    const NVNcopyRegion all_of_c = {0, 0, 0, 4, 4, 1};
    nvnCommandBufferBeginRecording(&commands);
    nvnCommandBufferSetRenderTargets(&commands, 1, to_c, 0, 0, 0);
    nvnCommandBufferClearColor(&commands, 0, yellow, 0xF);
    nvnCommandBufferBarrier(&commands, 0);
    nvnCommandBufferCopyTextureToBuffer(&commands, &c, 0, &all_of_c, Gpu(kReadC), 0);
    const uint64_t transient = nvnCommandBufferEndRecording(&commands);
    nvnTextureFinalize(&c);

    const uint64_t submitted[2] = {main_list, transient};
    nvnQueueSubmitCommands(&queue, 2, submitted);
    nvnQueueFenceSync(&queue, &sync, NVN_SYNC_CONDITION_ALL_GPU_COMMANDS_COMPLETE, 0);
    nvnQueueFlush(&queue);
    const int waited = nvnSyncWait(&sync, NVN_WAIT_TIMEOUT_MAXIMUM);
    CHECK(10, waited == NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED || waited == NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED);
    for (uint32_t i = 0; i < 16 * 16; ++i) {
        CHECK(11, Texel(kReadA + (4 * i)) == kRed);
    }
    for (uint32_t i = 0; i < 4 * 4; ++i) {
        CHECK(12, Texel(kReadC + (4 * i)) == kYellow);
    }
    CHECK(13, Texel(kUniforms) == 1 && Texel(kUniforms + 4) == 2 && Texel(kUniforms + 12) == 4);
    CHECK(14, nvnSyncWait(&sync, 0) == NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED);
    return 0;
}

static int SecondSubmission(void) {
    const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    NVNtexture* const to_b[1] = {&b};
    const NVNcopyRegion part_of_b = {2, 3, 0, 4, 2, 1};
    nvnCommandBufferBeginRecording(&commands);
    nvnCommandBufferSetRenderTargets(&commands, 1, to_b, 0, 0, 0);
    nvnCommandBufferClearColor(&commands, 0, blue, 0xF);
    nvnCommandBufferCopyTextureToBuffer(&commands, &b, 0, &part_of_b, Gpu(kReadB), 0);
    const uint64_t list = nvnCommandBufferEndRecording(&commands);

    SetTexel(kReadA, 0);  // the program's own write: no submission writes there now
    nvnQueueSubmitCommands(&queue, 1, &list);
    nvnQueueFinish(&queue);
    for (uint32_t i = 0; i < 4 * 2; ++i) {
        CHECK(20, Texel(kReadB + (4 * i)) == kBlue);
    }
    CHECK(21, Texel(kReadB + 32) == 0);
    CHECK(22, Texel(kReadA) == 0 && Texel(kReadA + 4) == kRed && Texel(kReadC) == kYellow);
    return 0;
}

// The triangle Biwa's test shaders draw, (0, 0), (16, 0), (0, 16) in texels, in the colour of the
// uniform buffer at fragment index 0, over a blue clear: texels whose centres are inside it
// (x + y < 15) red, those outside (x + y > 15) blue, those on its edge either. The uniform data
// changes after recording (to yellow): the draw must not see it. Two handles in one submission:
// the draw, and the copy back.
static int ThirdSubmission(void) {
    static const BiwaShaderControl kVertex = {BIWA_SHADER_MAGIC, NVN_SHADER_STAGE_VERTEX, 1};
    static const BiwaShaderControl kFragment = {BIWA_SHADER_MAGIC, NVN_SHADER_STAGE_FRAGMENT, 2};
    const NVNshaderData shaders[2] = {{0, &kVertex}, {0, &kFragment}};
    CHECK(40, nvnProgramInitialize(&program, &device) == 1 && nvnProgramSetShaders(&program, 2, shaders) == 1);

    const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    float color[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    NVNtexture* const to_d[1] = {&d};
    nvnCommandBufferBeginRecording(&commands);
    nvnCommandBufferSetRenderTargets(&commands, 1, to_d, 0, 0, 0);
    nvnCommandBufferSetViewport(&commands, 0, 0, 16, 16);
    nvnCommandBufferSetScissor(&commands, 0, 0, 16, 16);
    nvnCommandBufferClearColor(&commands, 0, blue, 0xF);
    nvnCommandBufferUpdateUniformBuffer(&commands, Gpu(kColor), 0x100, 0, sizeof color, color);
    nvnCommandBufferBindProgram(&commands, &program, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    nvnCommandBufferBindUniformBuffer(&commands, NVN_SHADER_STAGE_FRAGMENT, 0, Gpu(kColor), 0x100);
    nvnCommandBufferDrawArrays(&commands, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    const uint64_t draw = nvnCommandBufferEndRecording(&commands);
    *(volatile float*)&color[1] = 1.0f;

    const NVNcopyRegion all_of_d = {0, 0, 0, 16, 16, 1};
    nvnCommandBufferBeginRecording(&commands);
    nvnCommandBufferBarrier(&commands, 0);
    nvnCommandBufferCopyTextureToBuffer(&commands, &d, 0, &all_of_d, Gpu(kReadD), 0);
    const uint64_t read_back = nvnCommandBufferEndRecording(&commands);

    const uint64_t submitted[2] = {draw, read_back};
    nvnQueueSubmitCommands(&queue, 2, submitted);
    nvnQueueFinish(&queue);
    for (uint32_t y = 0; y < 16; ++y) {
        for (uint32_t x = 0; x < 16; ++x) {
            const uint32_t texel = Texel(kReadD + (4 * ((16 * y) + x)));
            if (x + y < 15) {
                CHECK(41, texel == kRed);
            } else if (x + y > 15) {
                CHECK(42, texel == kBlue);
            } else {
                CHECK(43, texel == kRed || texel == kBlue);
            }
        }
    }
    return 0;
}

static uint32_t WaitFor(uint32_t handle, uint64_t timeout_ns) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)&handle;
    register uint64_t x2 __asm__("x2") = 1;
    register uint64_t x3 __asm__("x3") = timeout_ns;
    __asm__ volatile("svc #0x18" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "m"(handle) : "memory");
    return (uint32_t)x0;
}

static uint32_t ClearEvent(uint32_t handle) {
    register uint64_t x0 __asm__("x0") = handle;
    __asm__ volatile("svc #0x12" : "+r"(x0) : : "memory");
    return (uint32_t)x0;
}

static uint32_t FrameTexel(uint32_t x, uint32_t y) { return Get32(frame_texels + (4 * ((16 * y) + x))); }

// A window as a game sets one up: the application's layer of vi's "Default" display opened into a
// native window, and an NVN window of two textures over it. Two frames, each a texture acquired in
// turn, rendered (the triangle in red over green, then all magenta), presented, and waited for on
// the display's vsync event; the frame each presented, as biwatest reads it back.
static int Frames(void) {
    const Pair sm = ConnectToNamedPort("sm:");
    CHECK(50, sm.result == 0);
    const uint32_t service = ViDisplayService(sm.value, "vi:u", 0);
    const uint64_t display = ViOpenDisplay(service, "Default");
    const uint64_t layer = ViApplicationLayer(sm.value);
    CHECK(51, service != 0 && display != 0 && layer != 0 &&
                  ViOpenLayer(service, layer, native_window) == kViNativeWindowSize);
    const uint32_t vsync = ViVsyncEvent(service, display);
    const uint32_t test = GetService(sm.value, "biwatest");
    CHECK(52, vsync != 0 && test != 0 && Poll(vsync) == kTimedOut);

    CHECK(53, InitTexture(&e, 16, 16, kE) == 1 && InitTexture(&f, 16, 16, kF) == 1);
    NVNtexture* const textures[2] = {&e, &f};
    NVNwindowBuilder builder;
    nvnWindowBuilderSetDevice(&builder, &device);
    nvnWindowBuilderSetDefaults(&builder);
    nvnWindowBuilderSetNativeWindow(&builder, native_window);
    nvnWindowBuilderSetTextures(&builder, 2, textures);
    nvnWindowBuilderSetPresentInterval(&builder, 1);
    CHECK(54, nvnWindowInitialize(&window, &builder) == 1 && nvnSyncInitialize(&acquired, &device) == 1);

    const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    const float magenta[4] = {1.0f, 0.0f, 1.0f, 1.0f};
    const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    for (int frame = 0; frame < 2; ++frame) {
        int index = -1;
        CHECK(55, nvnWindowAcquireTexture(&window, &acquired, &index) == NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS &&
                      index == frame);
        nvnQueueWaitSync(&queue, &acquired);
        NVNtexture* const target[1] = {textures[index]};
        nvnCommandBufferBeginRecording(&commands);
        nvnCommandBufferSetRenderTargets(&commands, 1, target, 0, 0, 0);
        nvnCommandBufferSetViewport(&commands, 0, 0, 16, 16);
        nvnCommandBufferSetScissor(&commands, 0, 0, 16, 16);
        nvnCommandBufferClearColor(&commands, 0, frame == 0 ? green : magenta, 0xF);
        if (frame == 0) {
            nvnCommandBufferUpdateUniformBuffer(&commands, Gpu(kColor), 0x100, 0, sizeof red, red);
            nvnCommandBufferBindProgram(&commands, &program,
                                        NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
            nvnCommandBufferBindUniformBuffer(&commands, NVN_SHADER_STAGE_FRAGMENT, 0, Gpu(kColor), 0x100);
            nvnCommandBufferDrawArrays(&commands, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
        }
        const uint64_t list = nvnCommandBufferEndRecording(&commands);
        nvnQueueSubmitCommands(&queue, 1, &list);
        nvnQueuePresentTexture(&queue, &window, index);
        CHECK(56, WaitFor(vsync, 1000000000ULL) == 0);
        CHECK(57, ClearEvent(vsync) == 0 && Poll(vsync) == kTimedOut);

        Req r = {.type = kCmifRequest, .nb = 1};
        r.b[0] = (Buf){(uint64_t)frame_texels, sizeof frame_texels};
        const Reply reply = CallCmif(test, &r, 17, 0, 0, 16);
        CHECK(58, reply.result == 0 && Get32(reply.out) == 16 && Get32(reply.out + 4) == 16 &&
                      Get32(reply.out + 8) == (uint32_t)frame + 1);
        for (uint32_t y = 0; y < 16; ++y) {
            for (uint32_t x = 0; x < 16; ++x) {
                const uint32_t texel = FrameTexel(x, y);
                if (frame == 1) {
                    CHECK(59, texel == kMagenta);
                } else if (x + y < 15) {
                    CHECK(60, texel == kRed);
                } else if (x + y > 15) {
                    CHECK(61, texel == kGreen);
                } else {
                    CHECK(62, texel == kRed || texel == kGreen);
                }
            }
        }
    }
    nvnWindowFinalize(&window);
    nvnSyncFinalize(&acquired);
    nvnTextureFinalize(&f);
    nvnTextureFinalize(&e);
    const uint64_t closed = layer;
    CHECK(63, CallCmif(service, &(Req){.type = kCmifRequest}, 2021, &closed, 8, 0).result == 0);
    CHECK(64, CloseHandle(vsync) == 0 && CloseHandle(test) == 0 && CloseHandle(service) == 0);
    return 0;
}

// The program's FP environment, as it set it.
static int FpEnvironment(void) {
    CHECK(30, Fpcr() == kGuestFpcr);
    volatile float one = 1.0f;
    volatile float three = 3.0f;
    union {
        float value;
        uint32_t bits;
    } third = {.value = one / three};
    CHECK(31, third.bits == 0x3EAAAAAAu);  // toward zero (to nearest: 0x3EAAAAAB)
    return 0;
}

int main(void) {
    SetFpcr(kGuestFpcr);
    int failed = Setup();
    if (failed == 0) {
        failed = FirstSubmission();
    }
    if (failed == 0) {
        failed = SecondSubmission();
    }
    if (failed == 0) {
        failed = ThirdSubmission();
    }
    if (failed == 0) {
        failed = Frames();
    }
    if (failed == 0) {
        failed = FpEnvironment();
    }
    if (failed == 0) {
        nvnCommandBufferFinalize(&commands);
        nvnProgramFinalize(&program);
        nvnTextureFinalize(&d);
        nvnTextureFinalize(&b);
        nvnTextureFinalize(&a);
        nvnMemoryPoolFinalize(&pool);
        nvnSyncFinalize(&sync);
        nvnQueueFinalize(&queue);
        nvnDeviceFinalize(&device);
        NvFinalizeGraphics();
    }
    return failed;
}
