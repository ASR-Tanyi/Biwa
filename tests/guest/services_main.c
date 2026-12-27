// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The runtime's services as the SDK uses them, each through sm: as a game gets it, as far as its
// NPDM allows (guest_pack's: aoc:u, apm, appletOE, audren:u, biwa*, ectx:aw, fsp-srv, lm, pctl, pl:u,
// prepo:u, time:u): apm (the performance mode follows the docked state; configurations are kept for
// the system), appletOE as far as the SDK's oe initialization goes (the application proxy and its
// interfaces, the first message, the modes as apm's), what the SDK's initialization gets of aoc:u,
// ectx:aw and pctl, prepo:u's play reports, time:u's shared memory with the clocks, through
// svcMapSharedMemory and svcUnmapSharedMemory, and its calendar, a transfer memory a service keeps,
// set's language and region, and acc:u0's one user and its profile, pl:u's shared fonts, and audren:u's
// silent renderer. Returns 0 when all is as the console does it, else the number of the check that failed.

#include "ipc.h"

enum { kSuccess = 0, kTimedOut = 0xEA01, kAmNoData = 0x480, kAmNoMessage = 0x680, kSmNotAllowed = 0x1015 };
enum {
    kInvalidSize = 0xCA01,
    kInvalidAddress = 0xCC01,
    kInvalidCurrentMemory = 0xD401,
    kInvalidNewMemoryPermission = 0xD801,
    kInvalidMemoryRegion = 0xDC01,
    kInvalidHandle = 0xE401,
    kTimeOverflow = 0x19274,
};
enum { kRead = 1, kReadWrite = 3, kStateFree = 0, kStateShared = 6, kLocked = 1 };
enum { kDocked = 1, kInFocus = 1, kFocusStateChanged = 15, kProcessId = 0x81 };
enum { kNormal = 0, kBoost = 1 };
enum { kFontMemorySize = 0x1100000 };
enum { kDefaultConfiguration = 0x00020003, kDockedConfiguration = 0x92220007 };

#define CHECK(number, condition) \
    do {                         \
        if (!(condition)) {      \
            return number;       \
        }                        \
    } while (0)

static uint32_t U32(const Reply* reply) { return Get32(reply->out); }
static uint64_t U64(const Reply* reply) {
    uint64_t value;
    __builtin_memcpy(&value, reply->out, 8);
    return value;
}

typedef struct MemoryInfo {
    uint64_t base;
    uint64_t size;
    uint32_t state;
    uint32_t attribute;
    uint32_t permission;
    uint32_t ipc_count;
    uint32_t device_count;
    uint32_t padding;
} MemoryInfo;

static MemoryInfo Query(uint64_t address) {
    MemoryInfo info = {0};
    register uint64_t x0 __asm__("x0") = (uint64_t)&info;
    register uint64_t x1 __asm__("x1");
    register uint64_t x2 __asm__("x2") = address;
    __asm__ volatile("svc #0x6" : "+r"(x0), "=r"(x1) : "r"(x2) : "memory");
    return info;
}

static uint32_t MapShared(uint32_t handle, uint64_t address, uint64_t size, uint32_t permission) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = address;
    register uint64_t x2 __asm__("x2") = size;
    register uint64_t x3 __asm__("x3") = permission;
    __asm__ volatile("svc #0x13" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return (uint32_t)x0;
}

static uint32_t UnmapShared(uint32_t handle, uint64_t address, uint64_t size) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = address;
    register uint64_t x2 __asm__("x2") = size;
    __asm__ volatile("svc #0x14" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return (uint32_t)x0;
}

static uint32_t CreateTransferMemory(uint32_t* handle, uint64_t address, uint64_t size, uint32_t permission) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = address;
    register uint64_t x2 __asm__("x2") = size;
    register uint64_t x3 __asm__("x3") = permission;
    __asm__ volatile("svc #0x15" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3) : "memory");
    *handle = (uint32_t)x1;
    return (uint32_t)x0;
}

static uint8_t lent[0x1000] __attribute__((aligned(0x1000)));  // a .bss page to lend

static uint64_t Ticks(void) {
    uint64_t ticks;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(ticks));
    return ticks;
}

static uint32_t LoadBig32(uint64_t address) { return __builtin_bswap32(*(const volatile uint32_t*)address); }
static uint64_t Load64(uint64_t address) {
    uint64_t value;
    __builtin_memcpy(&value, (const void*)address, 8);
    return value;
}

// An interface the application proxy gives out by `command`, as a session of its own.
static uint32_t Interface(uint32_t proxy, uint32_t command) {
    const Req plain = {.type = kCmifRequest};
    const Reply reply = CallCmif(proxy, &plain, command, 0, 0, 0);
    return reply.svc == kSuccess && reply.result == kSuccess && reply.nmoves == 1 ? reply.moves[0] : 0;
}

// audren:u: its work buffer's size, a renderer opened on a transfer memory of it, and updates of
// revision 15 as the SDK lays them out: a memory pool attached then detached (one with no memory
// left as it is), a final mix of two buffers output at volume 2 by a device sink, a new reverb on it
// (its dry gain a half, nothing going into its lines), and two voices into it: a PCM16 one playing
// 480 then 240 samples of 8192, which its second biquad filter halves, into the left buffer, and an
// ADPCM one playing 280 samples of 2048 into the right (a third voice not in use, its channel
// resource all zeros as the SDK leaves it). Once the renderer has rendered three frames
// (240 samples each, its event signalled after each), the voices have played all their samples and
// consumed their buffers, no sooner than the frames' pace allows. Then a voice waits for its samples'
// memory to be attached, and a pool for the voice that reads it to be released. The output, a sample behind, is
// checked by check_audio.cmake.
enum {
    kRevision15 = 0x3F564552,  // "REV?": '0' + 15
    kVoices = 3,               // the last not in use, its channel resource all zeros
    kEffects = 1,
    kPools = kEffects + (kVoices * 4),
    kVoiceSize = 0x188,
    kMixSize = 0x930,
    kUpdateIn = 0x40 + 0x10 + (kPools * 0x20) + (kVoices * 0x70) + (kVoices * kVoiceSize) + (kEffects * 0xC0) + 0x20 +
        kMixSize + 0x140 + 0x10,
    kUpdateOut = 0x40 + (kPools * 0x10) + (kVoices * 0x10) + (kEffects * 0x90) + 0x20 + 0x10 + 0xB0 + 0x10,
};
static uint8_t work[0x1000] __attribute__((aligned(0x1000)));
static uint8_t samples[0x1000] __attribute__((aligned(0x1000)));  // PCM16, then ADPCM and its coefficients
enum { kAdpcmAt = 0x400, kAdpcmSamples = 280, kAdpcmCoefficientsAt = 0x500 };
static uint8_t update_in[kUpdateIn] __attribute__((aligned(8)));
static uint8_t update_out[kUpdateOut] __attribute__((aligned(8)));
static uint8_t performance[0x100];

static void Put16(uint8_t* at, uint16_t value) { __builtin_memcpy(at, &value, 2); }
static void Put64(uint8_t* at, uint64_t value) { __builtin_memcpy(at, &value, 8); }

static uint32_t WaitFor(uint32_t handle, int64_t timeout) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)&handle;
    register uint64_t x2 __asm__("x2") = 1;
    register uint64_t x3 __asm__("x3") = (uint64_t)timeout;
    __asm__ volatile("svc #0x18" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "m"(handle) : "memory");
    return (uint32_t)x0;
}

static uint32_t ResetSignal(uint32_t handle) {
    register uint64_t x0 __asm__("x0") = handle;
    __asm__ volatile("svc #0x17" : "+r"(x0) : : "memory");
    return (uint32_t)x0;
}

// The update's sections, where each starts.
enum {
    kAtPools = 0x40 + 0x10,
    kAtResources = kAtPools + (kPools * 0x20),
    kAtVoices = kAtResources + (kVoices * 0x70),
    kAtEffects = kAtVoices + (kVoices * kVoiceSize),
    kAtMixes = kAtEffects + (kEffects * 0xC0),
    kAtSinks = kAtMixes + 0x20 + kMixSize,
    kOutPools = 0x40,
    kOutVoices = kOutPools + (kPools * 0x10),
    kOutEffects = kOutVoices + (kVoices * 0x10),
    kOutRenderInfo = kOutEffects + (kEffects * 0x90) + 0x20 + 0x10 + 0xB0,
};

static void UpdateHeader(void) {
    const uint32_t sizes[16] = {kRevision15,
                                0x10,
                                kPools * 0x20,
                                kVoices * kVoiceSize,
                                kVoices * 0x70,
                                kEffects * 0xC0,
                                0x20 + kMixSize,
                                0x140,
                                0x10,
                                0,
                                0,
                                0,
                                0,
                                0,
                                0,
                                kUpdateIn};
    __builtin_memcpy(update_in, sizes, sizeof sizes);
    Put32(update_in + 0x40, kRevision15);  // behaviour: the revision, then flags
    Put32(update_in + kAtMixes + 4, 1);    // one mix changed, the final one, which follows
    update_in[kAtSinks] = 1;               // a device sink
}

