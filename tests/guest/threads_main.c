// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Threads as Horizon makes them: four workers created (after the requests Horizon refuses), looked
// at and changed before they start, then started; each finds its handle in its thread-local region,
// adds to a shared counter with exclusives and ends with svcExitThread while main waits for them.
// Returns 0 when everything is as Horizon does it, else the number of the check that failed.

#include <stdint.h>

enum { kWorkers = 4, kAdds = 2000, kStackSize = 0x4000 };
enum { kCurrentThread = 0xFFFF8000 };

typedef struct Out {
    uint32_t result;
    uint64_t value;
} Out;

typedef struct CoreMask {
    uint32_t result;
    int32_t core;
    uint64_t mask;
} CoreMask;

static uint8_t stacks[kWorkers][kStackSize] __attribute__((aligned(16)));
static uint32_t done[kWorkers];  // 1: the worker's checks passed, 2: they did not
static uint64_t counter;
static uint64_t ids[kWorkers];

static Out CreateThread(void (*entry)(uint64_t), uint64_t argument, uint64_t stack_top, int32_t priority,
                        int32_t core) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)entry;
    register uint64_t x2 __asm__("x2") = argument;
    register uint64_t x3 __asm__("x3") = stack_top;
    register uint64_t x4 __asm__("x4") = (uint32_t)priority;
    register uint64_t x5 __asm__("x5") = (uint32_t)core;
    __asm__ volatile("svc #0x8" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return (Out){(uint32_t)x0, (uint32_t)x1};
}

static uint32_t StartThread(uint32_t handle) {
    register uint64_t x0 __asm__("x0") = handle;
    __asm__ volatile("svc #0x9" : "+r"(x0) : : "memory");
    return (uint32_t)x0;
}

__attribute__((noreturn)) static void ExitThread(void) {
    __asm__ volatile("svc #0xA" ::: "memory");
    __builtin_unreachable();
}

static void SleepThread(int64_t nanoseconds) {
    register uint64_t x0 __asm__("x0") = (uint64_t)nanoseconds;
    __asm__ volatile("svc #0xB" : "+r"(x0) : : "memory");
}

static Out GetThreadPriority(uint32_t handle) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = handle;
    __asm__ volatile("svc #0xC" : "=r"(x0), "+r"(x1) : : "memory");
    return (Out){(uint32_t)x0, (uint32_t)x1};
}

static uint32_t SetThreadPriority(uint32_t handle, int32_t priority) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = (uint32_t)priority;
    __asm__ volatile("svc #0xD" : "+r"(x0) : "r"(x1) : "memory");
    return (uint32_t)x0;
}

static CoreMask GetThreadCoreMask(uint32_t handle) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1");
    register uint64_t x2 __asm__("x2") = handle;
    __asm__ volatile("svc #0xE" : "=r"(x0), "=r"(x1), "+r"(x2) : : "memory");
    return (CoreMask){(uint32_t)x0, (int32_t)(uint32_t)x1, x2};
}

static uint32_t SetThreadCoreMask(uint32_t handle, int32_t core, uint64_t mask) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = (uint32_t)core;
    register uint64_t x2 __asm__("x2") = mask;
    __asm__ volatile("svc #0xF" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return (uint32_t)x0;
}

static uint32_t GetCurrentProcessorNumber(void) {
    register uint64_t x0 __asm__("x0");
    __asm__ volatile("svc #0x10" : "=r"(x0) : : "memory");
    return (uint32_t)x0;
}

static Out GetThreadId(uint32_t handle) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = handle;
    __asm__ volatile("svc #0x25" : "=r"(x0), "+r"(x1) : : "memory");
    return (Out){(uint32_t)x0, x1};
}

static void Worker(uint64_t index) {
    uint64_t local = 0;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(local));
    const uint32_t handle = *(const volatile uint32_t*)(local + 0x110);
    const Out priority = GetThreadPriority(kCurrentThread);
    const Out id = GetThreadId(handle);
    const Out own = GetThreadId(kCurrentThread);
    const int good = handle != 0 && priority.result == 0 && priority.value == (index == 0 ? 45U : 44U) &&
                     id.result == 0 && own.result == 0 && id.value == own.value;
    ids[index] = id.value;
    for (int i = 0; i < kAdds; ++i) {
        __atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED);
    }
    if (index == 0) {
        SleepThread(1000000);
    }
    __atomic_store_n(&done[index], good ? 1U : 2U, __ATOMIC_RELEASE);
    ExitThread();
}

int main(void) {
    const uint64_t top = (uint64_t)(stacks[0] + kStackSize);
    if (CreateThread(Worker, 0, top, 44, 3).result != 0xE201) {  // a core outside the NPDM's 0 to 2
        return 40;
    }
    if (CreateThread(Worker, 0, top, 10, -2).result != 0xE001 ||
        CreateThread(Worker, 0, top, 64, -2).result != 0xE001) {
        return 41;  // priorities outside the NPDM's 24 to 59
    }
    if (StartThread(0x12345) != 0xE401) {
        return 42;
    }

    uint32_t handles[kWorkers];
    for (int i = 0; i < kWorkers; ++i) {
        const Out created = CreateThread(Worker, (uint64_t)i, (uint64_t)(stacks[i] + kStackSize), 44, -2);
        if (created.result != 0 || created.value == 0) {
            return 43;
        }
        handles[i] = (uint32_t)created.value;
    }

    // Created, not started yet.
    const Out priority = GetThreadPriority(handles[0]);
    if (priority.result != 0 || priority.value != 44) {
        return 44;
    }
    if (SetThreadPriority(handles[0], 45) != 0 || GetThreadPriority(handles[0]).value != 45 ||
        SetThreadPriority(handles[0], 10) != 0xE001) {
        return 45;
    }
    const CoreMask mask = GetThreadCoreMask(handles[1]);
    if (mask.result != 0 || mask.core != 0 || mask.mask != 1) {  // the process's ideal core
        return 46;
    }
    if (SetThreadCoreMask(handles[1], 1, 3) != 0) {
        return 47;
    }
    const CoreMask changed = GetThreadCoreMask(handles[1]);
    if (changed.core != 1 || changed.mask != 3 || SetThreadCoreMask(handles[1], 2, 3) != 0xE801 ||
        SetThreadCoreMask(handles[1], 0, 8) != 0xE201) {
        return 48;
    }
    if (GetCurrentProcessorNumber() > 2) {
        return 49;
    }

    for (int i = 0; i < kWorkers; ++i) {
        if (StartThread(handles[i]) != 0) {
            return 50;
        }
    }
    if (StartThread(handles[0]) != 0xFA01) {  // already started
        return 51;
    }
    for (;;) {
        int waiting = 0;
        for (int i = 0; i < kWorkers; ++i) {
            const uint32_t state = __atomic_load_n(&done[i], __ATOMIC_ACQUIRE);
            if (state == 2) {
                return 52 + i;
            }
            waiting += state == 0;
        }
        if (waiting == 0) {
            break;
        }
        SleepThread(0);
    }
    if (__atomic_load_n(&counter, __ATOMIC_RELAXED) != (uint64_t)kWorkers * kAdds) {
        return 60;
    }
    const Out own = GetThreadId(kCurrentThread);
    for (int i = 0; i < kWorkers; ++i) {
        for (int j = 0; j < i; ++j) {
            if (ids[i] == ids[j]) {
                return 61;
            }
        }
        if (ids[i] == own.value) {
            return 62;
        }
    }
    return 0;
}
