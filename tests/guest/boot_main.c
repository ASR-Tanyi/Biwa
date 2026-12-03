// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The main module of the boot test: rtld relocated it and calls its entry. Its function pointer
// table needs relative relocations; rtld_add comes from rtld through its PLT. Returns 0 when both
// work, and its memory and regions look as Horizon gives them.

#include <stdint.h>

int rtld_add(int a, int b);

typedef int (*Operation)(int, int);

__attribute__((noinline)) static int Multiply(int a, int b) { return a * b; }
__attribute__((noinline)) static int Subtract(int a, int b) { return a - b; }

static Operation const kOperations[] = {Multiply, Subtract};
static int counter;  // in .bss

static uint64_t Info(uint32_t type) {
    register uint64_t x1 __asm__("x1") = type;
    register uint64_t x2 __asm__("x2") = 0xFFFF8001;  // the current process
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x0 __asm__("x0");
    __asm__ volatile("svc #0x29" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3) : "memory");
    return x0 == 0 ? x1 : 0;
}

int main(void) {
    if (kOperations[0](6, 7) != 42 || kOperations[1](9, 4) != 5) {
        return 30;
    }
    if (rtld_add(40, 2) != 42) {
        return 31;
    }
    counter += 3;
    if (counter != 3) {
        return 32;
    }
    const uint64_t aslr = Info(12);
    const uint64_t heap = Info(4);
    if (aslr == 0 || heap < aslr || heap + Info(5) > aslr + Info(13) || (uint64_t)&counter < aslr) {
        return 33;
    }
    return 0;
}