static Reply Update(uint32_t renderer) {
    Req request = {.type = kCmifRequest, .na = 1, .nb = 2};
    request.a[0] = (Buf){(uint64_t)update_in, sizeof update_in};
    request.b[0] = (Buf){(uint64_t)update_out, sizeof update_out};
    request.b[1] = (Buf){(uint64_t)performance, sizeof performance};
    __builtin_memset(update_out, 0xEE, sizeof update_out);
    return CallCmif(renderer, &request, 4, 0, 0, 0);
}

// Asks for pool 0 to be detached until it is, a frame at a time: whether it was.
static int Detach(uint32_t renderer, uint32_t rendered) {
    Put32(update_in + kAtPools + 0x10, 2);  // RequestDetach
    for (uint32_t waits = 0; waits < 100; ++waits) {
        if (Update(renderer).result != kSuccess) {
            return 0;
        }
        if (Get32(update_out + kOutPools) == 3) {  // Detached
            Put32(update_in + kAtPools + 0x10, 3);
            return 1;
        }
        if (WaitFor(rendered, 1000000000LL) != kSuccess || ResetSignal(rendered) != kSuccess) {
            return 0;
        }
    }
    return 0;
}

static uint32_t Renderer(uint32_t sm) {
    const Req plain = {.type = kCmifRequest};
    const uint32_t audren = GetService(sm, "audren:u");
    CHECK(200, audren != 0);
    uint32_t parameter[13] = {48000, 240, 2, 0, kVoices, 1, kEffects, 0, 0, 0, 0, 0, kRevision15};
    Reply reply = CallCmif(audren, &plain, 1, parameter, sizeof parameter, 8);
    uint64_t size = 0;
    __builtin_memcpy(&size, reply.out, 8);
    CHECK(201, reply.result == kSuccess && size != 0 && size % 0x1000 == 0 && size <= sizeof work);
    uint32_t transfer = 0;
    CHECK(202, CreateTransferMemory(&transfer, (uint64_t)work, size, 0) == kSuccess);
    uint8_t open_in[0x48] = {0};
    __builtin_memcpy(open_in, parameter, sizeof parameter);
    Put64(open_in + 0x38, size);
    Put64(open_in + 0x40, kProcessId);
    Req open = {.type = kCmifRequest, .send_pid = 1, .ncopies = 2};
    open.copies[0] = transfer;
    open.copies[1] = 0xFFFF8001;  // the process
    reply = CallCmif(audren, &open, 0, open_in, sizeof open_in, 0);
    CHECK(203, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t renderer = reply.moves[0];
    CHECK(204, CloseHandle(transfer) == kSuccess);
    reply = CallCmif(renderer, &plain, 0, 0, 0, 4);
    CHECK(205, reply.result == kSuccess && Get32(reply.out) == 48000);
    reply = CallCmif(renderer, &plain, 1, 0, 0, 4);
    CHECK(206, reply.result == kSuccess && Get32(reply.out) == 240);
    reply = CallCmif(renderer, &plain, 3, 0, 0, 4);
    CHECK(207, reply.result == kSuccess && Get32(reply.out) == 1);  // stopped
    reply = CallCmif(renderer, &plain, 7, 0, 0, 0);
    CHECK(208, reply.result == kSuccess && reply.ncopies == 1);
    const uint32_t rendered = reply.copies[0];

    // Pool 0 attached; pool 1 asks with no memory. The effect is new. Voice 0 starts, new, its
    // first two wave buffers given: samples 0-480 and 0-240.
    UpdateHeader();
    Put64(update_in + kAtPools, (uint64_t)samples);
    Put64(update_in + kAtPools + 8, sizeof samples);
    Put32(update_in + kAtPools + 0x10, 4);         // RequestAttach
    Put32(update_in + kAtPools + 0x20 + 0x10, 4);  // RequestAttach, of nothing
    uint8_t* const reverb = update_in + kAtEffects;
    reverb[0] = 4;     // a reverb
    reverb[1] = 1;     // new
    reverb[2] = 1;     // enabled
    reverb[0x21] = 1;  // buffers 0 and 1 into themselves
    reverb[0x27] = 1;
    Put16(reverb + 0x2C, 2);  // its most channels, and its channels
    Put16(reverb + 0x2E, 2);
    Put32(reverb + 0x30, 48 << 14);  // samples a millisecond, as all of these in 14 fraction bits
    Put32(reverb + 0x38, 1 << 14);   // its early reflections' gain
    Put32(reverb + 0x44, 1 << 14);   // its late reverberation's
    Put32(reverb + 0x48, 1 << 14);   // decaying in a second
    Put32(reverb + 0x4C, 1 << 13);   // half that, its high frequencies
    Put32(reverb + 0x58, 1 << 14);   // its wet gain, of the nothing that its base gain of 0 lets in
    Put32(reverb + 0x5C, 1 << 13);   // its dry gain, a half
    for (uint32_t i = 0; i < 480; ++i) {
        Put16(samples + (i * 2), 8192);
    }
    for (uint32_t i = 0; i < kAdpcmSamples / 14; ++i) {  // frames of predictor 0, scale 2^11, nibbles 1: 2048
        samples[kAdpcmAt + (i * 8)] = 0x0B;
        __builtin_memset(samples + kAdpcmAt + (i * 8) + 1, 0x11, 7);
    }
    for (uint32_t i = 0; i < 2; ++i) {  // channel resource i, its volume 1 into mix buffer i
        uint8_t* const resource = update_in + kAtResources + (i * 0x70);
        Put32(resource, i);
        Put32(resource + 4 + (i * 4), 0x3F800000);
        resource[0x64] = 1;
    }
    uint8_t* const mix = update_in + kAtMixes + 0x20;  // the final mix: volume 2, two buffers
    Put32(mix, 0x40000000);
    Put32(mix + 4, 48000);
    Put32(mix + 8, 2);
    mix[0xC] = 1;
    Put32(mix + 0x924, 0x7FFFFFFF);  // no mix after it
    Put32(mix + 0x928, 0xFFFFFFFF);  // nor splitter
    update_in[kAtSinks + 1] = 1;     // the sink in use, its two inputs the mix's buffers 0 and 1
    Put32(update_in + kAtSinks + 0x120, 2);
    update_in[kAtSinks + 0x125] = 1;
    uint8_t* const voice = update_in + kAtVoices;
    uint8_t* const adpcm = voice + kVoiceSize;
    voice[0x24 + 0x18] = 1;  // its second filter, on: b0 0.5
    Put32(voice + 0x24 + 0x18 + 4, 0x3F000000);
    Put32(voice + 0x24 + 4, 0x40000000);  // the first, off, whatever its b0
    for (uint32_t v = 0; v < 2; ++v) {
        uint8_t* const at = voice + (v * kVoiceSize);
        Put32(at, v);
        at[8] = 1;                          // new
        at[9] = 1;                          // in use
        at[0xA] = 0;                        // started
        at[0xB] = v == 0 ? 2 : 6;           // PCM16, ADPCM
        Put32(at + 0xC, 48000);             // its sample rate
        Put32(at + 0x18, 1);                // one channel
        Put32(at + 0x1C, 0x3F800000);       // pitch 1
        Put32(at + 0x20, 0x3F800000);       // volume 1
        Put32(at + 0x54, v == 0 ? 2 : 1);   // its wave buffers
        Put32(at + 0x70, 0);                // into the final mix
        Put32(at + 0x74, 0xFFFFFFFF);       // no splitter
        Put32(at + 0x158, v);               // its channel's resource
        for (uint32_t i = 0; i < 4; ++i) {  // each sent already but those given
            at[0x78 + (i * 0x38) + 0x1A] = 1;
        }
    }
    for (uint32_t i = 0; i < 2; ++i) {
        uint8_t* const buffer = voice + 0x78 + (i * 0x38);
        Put64(buffer, (uint64_t)samples);
        Put64(buffer + 8, sizeof samples);
        Put32(buffer + 0x14, i == 0 ? 480 : 240);
        buffer[0x1A] = 0;
    }
    Put64(adpcm + 0x60, (uint64_t)samples + kAdpcmCoefficientsAt);  // its coefficients: all 0
    Put64(adpcm + 0x68, 32);
    Put64(adpcm + 0x78, (uint64_t)samples + kAdpcmAt);
    Put64(adpcm + 0x78 + 8, kAdpcmSamples / 14 * 8);
    Put32(adpcm + 0x78 + 0x14, kAdpcmSamples);
    adpcm[0x78 + 0x1A] = 0;
    reply = Update(renderer);
    CHECK(210, reply.result == kSuccess && Get32(update_out) == kRevision15 && Get32(update_out + 0x3C) == kUpdateOut);
    CHECK(211, Get32(update_out + kOutPools) == 5 && Get32(update_out + kOutPools + 0x10) == 0);  // Attached; as it was
    uint64_t played = 0;
    __builtin_memcpy(&played, update_out + kOutVoices, 8);
    CHECK(212, played == 0 && Get32(update_out + kOutVoices + 8) == 0);  // new: nothing yet
    CHECK(213, update_out[kOutEffects] == 3);                            // used
    uint64_t frames = 0;
    __builtin_memcpy(&frames, update_out + kOutRenderInfo, 8);
    CHECK(214, frames == 0);

    // Started: three frames render it all; the next update shows it, the wave buffers sent now.
    // The frames come every 5 ms, so the third comes 10 ms after the first at least.
    const uint64_t started = Ticks();
    CHECK(215, CallCmif(renderer, &plain, 5, 0, 0, 0).result == kSuccess);
    reply = CallCmif(renderer, &plain, 3, 0, 0, 4);
    CHECK(216, reply.result == kSuccess && Get32(reply.out) == 0);  // started
    for (uint32_t v = 0; v < 2; ++v) {
        voice[(v * kVoiceSize) + 8] = 0;
        for (uint32_t i = 0; i < 4; ++i) {
            voice[(v * kVoiceSize) + 0x78 + (i * 0x38) + 0x1A] = 1;
        }
    }
    update_in[kAtEffects + 1] = 0;
    Put32(update_in + kAtPools + 0x10, 5);  // Attached
    Put32(update_in + kAtPools + 0x20 + 0x10, 0);
    for (uint32_t waits = 0; frames < 3; ++waits) {
        CHECK(217, waits < 100 && WaitFor(rendered, 1000000000LL) == kSuccess && ResetSignal(rendered) == kSuccess);
        reply = Update(renderer);
        CHECK(218, reply.result == kSuccess);
        __builtin_memcpy(&frames, update_out + kOutRenderInfo, 8);
    }
    CHECK(226, Ticks() - started >= 19200000 / 100);  // 10 ms of the 19.2 MHz counter
    __builtin_memcpy(&played, update_out + kOutVoices, 8);
    CHECK(219, played == 720 && Get32(update_out + kOutVoices + 8) == 2);
    __builtin_memcpy(&played, update_out + kOutVoices + 0x10, 8);
    CHECK(225, played == kAdpcmSamples && Get32(update_out + kOutVoices + 0x10 + 8) == 1);
    CHECK(220, Get32(update_out + kOutPools) == 0 && update_out[kOutEffects] == 3);

    // Detached as attached, once a frame has passed in which no voice read it.
    CHECK(221, Detach(renderer, rendered));

    // Voice 0 anew, alone, with 240 silent samples in no attached pool: it waits, its samples not
    // counted, until they are attached, then plays them. All its wave buffers are taken again with
    // each update while it waits, so the others are empty.
    __builtin_memset(samples, 0, sizeof samples);
    uint8_t* const buffer = voice + 0x78;
    adpcm[9] = 0;
    voice[8] = 1;
    Put32(buffer + 0x14, 240);
    buffer[0x1A] = 0;
    Put32(buffer + 0x38 + 0x14, 0);
    CHECK(5, Update(renderer).result == kSuccess);
    voice[8] = 0;
    buffer[0x1A] = 1;
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(6, WaitFor(rendered, 1000000000LL) == kSuccess && ResetSignal(rendered) == kSuccess);
        CHECK(7, Update(renderer).result == kSuccess);
        __builtin_memcpy(&played, update_out + kOutVoices, 8);
        CHECK(8, played == 0 && Get32(update_out + kOutVoices + 8) == 0);
    }
    Put32(update_in + kAtPools + 0x10, 4);  // RequestAttach
    CHECK(9, Update(renderer).result == kSuccess && Get32(update_out + kOutPools) == 5);
    Put32(update_in + kAtPools + 0x10, 5);
    for (uint32_t waits = 0; Get32(update_out + kOutVoices + 8) == 0; ++waits) {
        CHECK(23, waits < 100 && WaitFor(rendered, 1000000000LL) == kSuccess && ResetSignal(rendered) == kSuccess);
        CHECK(24, Update(renderer).result == kSuccess);
    }
    __builtin_memcpy(&played, update_out + kOutVoices, 8);
    CHECK(25, played == 240);  // the empty ones are done with a frame later, which may have come

    // Its next buffer looping for ever, the pool stays attached until the game releases the voice.
    uint8_t* const looping = buffer + 0x38;
    looping[0x18] = 1;
    Put32(looping + 0x1C, 0xFFFFFFFF);
    looping[0x1A] = 0;
    CHECK(26, Update(renderer).result == kSuccess);
    looping[0x1A] = 1;
    for (uint32_t i = 0; i < 2; ++i) {
        CHECK(27, WaitFor(rendered, 1000000000LL) == kSuccess && ResetSignal(rendered) == kSuccess);
    }
    Put32(update_in + kAtPools + 0x10, 2);                                                 // RequestDetach
    CHECK(28, Update(renderer).result == kSuccess && Get32(update_out + kOutPools) == 0);  // no answer yet
    voice[9] = 0;
    CHECK(29, Detach(renderer, rendered));
    CHECK(222, CallCmif(renderer, &plain, 6, 0, 0, 0).result == kSuccess);
    reply = CallCmif(renderer, &plain, 3, 0, 0, 4);
    CHECK(223, reply.result == kSuccess && Get32(reply.out) == 1);
    CHECK(224,
          CloseHandle(rendered) == kSuccess && CloseHandle(renderer) == kSuccess && CloseHandle(audren) == kSuccess);
    return 0;
}

