// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The SDK's graphics memory functions for NVIDIA's driver (nv::), exported by the program under
// their mangled names as a game's SDK module exports them. Biwa takes them over, lifted and on the
// interpreter, so these bodies never run; each would set its bit in nv_ran.

#ifndef BIWA_TESTS_GUEST_NV_H
#define BIWA_TESTS_GUEST_NV_H

#include <stdint.h>

static volatile uint32_t nv_ran;

typedef void* (*NvAllocate)(uint64_t size, uint64_t alignment, void* user);
typedef void (*NvFree)(void* memory, void* user);
typedef void* (*NvReallocate)(void* memory, uint64_t size, void* user);

void NvInitializeGraphics(void* memory, uint64_t size) __asm__("_ZN2nv18InitializeGraphicsEPvm");
void NvFinalizeGraphics(void) __asm__("_ZN2nv16FinalizeGraphicsEv");
void NvSetGraphicsAllocator(NvAllocate allocate, NvFree free, NvReallocate reallocate,
                            void* user) __asm__("_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_");
void NvSetGraphicsDevtoolsAllocator(NvAllocate allocate, NvFree free, NvReallocate reallocate, void* user) __asm__(
    "_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_");

__attribute__((noinline)) void NvInitializeGraphics(void* memory, uint64_t size) {
    (void)memory;
    (void)size;
    nv_ran |= 1;
}
__attribute__((noinline)) void NvFinalizeGraphics(void) { nv_ran |= 2; }
__attribute__((noinline)) void NvSetGraphicsAllocator(NvAllocate allocate, NvFree free, NvReallocate reallocate,
                                                      void* user) {
    (void)allocate;
    (void)free;
    (void)reallocate;
    (void)user;
    nv_ran |= 4;
}
__attribute__((noinline)) void NvSetGraphicsDevtoolsAllocator(NvAllocate allocate, NvFree free, NvReallocate reallocate,
                                                              void* user) {
    (void)allocate;
    (void)free;
    (void)reallocate;
    (void)user;
    nv_ran |= 8;
}

#endif  // BIWA_TESTS_GUEST_NV_H
