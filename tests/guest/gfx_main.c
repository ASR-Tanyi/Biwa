// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// NVN on the GPU as a game drives it, with the guest's FPCR rounding toward zero with flush-to-zero
// throughout: render targets cleared and read back exactly with nvnCommandBufferCopyTextureToBuffer
// into a memory pool; two command handles in one submission, one calling a list through a handle
// array the program then overwrites, with a uniform update whose data the program also overwrites
// after recording, and one rendering to a texture finalised after recording and before submitting;
// nvnQueueFenceSync and nvnSyncWait, then nvnQueueFinish, before reading what the GPU wrote; pool
// memory the GPU did not write left as the program wrote it; a triangle drawn with Biwa's test
// shaders in the colour of a uniform buffer; a game's own compiled shaders (synthetic Maxwell code,
// translated) drawing indexed vertices from a vertex buffer in their constants' colour; a texture
// in the pool block-linear, sampled through texture and sampler pools by such shaders; then, after the SDK's graphics
// memory (taken over), a window as a game sets one up through vi and NVN, two frames acquired, rendered, presented and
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
enum { kVertexShader = 0x9000, kFragmentShader = 0x9200, kVertices = 0x9400, kIndices = 0x9500, kDepth = 0xA000 };
enum {
    kSampledVertexShader = 0x9600,
    kSampledFragmentShader = 0x9800,
    kQuad = 0x9A00,
    kSampled = 0xB000,
    kTexturePool = 0xD000,  // 260 descriptors of 32 bytes
    kSamplerPool = 0xF100,  // 8 of them
};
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
static NVNprogram game_program;
static NVNtexture depth_target;  // 16 x 16, DEPTH24_STENCIL8
static NVNprogram sampling_program;
static NVNtexture sampled;  // 16 x 16 RGBA8, block-linear
static NVNtexturePool texture_pool;
static NVNsamplerPool sampler_pool;
static NVNsampler nearest;
static uint32_t shader_control[NVN_SHADER_CONTROL_SIZE / 4];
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