// audout:u: its one output, an audio out opened on it (stereo, 48 kHz, PCM16, stopped), two
// buffers appended (300 then 200 samples of 1000 left, -1000 right) and played once started, each
// released in order with the buffer event signalled, the played count and the queue as they end.
// The output follows the renderer's in the dump, checked by check_audio.cmake.
enum { kOutFirst = 300, kOutSecond = 200 };
static int16_t pcm[(kOutFirst + kOutSecond) * 2] __attribute__((aligned(0x40)));
static uint64_t out_buffers[2][5] __attribute__((aligned(0x40)));  // AudioOutBuffer
static uint8_t names[0x100];
static uint64_t released[4];

static uint32_t AudioOut(uint32_t sm) {
    const Req plain = {.type = kCmifRequest};
    const uint32_t audout = GetService(sm, "audout:u");
    CHECK(230, audout != 0);
    Req list = {.type = kCmifRequest, .nb = 1};
    list.b[0] = (Buf){(uint64_t)names, sizeof names};
    Reply reply = CallCmif(audout, &list, 0, 0, 0, 4);
    CHECK(231, reply.result == kSuccess && Get32(reply.out) == 1 && __builtin_memcmp(names, "DeviceOut", 10) == 0);
    __builtin_memset(names, 0, sizeof names);  // the default output: no name
    static uint8_t name_out[0x100];
    uint8_t open_in[0x10] = {0};
    Put32(open_in, 48000);
    open_in[4] = 2;         // two channels
    Put64(open_in + 8, 0);  // the ARUID
    Req open = {.type = kCmifRequest, .send_pid = 1, .ncopies = 1, .na = 1, .nb = 1};
    open.copies[0] = 0xFFFF8001;  // the process
    open.a[0] = (Buf){(uint64_t)names, sizeof names};
    open.b[0] = (Buf){(uint64_t)name_out, sizeof name_out};
    reply = CallCmif(audout, &open, 1, open_in, sizeof open_in, 16);
    CHECK(232, reply.result == kSuccess && reply.nmoves == 1 && __builtin_memcmp(name_out, "DeviceOut", 10) == 0);
    CHECK(233, Get32(reply.out) == 48000 && Get32(reply.out + 4) == 2 && Get32(reply.out + 8) == 2 &&
                   Get32(reply.out + 12) == 1);  // 48 kHz, stereo, PCM16, stopped
    const uint32_t out = reply.moves[0];
    reply = CallCmif(out, &plain, 4, 0, 0, 0);
    CHECK(234, reply.result == kSuccess && reply.ncopies == 1);
    const uint32_t event = reply.copies[0];

    for (uint32_t i = 0; i < kOutFirst + kOutSecond; ++i) {
        pcm[i * 2] = 1000;
        pcm[(i * 2) + 1] = -1000;
    }
    for (uint32_t i = 0; i < 2; ++i) {
        const uint32_t samples = i == 0 ? kOutFirst : kOutSecond;
        out_buffers[i][1] = (uint64_t)(pcm + (i == 0 ? 0 : kOutFirst * 2));
        out_buffers[i][2] = samples * 4;
        out_buffers[i][3] = samples * 4;
        Req append = {.type = kCmifRequest, .na = 1};
        append.a[0] = (Buf){(uint64_t)out_buffers[i], sizeof out_buffers[i]};
        const uint64_t tag = (uint64_t)out_buffers[i];
        CHECK(235, CallCmif(out, &append, 3, &tag, 8, 0).result == kSuccess);
    }
    reply = CallCmif(out, &plain, 9, 0, 0, 4);
    CHECK(236, reply.result == kSuccess && Get32(reply.out) == 2);
    const uint64_t first = (uint64_t)out_buffers[0];
    reply = CallCmif(out, &plain, 6, &first, 8, 1);
    CHECK(237, reply.result == kSuccess && reply.out[0] == 1);
    reply = CallCmif(out, &plain, 0, 0, 0, 4);
    CHECK(238, reply.result == kSuccess && Get32(reply.out) == 1);  // stopped

    // Started: both play out, released in order.
    CHECK(239, CallCmif(out, &plain, 1, 0, 0, 0).result == kSuccess);
    uint32_t count = 0;
    uint64_t tags[2] = {0};
    for (uint32_t waits = 0; count < 2; ++waits) {
        CHECK(240, waits < 100 && WaitFor(event, 1000000000LL) == kSuccess && ResetSignal(event) == kSuccess);
        Req get = {.type = kCmifRequest, .nb = 1};
        get.b[0] = (Buf){(uint64_t)released, sizeof released};
        reply = CallCmif(out, &get, 5, 0, 0, 4);
        CHECK(241, reply.result == kSuccess && count + Get32(reply.out) <= 2);
        for (uint32_t i = 0; i < Get32(reply.out); ++i) {
            tags[count++] = released[i];
        }
    }
    CHECK(242, tags[0] == (uint64_t)out_buffers[0] && tags[1] == (uint64_t)out_buffers[1]);
    reply = CallCmif(out, &plain, 10, 0, 0, 8);
    uint64_t played = 0;
    __builtin_memcpy(&played, reply.out, 8);
    CHECK(243, reply.result == kSuccess && played == kOutFirst + kOutSecond);
    reply = CallCmif(out, &plain, 9, 0, 0, 4);
    CHECK(244, reply.result == kSuccess && Get32(reply.out) == 0);
    reply = CallCmif(out, &plain, 6, &first, 8, 1);
    CHECK(245, reply.result == kSuccess && reply.out[0] == 0);
    const float half = 0.5F;
    CHECK(246, CallCmif(out, &plain, 12, &half, 4, 0).result == kSuccess);
    reply = CallCmif(out, &plain, 13, 0, 0, 4);
    CHECK(247, reply.result == kSuccess && Get32(reply.out) == 0x3F000000);
    CHECK(248, CallCmif(out, &plain, 2, 0, 0, 0).result == kSuccess);
    reply = CallCmif(out, &plain, 0, 0, 0, 4);
    CHECK(249, reply.result == kSuccess && Get32(reply.out) == 1);
    CHECK(250, CloseHandle(event) == kSuccess && CloseHandle(out) == kSuccess && CloseHandle(audout) == kSuccess);
    return 0;
}

// hwopus: the work buffer's size as the console's, a decoder opened on a transfer memory of it, and
// a packet (20 ms of stereo at 48 kHz, made by libopus 1.5.2's encoder from two sines) decoded
// with a reset, twice, to the same samples; then a multistream decoder of one stereo stream, which
// decodes the same packet to the same samples.
static const uint8_t kOpusPacket[80] = {
    0x7C, 0xAC, 0x95, 0x01, 0xF0, 0x98, 0x01, 0xB0, 0x53, 0xBA, 0x5E, 0xEF, 0x27, 0x56, 0x19, 0x96,
    0x5B, 0xD8, 0xB1, 0x3C, 0xC8, 0x96, 0x94, 0xF3, 0x04, 0xF0, 0x0C, 0x8F, 0x89, 0x11, 0x2D, 0xB3,
    0x11, 0x0E, 0x8D, 0xF8, 0x80, 0xE0, 0x7F, 0xFF, 0xA8, 0x1C, 0x55, 0xD3, 0x2B, 0xE7, 0xC7, 0x5F,
    0x77, 0x97, 0x2B, 0x8E, 0xF8, 0xA4, 0x6D, 0x00, 0x2D, 0x71, 0xC0, 0xB3, 0x45, 0x23, 0x29, 0xDA,
    0x1B, 0x75, 0x58, 0xCF, 0x65, 0x82, 0x64, 0xC1, 0x0A, 0x2B, 0x56, 0x8A, 0x17, 0x0D, 0xCF, 0x65,
};
enum {
    kOpusSingleSize = 0xD46C,  // the decoder's state for 2 channels, 0x600, and a 40 ms frame of 2 channels
    kOpusMultiSize = 0x13578,  // one stereo stream's state, 1500 bytes rounded to 0x600, the frame
};
static uint8_t opus_work[0xE000] __attribute__((aligned(0x1000)));
static uint8_t opus_multi_work[0x14000] __attribute__((aligned(0x1000)));
static uint8_t opus_in[8 + sizeof kOpusPacket];
static int16_t decoded[3][960 * 2];

// Decodes the packet with a reset into `to` (command 6 or 7) -> 0 or the failed check.
static uint32_t DecodeOpus(uint32_t decoder, uint32_t command, int16_t* to) {
    Req decode = {.type = kCmifRequest, .na = 1, .nb = 1};
    decode.a[0] = (Buf){(uint64_t)opus_in, sizeof opus_in};
    decode.b[0] = (Buf){(uint64_t)to, sizeof decoded[0]};
    const uint8_t reset = 1;
    const Reply reply = CallCmif(decoder, &decode, command, &reset, 1, 16);
    CHECK(183, reply.result == kSuccess && Get32(reply.out) == sizeof opus_in && Get32(reply.out + 4) == 960);
    uint64_t sum = 0;
    uint32_t peak = 0;
    for (uint32_t i = 0; i < 960 * 2; ++i) {
        const int32_t sample = to[i];
        sum += (uint64_t)((int64_t)sample * sample);
        peak = (uint32_t)(sample < 0 ? -sample : sample) > peak ? (uint32_t)(sample < 0 ? -sample : sample) : peak;
    }
    CHECK(184, sum / (960 * 2) > 100000 && peak < 32767);  // sound, not clipped
    return 0;
}

static uint32_t Opus(uint32_t sm) {
    const uint32_t hwopus = GetService(sm, "hwopus");
    CHECK(180, hwopus != 0);
    const Req plain = {.type = kCmifRequest};
    const int32_t single[3] = {48000, 2, sizeof opus_work};
    Reply reply = CallCmif(hwopus, &plain, 1, single, 8, 4);
    CHECK(181, reply.result == kSuccess && Get32(reply.out) == kOpusSingleSize);
    uint32_t transfer = 0;
    CHECK(182, CreateTransferMemory(&transfer, (uint64_t)opus_work, sizeof opus_work, 0) == kSuccess);
    Req open = {.type = kCmifRequest, .ncopies = 1};
    open.copies[0] = transfer;
    reply = CallCmif(hwopus, &open, 0, single, sizeof single, 0);
    CHECK(182, reply.result == kSuccess && reply.nmoves == 1 && CloseHandle(transfer) == kSuccess);
    const uint32_t decoder = reply.moves[0];
    opus_in[3] = sizeof kOpusPacket;  // the size, big-endian; the final range 0
    __builtin_memcpy(opus_in + 8, kOpusPacket, sizeof kOpusPacket);
    uint32_t failed = DecodeOpus(decoder, 6, decoded[0]);
    if (failed == 0) {
        failed = DecodeOpus(decoder, 6, decoded[1]);
    }
    if (failed != 0) {
        return failed;
    }
    CHECK(185, __builtin_memcmp(decoded[0], decoded[1], sizeof decoded[0]) == 0);

    static uint8_t multi[0x110];  // OpusMultiStreamParameters: one stereo stream, channels 0 and 1
    const int32_t fields[4] = {48000, 2, 1, 1};
    __builtin_memcpy(multi, fields, sizeof fields);
    multi[0x10] = 0;
    multi[0x11] = 1;
    Req pointer = {.type = kCmifRequest, .nx = 1};
    pointer.x[0] = (Buf){(uint64_t)multi, sizeof multi};
    reply = CallCmif(hwopus, &pointer, 3, 0, 0, 4);
    CHECK(186, reply.result == kSuccess && Get32(reply.out) == kOpusMultiSize);
    CHECK(187, CreateTransferMemory(&transfer, (uint64_t)opus_multi_work, sizeof opus_multi_work, 0) == kSuccess);
    Req open_multi = {.type = kCmifRequest, .ncopies = 1, .nx = 1};
    open_multi.copies[0] = transfer;
    open_multi.x[0] = (Buf){(uint64_t)multi, sizeof multi};
    const uint32_t multi_size = sizeof opus_multi_work;
    reply = CallCmif(hwopus, &open_multi, 2, &multi_size, 4, 0);
    CHECK(187, reply.result == kSuccess && reply.nmoves == 1 && CloseHandle(transfer) == kSuccess);
    const uint32_t multi_decoder = reply.moves[0];
    failed = DecodeOpus(multi_decoder, 7, decoded[2]);
    if (failed != 0) {
        return failed;
    }
    CHECK(188, __builtin_memcmp(decoded[0], decoded[2], sizeof decoded[0]) == 0);
    CHECK(189, CloseHandle(multi_decoder) == kSuccess && CloseHandle(decoder) == kSuccess &&
                   CloseHandle(hwopus) == kSuccess);
    return 0;
}