static int InitTextureIn(NVNtexture* texture, int format, int width, int height, int offset) {
    NVNtextureBuilder builder;
    nvnTextureBuilderSetDevice(&builder, &device);
    nvnTextureBuilderSetDefaults(&builder);
    nvnTextureBuilderSetTarget(&builder, NVN_TEXTURE_TARGET_2D);
    nvnTextureBuilderSetFormat(&builder, format);
    nvnTextureBuilderSetSize2D(&builder, width, height);
    nvnTextureBuilderSetStorage(&builder, &pool, offset);
    return nvnTextureInitialize(texture, &builder);
}
static int InitTexture(NVNtexture* texture, int width, int height, int offset) {
    return InitTextureIn(texture, NVN_FORMAT_RGBA8, width, height, offset);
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

// Maxwell instructions as a game's compiled shaders hold them, predicated on PT (always): MOV32I
// Rd, imm; MOV Rd, c[index][offset]; ALD Rd..Rd+n-1, a[attribute]; AST Rs..Rs+3, a[attribute]
// (0x70 the position, 0x80 generic attribute 0); EXIT; NOP. Bundles of three, after a scheduling
// word the translation ignores.
enum { kRz = 255 };
static const uint64_t kPt = 7ULL << 16;
static uint64_t Mov32i(uint32_t reg, uint32_t imm) {
    return (0x010ULL << 52) | ((uint64_t)imm << 20) | kPt | (0xFULL << 12) | reg;
}
static uint64_t MovCbuf(uint32_t reg, uint32_t index, uint32_t offset) {
    return (0x4C98ULL << 48) | (0xFULL << 39) | ((uint64_t)index << 34) | ((uint64_t)(offset / 4) << 20) | kPt | reg;
}
static uint64_t Ald(uint32_t reg, uint32_t attribute, uint32_t words) {
    return (0xEFD8ULL << 48) | ((uint64_t)(words - 1) << 47) | ((uint64_t)kRz << 39) | ((uint64_t)attribute << 20) |
           ((uint64_t)kRz << 8) | kPt | reg;
}
static uint64_t Ast4(uint32_t reg, uint32_t attribute) {
    return (0xEFF0ULL << 48) | (3ULL << 47) | ((uint64_t)kRz << 39) | ((uint64_t)attribute << 20) |
           ((uint64_t)kRz << 8) | kPt | reg;
}
// TEX Rd..Rd+3, (Rc, Rc+1): the 2D texture whose handle is at `offset` of the bound textures.
static uint64_t Tex(uint32_t dest, uint32_t coords, uint32_t offset) {
    return (0x18ULL << 59) | (7ULL << 51) | ((uint64_t)(offset / 4) << 36) | (0xFULL << 31) | (2ULL << 28) |
           ((uint64_t)kRz << 20) | kPt | ((uint64_t)coords << 8) | dest;
}
// IPA Rd, a[attribute], passed through.
static uint64_t Ipa(uint32_t reg, uint32_t attribute) {
    return (0xE0ULL << 56) | ((uint64_t)(attribute / 4) << 30) | ((uint64_t)kRz << 20) | ((uint64_t)kRz << 8) | kPt |
           reg;
}
static const uint64_t kExit = 0xE300000000070000ULL | 0xF;
static const uint64_t kNop = 0x50B0000000070F00ULL;
static const uint64_t kSchedule = 0x001F8000FC0007E0ULL;

// A stage's data at `offset` of the pool: its program header's first word (and, for a fragment
// stage, the render target components it writes), then its code.
static void PutShader(uint32_t offset, uint32_t header, uint32_t outputs, const uint64_t* code, int count) {
    for (uint32_t i = 0; i < NVN_SHADER_CODE_OFFSET; i += 4) {
        *(volatile uint32_t*)(pool_memory + offset + i) = 0;
    }
    *(volatile uint32_t*)(pool_memory + offset + NVN_SHADER_HEADER_OFFSET) = header;
    *(volatile uint32_t*)(pool_memory + offset + NVN_SHADER_HEADER_OFFSET + 0x48) = outputs;
    volatile uint64_t* bundle = (volatile uint64_t*)(pool_memory + offset + NVN_SHADER_CODE_OFFSET);
    for (int i = 0; i < count || i % 3 != 0; ++i) {
        if (i % 3 == 0) {
            *bundle++ = kSchedule;
        }
        *bundle++ = i < count ? code[i] : kNop;
    }
}

// A game's own shaders, as its compiler lays them out, translated and drawn: the vertex stage
// places generic attribute 0 (x, y), the fragment stage writes the colour in its compiler's
// constants (constant buffer 1). Two triangles through six 16-bit indices, each plus base vertex 1
// (vertex 0 is never drawn), cover the left half of D, cleared blue, in red; with NVN's default
// colour and channel mask states, the viewport and scissor set as arrays, and a depth-stencil
// target with the depth test on. The vertices' depth, 0 in OpenGL's range (NVN's default), is 0.5
// in Vulkan's: behind a depth cleared to 0.25, nothing is drawn; in front of 1, the quad is.
static int GameShaders(void) {
    const uint64_t vertex[] = {Ald(0, 0x80, 2), Mov32i(2, 0), Mov32i(3, 0x3F800000u), Ast4(0, 0x70), kExit};
    const uint64_t fragment[] = {MovCbuf(0, 1, 0), MovCbuf(1, 1, 4), MovCbuf(2, 1, 8), MovCbuf(3, 1, 12), kExit};
    PutShader(kVertexShader, 0x02060461u, 0, vertex, 5);        // VTG, vertex
    PutShader(kFragmentShader, 0x00065462u, 0xF, fragment, 5);  // PS, fragment: writes target 0
    const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    for (uint32_t i = 0; i < 4; ++i) {
        *(volatile float*)(pool_memory + kFragmentShader + 0x100 + (4 * i)) = red[i];
    }
    shader_control[0] = NVN_SHADER_CONTROL_MAGIC;
    shader_control[NVN_SHADER_CONTROL_CONSTANTS_BEGIN / 4] = 0x100;
    shader_control[NVN_SHADER_CONTROL_CONSTANTS_END / 4] = 0x110;
    shader_control[NVN_SHADER_CONTROL_HEADER_OFFSET / 4] = NVN_SHADER_HEADER_OFFSET;
    const NVNshaderData shaders[2] = {{Gpu(kVertexShader), shader_control}, {Gpu(kFragmentShader), shader_control}};
    CHECK(70,
          nvnProgramInitialize(&game_program, &device) == 1 && nvnProgramSetShaders(&game_program, 2, shaders) == 1);

    const float vertices[10] = {9.0f, 9.0f, -1.0f, -1.0f, 0.0f, -1.0f, -1.0f, 1.0f, 0.0f, 1.0f};
    for (uint32_t i = 0; i < 10; ++i) {
        *(volatile float*)(pool_memory + kVertices + (4 * i)) = vertices[i];
    }
    const uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
    for (uint32_t i = 0; i < 6; ++i) {
        *(volatile uint16_t*)(pool_memory + kIndices + (2 * i)) = indices[i];
    }
    NVNvertexAttribState attribute;
    nvnVertexAttribStateSetDefaults(&attribute);
    nvnVertexAttribStateSetFormat(&attribute, NVN_FORMAT_RG32F, 0);
    nvnVertexAttribStateSetStreamIndex(&attribute, 0);
    NVNvertexStreamState stream;
    nvnVertexStreamStateSetDefaults(&stream);
    nvnVertexStreamStateSetStride(&stream, 8);
    NVNcolorState color;
    nvnColorStateSetDefaults(&color);
    NVNchannelMaskState channels;
    nvnChannelMaskStateSetDefaults(&channels);
    NVNdepthStencilState depth;
    nvnDepthStencilStateSetDefaults(&depth);

    CHECK(72, InitTextureIn(&depth_target, NVN_FORMAT_DEPTH24_STENCIL8, 16, 16, kDepth) == 1);
    nvnDepthStencilStateSetDepthTestEnable(&depth, 1);  // LESS, writing

    const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    const float viewport[4] = {0.0f, 0.0f, 16.0f, 16.0f};
    const int scissor[4] = {0, 0, 16, 16};
    NVNtexture* const to_d[1] = {&d};
    const NVNcopyRegion all_of_d = {0, 0, 0, 16, 16, 1};
    for (int pass = 0; pass < 2; ++pass) {
        nvnCommandBufferBeginRecording(&commands);
        nvnCommandBufferSetRenderTargets(&commands, 1, to_d, 0, &depth_target, 0);
        nvnCommandBufferSetViewports(&commands, 0, 1, viewport);
        nvnCommandBufferSetScissors(&commands, 0, 1, scissor);
        nvnCommandBufferSetDepthRange(&commands, 0.0f, 1.0f);
        nvnCommandBufferClearColor(&commands, 0, blue, 0xF);
        nvnCommandBufferClearDepthStencil(&commands, pass == 0 ? 0.25f : 1.0f, 1, 0, 0xFF);
        nvnCommandBufferBindProgram(&commands, &game_program,
                                    NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        nvnCommandBufferBindColorState(&commands, &color);
        nvnCommandBufferBindChannelMaskState(&commands, &channels);
        nvnCommandBufferBindDepthStencilState(&commands, &depth);
        nvnCommandBufferBindVertexAttribState(&commands, 1, &attribute);
        nvnCommandBufferBindVertexStreamState(&commands, 1, &stream);
        nvnCommandBufferBindVertexBuffer(&commands, 0, Gpu(kVertices), sizeof vertices);
        nvnCommandBufferDrawElementsBaseVertex(&commands, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT,
                                               6, Gpu(kIndices), 1);
        nvnCommandBufferBarrier(&commands, 0);
        nvnCommandBufferCopyTextureToBuffer(&commands, &d, 0, &all_of_d, Gpu(kReadD), 0);
        const uint64_t list = nvnCommandBufferEndRecording(&commands);
        nvnQueueSubmitCommands(&queue, 1, &list);
        nvnQueueFinish(&queue);
        for (uint32_t y = 0; y < 16; ++y) {
            for (uint32_t x = 0; x < 16; ++x) {
                CHECK(71, Texel(kReadD + (4 * ((16 * y) + x))) == (pass == 1 && x < 8 ? kRed : kBlue));
            }
        }
    }
    nvnTextureFinalize(&depth_target);
    nvnProgramFinalize(&game_program);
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
// Byte (x, y) of a GOB: its offset in it (rows in pairs, rows in 16-byte quarters, 32-byte halves 256
// bytes apart).
static uint32_t GobOffset(uint32_t x, uint32_t y) {
    return ((x % 64) / 32 * 256) + ((y % 8) / 2 * 64) + ((x % 32) / 16 * 32) + ((y % 2) * 16) + (x % 16);
}
static uint32_t Pattern(uint32_t x, uint32_t y) { return 0xFF000000u | ((y * 16) << 8) | (x * 16); }

// A texture the game's way: its texels block-linear in the pool (16 x 16 RGBA8: one GOB across,
// a block two GOBs tall), registered in a texture pool, a nearest sampler in a sampler pool, both
// bound by handle at index 0 of the fragment stage, whose shader samples the texture whose handle
// is at 0x20 of the bound textures. Each pixel of D is the texel it covers.
static int SampledTexture(void) {
    for (uint32_t y = 0; y < 16; ++y) {
        for (uint32_t x = 0; x < 16; ++x) {
            *(volatile uint32_t*)(pool_memory + kSampled + ((y / 8) * 512) + GobOffset(x * 4, y)) = Pattern(x, y);
        }
    }
    CHECK(80, InitTexture(&sampled, 16, 16, kSampled) == 1);
    CHECK(81, nvnTexturePoolInitialize(&texture_pool, &pool, kTexturePool, 260) == 1 &&
                  nvnSamplerPoolInitialize(&sampler_pool, &pool, kSamplerPool, 8) == 1);
    NVNsamplerBuilder sampler_builder;
    nvnSamplerBuilderSetDevice(&sampler_builder, &device);
    nvnSamplerBuilderSetDefaults(&sampler_builder);
    nvnSamplerBuilderSetMinMagFilter(&sampler_builder, 0, 0);  // NEAREST, NEAREST
    CHECK(82, nvnSamplerInitialize(&nearest, &sampler_builder) == 1);
    nvnTexturePoolRegisterTexture(&texture_pool, 256, &sampled, 0);
    nvnSamplerPoolRegisterSampler(&sampler_pool, 1, &nearest);
    const uint64_t handle = nvnDeviceGetTextureHandle(&device, 256, 1);

    // Vertex: position from attribute 0, (u, v) from attribute 1 as generic 0. Fragment: sample.
    const uint64_t vertex[] = {Ald(0, 0x80, 2),        Ald(4, 0x90, 2), Mov32i(2, 0),
                               Mov32i(3, 0x3F800000u), Mov32i(6, 0),    Mov32i(7, 0x3F800000u),
                               Ast4(0, 0x70),          Ast4(4, 0x80),   kExit};
    const uint64_t fragment[] = {Ipa(0, 0x80), Ipa(1, 0x84), Tex(0, 0, 0x20), kExit};
    PutShader(kSampledVertexShader, 0x02060461u, 0, vertex, 9);
    PutShader(kSampledFragmentShader, 0x00065462u, 0xF, fragment, 4);
    const NVNshaderData shaders[2] = {{Gpu(kSampledVertexShader), shader_control},
                                      {Gpu(kSampledFragmentShader), shader_control}};
    CHECK(83, nvnProgramInitialize(&sampling_program, &device) == 1 &&
                  nvnProgramSetShaders(&sampling_program, 2, shaders) == 1);
    const float quad[16] = {-1.0f, -1.0f, 0.0f, 0.0f, 1.0f, -1.0f, 1.0f, 0.0f,
                            -1.0f, 1.0f,  0.0f, 1.0f, 1.0f, 1.0f,  1.0f, 1.0f};
    for (uint32_t i = 0; i < 16; ++i) {
        *(volatile float*)(pool_memory + kQuad + (4 * i)) = quad[i];
    }
    NVNvertexAttribState attributes[2];
    for (int i = 0; i < 2; ++i) {
        nvnVertexAttribStateSetDefaults(&attributes[i]);
        nvnVertexAttribStateSetFormat(&attributes[i], NVN_FORMAT_RG32F, 8 * i);
        nvnVertexAttribStateSetStreamIndex(&attributes[i], 0);
    }
    NVNvertexStreamState stream;
    nvnVertexStreamStateSetDefaults(&stream);
    nvnVertexStreamStateSetStride(&stream, 16);
    NVNdepthStencilState depth;
    nvnDepthStencilStateSetDefaults(&depth);

    const float viewport[4] = {0.0f, 0.0f, 16.0f, 16.0f};
    const int scissor[4] = {0, 0, 16, 16};
    NVNtexture* const to_d[1] = {&d};
    const NVNcopyRegion all_of_d = {0, 0, 0, 16, 16, 1};
    nvnCommandBufferBeginRecording(&commands);
    nvnCommandBufferSetRenderTargets(&commands, 1, to_d, 0, 0, 0);
    nvnCommandBufferSetViewports(&commands, 0, 1, viewport);
    nvnCommandBufferSetScissors(&commands, 0, 1, scissor);
    nvnCommandBufferBindDepthStencilState(&commands, &depth);
    nvnCommandBufferBindProgram(&commands, &sampling_program,
                                NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    nvnCommandBufferSetTexturePool(&commands, &texture_pool);
    nvnCommandBufferSetSamplerPool(&commands, &sampler_pool);
    nvnCommandBufferBindTexture(&commands, 1, 0, handle);  // fragment, index 0
    nvnCommandBufferBindVertexAttribState(&commands, 2, attributes);
    nvnCommandBufferBindVertexStreamState(&commands, 1, &stream);
    nvnCommandBufferBindVertexBuffer(&commands, 0, Gpu(kQuad), sizeof quad);
    nvnCommandBufferDrawElementsBaseVertex(&commands, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_SHORT, 6,
                                           Gpu(kIndices), 0);
    nvnCommandBufferBarrier(&commands, 0);
    nvnCommandBufferCopyTextureToBuffer(&commands, &d, 0, &all_of_d, Gpu(kReadD), 0);
    const uint64_t list = nvnCommandBufferEndRecording(&commands);
    nvnQueueSubmitCommands(&queue, 1, &list);
    nvnQueueFinish(&queue);
    for (uint32_t y = 0; y < 16; ++y) {
        for (uint32_t x = 0; x < 16; ++x) {
            CHECK(84, Texel(kReadD + (4 * ((16 * y) + x))) == Pattern(x, y));
        }
    }
    nvnProgramFinalize(&sampling_program);
    nvnSamplerFinalize(&nearest);
    nvnTexturePoolFinalize(&texture_pool);
    nvnSamplerPoolFinalize(&sampler_pool);
    nvnTextureFinalize(&sampled);
    return 0;
}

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
        // The frame as shown, from the texture's last row: row 0 is the bottom in NVN's default
        // (lower-left) window origin.
        for (uint32_t y = 0; y < 16; ++y) {
            for (uint32_t x = 0; x < 16; ++x) {
                const uint32_t texel = FrameTexel(x, 15 - y);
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
        failed = GameShaders();
    }
    if (failed == 0) {
        failed = SampledTexture();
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