// A new storage of `size` bytes of the applet creator (object 1 of the domain `am`), holding `bytes`.
static uint32_t NewStorage(uint32_t am, const void* bytes, uint64_t size) {
    const uint32_t storage = CallDomain(am, 1, 10, &size, 8, 0).object;
    const uint32_t accessor = CallDomain(am, storage, 0, 0, 0, 0).object;
    const uint64_t start = 0;
    Req write = {.type = kCmifRequest, .na = 1};
    write.a[0] = (Buf){(uint64_t)bytes, size};
    const uint32_t written = CallDomainWith(am, &write, accessor, 10, &start, 8, 0).result;
    return accessor != 0 && written == kSuccess ? storage : 0;
}

// The controller applet as nn::hid::ShowControllerSupport runs it, for one player, who has a controller:
// headless it ends at once. Returns 0, or the number of the check that failed.
static uint32_t ControllerApplet(uint32_t creator) {
    const Req plain = {.type = kCmifRequest};
    const Req control = {.type = kCmifControl};
    CHECK(260, CallCmif(creator, &control, 0, 0, 0, 4).result == kSuccess);  // a domain, the creator its object 1
    const struct {
        uint32_t applet;
        uint32_t mode;
        uint64_t thread;
    } controllers = {0x0C, 0, 0};
    Reply reply = CallDomain(creator, 1, 3, &controllers, sizeof controllers, 0);
    CHECK(261, reply.result == kSuccess && reply.objects == 1);
    const uint32_t applet = reply.object;
    reply = CallDomain(creator, applet, 0, 0, 0, 0);
    CHECK(262, reply.result == kSuccess && reply.ncopies == 1 && Poll(reply.copies[0]) == kTimedOut);
    const uint32_t ended = reply.copies[0];
    static const uint32_t common[8] = {1, 0x20, 9};
    static const struct {
        uint32_t size;
        uint32_t asked_size;
        uint8_t flags[2];
        uint8_t mode;
        uint8_t caller;
        uint32_t styles;
        uint32_t hold;
    } opened = {0x14, 0x430, {0, 0}, 0, 0, 1, 0};
    static const uint8_t asked[0x430] = {1, 1, 1, 1, 1, 0};
    const void* const arguments[3] = {common, &opened, asked};
    const uint64_t sizes[3] = {sizeof common, sizeof opened, sizeof asked};
    for (int i = 0; i < 3; ++i) {
        Req push = plain;
        push.nobjects = 1;
        push.objects[0] = NewStorage(creator, arguments[i], sizes[i]);
        CHECK(263, push.objects[0] != 0 && CallDomainWith(creator, &push, applet, 100, 0, 0, 0).result == kSuccess);
    }
    CHECK(264, CallDomain(creator, applet, 101, 0, 0, 0).result == kAmNoData);
    static const uint64_t zeros[4];
    CHECK(265, CallDomain(creator, applet, 90, zeros, sizeof zeros, 0).result == kSuccess &&
                   CallDomain(creator, applet, 10, 0, 0, 0).result == kSuccess);
    CHECK(266, WaitFor(ended, 1000000000LL) == kSuccess && CallDomain(creator, applet, 30, 0, 0, 0).result == kSuccess);
    reply = CallDomain(creator, applet, 101, 0, 0, 0);
    CHECK(267, reply.result == kSuccess && reply.objects == 1);
    const uint32_t accessor = CallDomain(creator, reply.object, 0, 0, 0, 0).object;
    uint32_t answer[3] = {~0U, ~0U, ~0U};
    Req read = {.type = kCmifRequest, .nb = 1};
    read.b[0] = (Buf){(uint64_t)answer, sizeof answer};
    const uint64_t start = 0;
    CHECK(268, CallDomainWith(creator, &read, accessor, 11, &start, 8, 0).result == kSuccess);
    CHECK(269, answer[0] == 1 && answer[1] == 0 && answer[2] == 0);  // one player, No1, not cancelled
    CHECK(270, CallDomain(creator, applet, 101, 0, 0, 0).result == kAmNoData && CloseHandle(ended) == kSuccess);
    return 0;
}

int main(void) {
    const Req plain = {.type = kCmifRequest};
    const Pair sm = ConnectToNamedPort("sm:");
    CHECK(1, sm.result == kSuccess);

    // sm: hands out what the NPDM lists, a '*' standing for any end; nothing else, even a name
    // that starts like a listed one.
    const uint32_t biwatest = GetService(sm.value, "biwatest");
    CHECK(2, biwatest != 0);
    Req get = {0};
    const uint64_t privileged = ServiceName("pctl:s");
    Reply denied = CallTipc(sm.value, &get, 1, &privileged, 8);
    // A refused TIPC GetServiceHandle keeps its move handle, 0: the SDK reads the result after it.
    CHECK(3, denied.svc == kSuccess && denied.result == kSmNotAllowed && denied.nmoves == 1 && denied.moves[0] == 0);
    const uint64_t unlisted = ServiceName("time:a");
    denied = CallTipc(sm.value, &get, 1, &unlisted, 8);
    CHECK(4, denied.result == kSmNotAllowed);

    // apm: docked, so Boost; the configuration of each mode is the console's default until set,
    // and a set one is the system's, so a second session sees it.
    const uint32_t apm = GetService(sm.value, "apm");
    CHECK(10, apm != 0);
    Reply reply = CallCmif(apm, &plain, 1, 0, 0, 4);
    CHECK(11, reply.svc == kSuccess && reply.result == kSuccess && U32(&reply) == kBoost);
    reply = CallCmif(apm, &plain, 0, 0, 0, 0);
    CHECK(12, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t session = reply.moves[0];
    const uint32_t normal = kNormal;
    const uint32_t boost = kBoost;
    reply = CallCmif(session, &plain, 1, &normal, 4, 4);
    CHECK(13, reply.result == kSuccess && U32(&reply) == kDefaultConfiguration);
    reply = CallCmif(session, &plain, 1, &boost, 4, 4);
    CHECK(14, reply.result == kSuccess && U32(&reply) == kDefaultConfiguration);
    const uint32_t set[2] = {kBoost, kDockedConfiguration};
    CHECK(15, CallCmif(session, &plain, 0, set, 8, 0).result == kSuccess);
    reply = CallCmif(apm, &plain, 0, 0, 0, 0);
    CHECK(16, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t other = reply.moves[0];
    reply = CallCmif(other, &plain, 1, &boost, 4, 4);
    CHECK(17, U32(&reply) == kDockedConfiguration);
    reply = CallCmif(other, &plain, 1, &normal, 4, 4);
    CHECK(18, U32(&reply) == kDefaultConfiguration);
    reply = CallCmif(apm, &plain, 6, 0, 0, 1);
    CHECK(19, reply.result == kSuccess && reply.out[0] == 0);
    const uint8_t enable = 1;
    CHECK(20, CallCmif(session, &plain, 2, &enable, 1, 0).result == kSuccess);
    reply = CallCmif(apm, &plain, 6, 0, 0, 1);
    CHECK(21, reply.out[0] == 1);
    CHECK(22, CloseHandle(other) == kSuccess && CloseHandle(session) == kSuccess);

    // appletOE: the proxy, for the client's process ID and its process's handle.
    const uint32_t applet = GetService(sm.value, "appletOE");
    CHECK(30, applet != 0);
    Req open = {.type = kCmifRequest, .send_pid = 1, .ncopies = 1};
    open.copies[0] = 0xFFFF8001;
    const uint64_t reserved = 0;
    reply = CallCmif(applet, &open, 0, &reserved, 8, 0);
    CHECK(31, reply.svc == kSuccess && reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t proxy = reply.moves[0];
    const uint32_t functions = Interface(proxy, 20);
    const uint32_t creator = Interface(proxy, 11);
    const uint32_t state = Interface(proxy, 0);
    const uint32_t self = Interface(proxy, 1);
    const uint32_t window = Interface(proxy, 2);
    CHECK(32, functions != 0 && creator != 0 && state != 0 && self != 0 && window != 0);
    CHECK(33, Interface(proxy, 3) != 0 && Interface(proxy, 4) != 0 && Interface(proxy, 1000) != 0);

    // A library applet may be started, and one is: the controllers'.
    reply = CallCmif(self, &plain, 9, 0, 0, 0);
    CHECK(259, reply.result == kSuccess && reply.ncopies == 1 && Poll(reply.copies[0]) == kSuccess &&
                   CloseHandle(reply.copies[0]) == kSuccess);
    const uint32_t applet_failed = ControllerApplet(creator);
    if (applet_failed != 0) {
        return applet_failed;
    }

    // The first message says the focus came; the event is clear once it is taken.
    reply = CallCmif(state, &plain, 0, 0, 0, 0);
    CHECK(34, reply.result == kSuccess && reply.ncopies == 1);
    const uint32_t messages = reply.copies[0];
    CHECK(35, Poll(messages) == kSuccess);
    reply = CallCmif(state, &plain, 1, 0, 0, 4);
    CHECK(36, reply.result == kSuccess && U32(&reply) == kFocusStateChanged);
    CHECK(37, Poll(messages) == kTimedOut && CallCmif(state, &plain, 1, 0, 0, 4).result == kAmNoMessage);
    reply = CallCmif(state, &plain, 9, 0, 0, 1);
    CHECK(38, reply.result == kSuccess && reply.out[0] == kInFocus);

    // The launch parameters: the launcher's account preselection of the one user, once; nothing in
    // the user channel.
    const uint32_t preselected_kind = 2, user_channel = 1;
    reply = CallCmif(functions, &plain, 1, &preselected_kind, 4, 0);
    CHECK(39, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t storage = reply.moves[0];
    const uint32_t accessor = Interface(storage, 0);
    reply = CallCmif(accessor, &plain, 0, 0, 0, 8);
    CHECK(42, accessor != 0 && reply.result == kSuccess && U64(&reply) == 0x88);
    static uint32_t preselection[6];
    Req read = {.type = kCmifRequest, .nb = 1};
    read.b[0] = (Buf){(uint64_t)preselection, sizeof preselection};
    const uint64_t start = 0;
    reply = CallCmif(accessor, &read, 11, &start, 8, 0);
    CHECK(43, reply.result == kSuccess && preselection[0] == 0xC79497CA && preselection[1] == 1 &&
                  (preselection[2] | preselection[3] | preselection[4] | preselection[5]) != 0);
    CHECK(44, CallCmif(functions, &plain, 1, &preselected_kind, 4, 0).result == kAmNoData &&
                  CallCmif(functions, &plain, 1, &user_channel, 4, 0).result == kAmNoData);
    CHECK(45, CloseHandle(accessor) == kSuccess && CloseHandle(storage) == kSuccess);
    reply = CallCmif(functions, &plain, 21, 0, 0, 8);
    CHECK(46, reply.result == kSuccess && U64(&reply) == 0x53552D6E65ULL);  // "en-US"

    // Docked, in am's modes as in apm's.
    reply = CallCmif(state, &plain, 5, 0, 0, 1);
    CHECK(40, reply.result == kSuccess && reply.out[0] == kDocked);
    reply = CallCmif(state, &plain, 6, 0, 0, 4);
    const uint32_t am_mode = U32(&reply);
    reply = CallCmif(apm, &plain, 1, 0, 0, 4);
    CHECK(41, am_mode == kBoost && U32(&reply) == am_mode);

    // What the SDK's oe initialization sets and asks for; the events it gets are not signaled.
    CHECK(50, CallCmif(state, &plain, 900, 0, 0, 0).result == kSuccess);
    reply = CallCmif(window, &plain, 1, 0, 0, 8);
    CHECK(51, reply.result == kSuccess && U64(&reply) == kProcessId);
    CHECK(52, CallCmif(window, &plain, 10, 0, 0, 0).result == kSuccess);
    const uint8_t focus_handling[3] = {0, 0, 1};
    CHECK(53, CallCmif(self, &plain, 13, focus_handling, 3, 0).result == kSuccess);
    const uint8_t suspending = 0;
    CHECK(54, CallCmif(self, &plain, 16, &suspending, 1, 0).result == kSuccess);
    reply = CallCmif(self, &plain, 91, 0, 0, 0);
    CHECK(55, reply.result == kSuccess && reply.ncopies == 1 && Poll(reply.copies[0]) == kTimedOut);
    reply = CallCmif(functions, &plain, 130, 0, 0, 0);
    CHECK(56, reply.result == kSuccess && reply.ncopies == 1 && Poll(reply.copies[0]) == kTimedOut);
    reply = CallCmif(functions, &plain, 210, 0, 0, 0);
    CHECK(47, reply.result == kSuccess && reply.ncopies == 1 && Poll(reply.copies[0]) == kTimedOut);
    // What an application's main sets next: the mode change notifications, the restart message,
    // and LockExit; none has anything to show yet.
    const uint8_t on = 1;
    CHECK(57, CallCmif(self, &plain, 11, &on, 1, 0).result == kSuccess &&
                  CallCmif(self, &plain, 12, &on, 1, 0).result == kSuccess);
    CHECK(58, CallCmif(self, &plain, 14, &on, 1, 0).result == kSuccess &&
                  CallCmif(self, &plain, 1, 0, 0, 0).result == kSuccess);
    // The idle time's extension, 0 until set, and UnlockExit.
    reply = CallCmif(self, &plain, 63, 0, 0, 4);
    CHECK(48, reply.result == kSuccess && U32(&reply) == 0);
    const uint32_t extended = 2;
    CHECK(49, CallCmif(self, &plain, 62, &extended, 4, 0).result == kSuccess &&
                  CallCmif(self, &plain, 2, 0, 0, 0).result == kSuccess);
    reply = CallCmif(self, &plain, 63, 0, 0, 4);
    CHECK(49, U32(&reply) == 2);
    CHECK(59, CloseHandle(proxy) == kSuccess && CloseHandle(applet) == kSuccess && CloseHandle(apm) == kSuccess);

    // What the SDK's initialization does with aoc:u (gets it; opening a user checks its mounts),
    // ectx:aw (makes it a domain) and pctl (a service for its process ID, initialized).
    const uint32_t aoc = GetService(sm.value, "aoc:u");
    const Req aoc_pid = {.type = kCmifRequest, .send_pid = 1};
    const uint64_t aoc_zero = 0;
    CHECK(60, aoc != 0 && CallCmif(aoc, &aoc_pid, 50, &aoc_zero, 8, 0).result == kSuccess);
    reply = CallCmif(aoc, &aoc_pid, 2, &aoc_zero, 8, 4);  // no add-on content in the work folder
    CHECK(69, reply.result == kSuccess && U32(&reply) == 0 && CloseHandle(aoc) == kSuccess);
    const uint32_t ectx = GetService(sm.value, "ectx:aw");
    CHECK(61, ectx != 0);
    const Req control = {.type = kCmifControl};
    reply = CallCmif(ectx, &control, 0, 0, 0, 4);
    CHECK(62, reply.result == kSuccess && U32(&reply) == 1 && CloseHandle(ectx) == kSuccess);
    const uint32_t pctl = GetService(sm.value, "pctl");
    CHECK(63, pctl != 0);
    const Req with_pid = {.type = kCmifRequest, .send_pid = 1};
    reply = CallCmif(pctl, &with_pid, 1, &reserved, 8, 0);
    CHECK(64, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t parental = reply.moves[0];
    CHECK(65, CallCmif(parental, &plain, 1, 0, 0, 0).result == kSuccess);
    CHECK(66, CloseHandle(parental) == kSuccess && CloseHandle(pctl) == kSuccess);

    // prepo:u: play reports, accepted, for no user and for one.
    const uint32_t prepo = GetService(sm.value, "prepo:u");
    static const char event[] = "event";
    static const uint8_t report[4] = {0xDE, 0, 0, 0};
    Req save = {.type = kCmifRequest, .send_pid = 1, .na = 1, .nx = 1};
    save.x[0] = (Buf){(uint64_t)event, sizeof event};
    save.a[0] = (Buf){(uint64_t)report, sizeof report};
    const uint64_t of_user[3] = {1, 0, 0};
    CHECK(67, prepo != 0 && CallCmif(prepo, &save, 10104, &reserved, 8, 0).result == kSuccess);
    CHECK(68, CallCmif(prepo, &save, 10105, of_user, sizeof of_user, 0).result == kSuccess &&
                  CloseHandle(prepo) == kSuccess);

    // time:u: a time zone service, and the shared memory with the clocks.
    const uint32_t time = GetService(sm.value, "time:u");
    CHECK(70, time != 0);
    reply = CallCmif(time, &plain, 3, 0, 0, 0);
    CHECK(71, reply.result == kSuccess && reply.nmoves == 1);
    // A moment on the host's calendar (ToCalendarTimeWithMyRule): 2025-12-23 03:04:05 UTC, a Tuesday,
    // whatever the host's time zone, whose offset the calendar gives; and one no calendar has.
    const uint32_t zone = reply.moves[0];
    const int64_t moment = 1766459045;
    reply = CallCmif(zone, &plain, 101, &moment, 8, 0x20);
    int16_t year;
    int32_t weekday, year_day, offset;
    __builtin_memcpy(&year, reply.out, 2);
    __builtin_memcpy(&weekday, reply.out + 8, 4);
    __builtin_memcpy(&year_day, reply.out + 12, 4);
    __builtin_memcpy(&offset, reply.out + 0x1C, 4);
    const int64_t local = moment + offset, day = local / 86400 - 20445;  // from 2025-12-23
    CHECK(73, reply.result == kSuccess && offset > -86400 && offset < 86400 && year == 2025 && reply.out[2] == 12);
    CHECK(74, reply.out[3] == 23 + day && weekday == 2 + day && year_day == 356 + day);
    CHECK(75, reply.out[4] * 3600 + reply.out[5] * 60 + reply.out[6] == local % 86400 && reply.out[0x10] != 0 &&
                  reply.out[0x17] == 0);
    const int64_t never = 0x7FFFFFFFFFFFFFFF;
    CHECK(76, CallCmif(zone, &plain, 101, &never, 8, 0x20).result == kTimeOverflow && CloseHandle(zone) == kSuccess);
    reply = CallCmif(time, &plain, 20, 0, 0, 0);
    CHECK(72, reply.result == kSuccess && reply.ncopies == 1);
    uint32_t clocks = reply.copies[0];

    // svcMapSharedMemory's refusals: misaligned, empty or another size, a permission other than R,
    // something else than shared memory, the heap region or outside the address space, pages in use.
    const uint64_t at = 0x1100000000ULL;  // in the ASLR region, outside the heap and alias regions
    const uint64_t elsewhere = at + 0x10000;
    CHECK(80, MapShared(clocks, at + 0x10, 0x1000, kRead) == kInvalidAddress);
    CHECK(81, MapShared(clocks, at, 0, kRead) == kInvalidSize && MapShared(clocks, at, 0x2000, kRead) == kInvalidSize);
    CHECK(82, MapShared(clocks, at, 0x1000, kReadWrite) == kInvalidNewMemoryPermission &&
                  MapShared(clocks, at, 0x1000, 0) == kInvalidNewMemoryPermission &&
                  MapShared(clocks, at, 0x1000, 5) == kInvalidNewMemoryPermission);
    CHECK(83, MapShared(0x1234, at, 0x1000, kRead) == kInvalidHandle &&
                  MapShared(time, at, 0x1000, kRead) == kInvalidHandle);
    CHECK(84, MapShared(clocks, 0x1200000000ULL, 0x1000, kRead) == kInvalidMemoryRegion &&
                  MapShared(clocks, 0x10000, 0x1000, kRead) == kInvalidMemoryRegion);
    CHECK(85, MapShared(clocks, 0x1000000000ULL, 0x1000, kRead) == kInvalidCurrentMemory);  // the first module
    CHECK(86, Query(at).state == kStateFree);

    // Mapped read-only: Shared pages with the clocks, each object current in the copy its counter
    // says, every one on the same nonzero clock source. The user clock reads the host's time.
    CHECK(90, MapShared(clocks, at, 0x1000, kRead) == kSuccess);
    const MemoryInfo shared = Query(at);
    CHECK(91, shared.state == kStateShared && shared.permission == kRead && shared.base == at && shared.size == 0x1000);
    const volatile uint32_t* counters = (const volatile uint32_t*)at;
    CHECK(92, counters[0] == 1 && counters[0x38 / 4] == 1 && counters[0x80 / 4] == 1 && counters[0xC8 / 4] == 1);
    const uint64_t source[2] = {Load64(at + 0x20 + 8), Load64(at + 0x20 + 16)};  // the steady clock's
    CHECK(93, (source[0] | source[1]) != 0);
    CHECK(94, Load64(at + 0x60 + 16) == source[0] && Load64(at + 0x60 + 24) == source[1] &&
                  Load64(at + 0xA8 + 16) == source[0] && Load64(at + 0xA8 + 24) == source[1]);
    const uint64_t steady_seconds = (Load64(at + 0x20) + Ticks() * 625 / 12) / 1000000000ULL;
    const int64_t utc = (int64_t)Load64(at + 0x60) + (int64_t)steady_seconds;
    reply = CallCmif(biwatest, &plain, 12, 0, 0, 0);
    const int64_t host_utc = (int64_t)U64(&reply);
    CHECK(95, reply.result == kSuccess && utc - host_utc <= 60 && host_utc - utc <= 60);
    // Both system clocks were set moments ago on the steady clock, which counts with the counter.
    CHECK(96, steady_seconds - Load64(at + 0x68) <= 60 && steady_seconds - Load64(at + 0xA8 + 8) <= 60);
    CHECK(97, ((const volatile uint8_t*)at)[0xCC + 1] == 0);  // automatic correction off
    // Newer SDKs read the steady clock from its adjustment instead (none here): on the same source,
    // or a system clock would read 0, 1970.
    CHECK(98,
          counters[0xD0 / 4] == 1 && Load64(at + 0x110 + 0x28) == source[0] && Load64(at + 0x110 + 0x30) == source[1]);
    CHECK(99, Load64(at + 0x110 + 8) == 0 && Load64(at + 0x110 + 0x18) == Load64(at + 0x20) &&
                  Load64(at + 0x110 + 0x20) == Load64(at + 0x20));

    // The memory stays mapped when its handle closes; another handle names the same memory.
    CHECK(100, CloseHandle(clocks) == kSuccess && counters[0] == 1 && Query(at).state == kStateShared);
    reply = CallCmif(time, &plain, 20, 0, 0, 0);
    CHECK(101, reply.result == kSuccess && reply.ncopies == 1);
    clocks = reply.copies[0];

    // svcUnmapSharedMemory: its size, where it is mapped; then the pages are Free, and the memory
    // maps again elsewhere with the same bytes.
    CHECK(110, UnmapShared(clocks, at, 0x2000) == kInvalidSize &&
                   UnmapShared(clocks, elsewhere, 0x1000) == kInvalidCurrentMemory);
    CHECK(111,
          UnmapShared(clocks, at + 8, 0x1000) == kInvalidAddress && UnmapShared(0x1234, at, 0x1000) == kInvalidHandle);
    const uint64_t user_offset = Load64(at + 0x60);
    CHECK(112, UnmapShared(clocks, at, 0x1000) == kSuccess && Query(at).state == kStateFree);
    CHECK(113, UnmapShared(clocks, at, 0x1000) == kInvalidCurrentMemory);
    CHECK(114, MapShared(clocks, elsewhere, 0x1000, kRead) == kSuccess && Load64(elsewhere + 0x60) == user_offset);
    CHECK(115, ((const volatile uint32_t*)elsewhere)[0] == 1 && UnmapShared(clocks, elsewhere, 0x1000) == kSuccess);
    CHECK(116, CloseHandle(clocks) == kSuccess && CloseHandle(time) == kSuccess);

    // A transfer memory a service keeps (biwatest's holder): the pages stay lent after the
    // process's handle closes, until the service lets it go.
    lent[0] = 0x5A;
    uint32_t transfer = 0;
    CHECK(120, CreateTransferMemory(&transfer, (uint64_t)lent, sizeof lent, kRead) == kSuccess);
    Req give = {.type = kCmifRequest, .ncopies = 1};
    give.copies[0] = transfer;
    reply = CallCmif(biwatest, &give, 13, 0, 0, 0);
    CHECK(121, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t holder = reply.moves[0];
    reply = CallCmif(holder, &plain, 0, 0, 0, 20);
    uint64_t held_size = 0;
    __builtin_memcpy(&held_size, reply.out + 8, 8);
    CHECK(122, reply.result == kSuccess && U64(&reply) == (uint64_t)lent && held_size == sizeof lent &&
                   Get32(reply.out + 16) == kRead);
    CHECK(123, CloseHandle(transfer) == kSuccess && Query((uint64_t)lent).attribute == kLocked && lent[0] == 0x5A);
    CHECK(124, Query((uint64_t)lent).permission == kRead && CloseHandle(holder) == kSuccess);
    CHECK(125, Query((uint64_t)lent).attribute == 0 && Query((uint64_t)lent).permission == kReadWrite);
    lent[1] = 0xA5;

    // set: the language and region, and the languages as many as the client's buffer holds.
    const uint64_t zero = 0;
    const uint32_t settings = GetService(sm.value, "set");
    reply = CallCmif(settings, &plain, 0, 0, 0, 8);
    CHECK(130, reply.result == kSuccess && U64(&reply) == 0x53552D6E65ULL);  // "en-US"
    static uint64_t codes[20];
    Req languages = {.type = kCmifRequest, .nc = 1, .nsizes = 1};
    languages.c[0] = (Buf){(uint64_t)codes, sizeof codes};
    languages.out_sizes[0] = sizeof codes;
    reply = CallCmif(settings, &languages, 1, 0, 0, 4);
    CHECK(131, reply.result == kSuccess && Get32(reply.out) == 15 && codes[0] == 0x616A &&
                   codes[1] == 0x53552D6E65ULL && codes[14] == 0x3931342D7365ULL);  // "ja", "en-US", "es-419"
    languages.out_sizes[0] = 3 * 8;
    reply = CallCmif(settings, &languages, 1, 0, 0, 4);
    CHECK(132, reply.result == kSuccess && Get32(reply.out) == 3 && reply.x_size[0] == 3 * 8);
    reply = CallCmif(settings, &plain, 3, 0, 0, 4);
    CHECK(133, reply.result == kSuccess && Get32(reply.out) == 15);
    reply = CallCmif(settings, &plain, 4, 0, 0, 4);
    CHECK(134, reply.result == kSuccess && Get32(reply.out) == 1 && CloseHandle(settings) == kSuccess);  // USA

    // acc:u0: one user, not all zeros, open, the last opened, with its profile.
    const uint32_t acc = GetService(sm.value, "acc:u0");
    CHECK(140, CallCmif(acc, &with_pid, 100, &zero, 8, 0).result == kSuccess &&
                   CallCmif(acc, &with_pid, 140, &zero, 8, 0).result == kSuccess &&
                   CallCmif(acc, &with_pid, 160, &zero, 8, 0).result == kSuccess);
    reply = CallCmif(acc, &plain, 150, 0, 0, 1);
    CHECK(139, reply.result == kSuccess && reply.out[0] == 0);
    reply = CallCmif(acc, &plain, 0, 0, 0, 4);
    CHECK(141, reply.result == kSuccess && Get32(reply.out) == 1);
    reply = CallCmif(acc, &plain, 4, 0, 0, 16);
    uint64_t user[2];
    __builtin_memcpy(user, reply.out, 16);
    CHECK(142, reply.result == kSuccess && (user[0] | user[1]) != 0);
    static uint64_t users[16];
    Req list = {.type = kCmifRequest, .nc = 1, .nsizes = 1};
    list.c[0] = (Buf){(uint64_t)users, sizeof users};
    list.out_sizes[0] = sizeof users;
    for (uint32_t command = 2; command <= 3; ++command) {  // ListAllUsers, ListOpenUsers
        __builtin_memset(users, 0xFF, sizeof users);
        reply = CallCmif(acc, &list, command, 0, 0, 0);
        int rest_zero = 1;
        for (int i = 2; i < 16; ++i) rest_zero &= users[i] == 0;
        CHECK(143, reply.result == kSuccess && users[0] == user[0] && users[1] == user[1] && rest_zero);
    }
    reply = CallCmif(acc, &plain, 1, user, 16, 1);
    CHECK(144, reply.result == kSuccess && reply.out[0] == 1);
    const uint64_t stranger[2] = {user[0] ^ 1, user[1]};
    reply = CallCmif(acc, &plain, 1, stranger, 16, 1);
    CHECK(145, reply.result == kSuccess && reply.out[0] == 0);
    reply = CallCmif(acc, &plain, 101, user, 16, 0);
    CHECK(138, reply.result == kSuccess && reply.nmoves == 1 && CloseHandle(reply.moves[0]) == kSuccess);
    reply = CallCmif(acc, &plain, 5, user, 16, 0);
    CHECK(146, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t profile = reply.moves[0];
    static uint8_t user_data[0x80];
    Req with_data = {.type = kCmifRequest, .nc = 1};
    with_data.c[0] = (Buf){(uint64_t)user_data, sizeof user_data};
    reply = CallCmif(profile, &with_data, 0, 0, 0, 0x38);
    CHECK(147, reply.result == kSuccess && __builtin_memcmp(reply.out, user, 16) == 0 && reply.nx == 1 &&
                   reply.x_size[0] == 0x80 && __builtin_memcmp(reply.out + 0x18, "Player\0", 7) == 0);
    reply = CallCmif(profile, &plain, 1, 0, 0, 0x38);
    CHECK(148, reply.result == kSuccess && __builtin_memcmp(reply.out, user, 16) == 0);
    reply = CallCmif(profile, &plain, 10, 0, 0, 4);
    const uint32_t image_size = Get32(reply.out);
    static uint8_t image[0x400];
    Req load = {.type = kCmifRequest, .nb = 1};
    load.b[0] = (Buf){(uint64_t)image, sizeof image};
    reply = CallCmif(profile, &load, 11, 0, 0, 4);
    CHECK(149, reply.result == kSuccess && image_size > 4 && Get32(reply.out) == image_size && image[0] == 0xFF &&
                   image[1] == 0xD8 && image[image_size - 2] == 0xFF && image[image_size - 1] == 0xD9);  // a JPEG
    CHECK(150, CloseHandle(profile) == kSuccess && CloseHandle(acc) == kSuccess);

    // pl:u: the shared fonts, every type loaded, in a memory mapped read-only, each font a TrueType
    // one (sfnt version 1.0) of its size, after the header of a decoded font: its marker, then its
    // size XOR the key, big-endian.
    const uint32_t pl = GetService(sm.value, "pl:u");
    CHECK(160, pl != 0);
    reply = CallCmif(pl, &plain, 4, 0, 0, 0);
    CHECK(161, reply.result == kSuccess && reply.ncopies == 1);
    const uint32_t fonts = reply.copies[0];
    CHECK(162, MapShared(fonts, at, kFontMemorySize, kRead) == kSuccess);
    uint32_t offsets[6], sizes[6];
    for (uint32_t type = 0; type < 6; ++type) {
        CHECK(163, CallCmif(pl, &plain, 0, &type, 4, 0).result == kSuccess);
        reply = CallCmif(pl, &plain, 1, &type, 4, 4);
        CHECK(164, reply.result == kSuccess && Get32(reply.out) == 1);
        reply = CallCmif(pl, &plain, 2, &type, 4, 4);
        CHECK(165, reply.result == kSuccess);
        sizes[type] = Get32(reply.out);
        reply = CallCmif(pl, &plain, 3, &type, 4, 4);
        CHECK(166, reply.result == kSuccess);
        offsets[type] = Get32(reply.out);
        CHECK(167, offsets[type] >= 8 && offsets[type] % 4 == 0 && sizes[type] > 12 &&
                       offsets[type] + sizes[type] <= kFontMemorySize);
        const uint64_t font = at + offsets[type];
        CHECK(168, LoadBig32(font - 8) == 0x7F9A0218 && (LoadBig32(font - 4) ^ 0x49621806) == sizes[type]);
        CHECK(169, LoadBig32(font) == 0x00010000);
    }
    // The fonts in order of priority, the standard one first: as many as each buffer holds.
    uint32_t types[6] = {0}, priority_offsets[6] = {0}, priority_sizes[6] = {0};
    Req three = {.type = kCmifRequest, .nb = 3};
    three.b[0] = (Buf){(uint64_t)types, sizeof types};
    three.b[1] = (Buf){(uint64_t)priority_offsets, sizeof priority_offsets};
    three.b[2] = (Buf){(uint64_t)priority_sizes, sizeof priority_sizes};
    const uint64_t english = 0x53552D6E65ULL;  // "en-US"
    reply = CallCmif(pl, &three, 5, &english, 8, 8);
    CHECK(170, reply.result == kSuccess && reply.out[0] == 1 && Get32(reply.out + 4) == 6);
    for (uint32_t i = 0; i < 6; ++i) {
        CHECK(171, types[i] == i && priority_offsets[i] == offsets[i] && priority_sizes[i] == sizes[i]);
    }
    CHECK(172, UnmapShared(fonts, at, kFontMemorySize) == kSuccess && CloseHandle(fonts) == kSuccess &&
                   CloseHandle(pl) == kSuccess);
    const uint32_t rendered = Renderer(sm.value);
    if (rendered != 0) {
        return rendered;
    }
    const uint32_t out = AudioOut(sm.value);
    if (out != 0) {
        return out;
    }
    return Opus(sm.value);
}
