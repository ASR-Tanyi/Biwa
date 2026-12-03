// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The address arbiter as Horizon has it: every arbitration and signal type, signed comparisons,
// InvalidState leaving the word alone, a zero timeout after the decrement, the word written by
// SignalAndModifyByWaitingCountIfEqual for no, some and all waiters woken, and wake-ups by
// priority. Returns 0 when all is as Horizon does it, else the number of the check that failed.

#include <stdint.h>

enum { kStackSize = 0x4000 };
enum { kWaitIfLessThan = 0, kDecrementAndWaitIfLessThan = 1, kWaitIfEqual = 2, kWaitIfEqual64 = 3 };
enum { kSignal = 0, kSignalAndIncrementIfEqual = 1, kSignalAndModifyByWaitingCountIfEqual = 2 };
enum {
    kSuccess = 0,
    kInvalidAddress = 0xCC01,
    kInvalidCurrentMemory = 0xD401,
    kTimedOut = 0xEA01,
    kInvalidEnumValue = 0xF001,
    kInvalidState = 0xFA01,
};

static uint8_t stacks[3][kStackSize] __attribute__((aligned(16)));

static uint32_t WaitForAddress(void* address, uint32_t type, int64_t value, int64_t timeout) {
    register uint64_t x0 __asm__("x0") = (uint64_t)address;
    register uint64_t x1 __asm__("x1") = type;
    register uint64_t x2 __asm__("x2") = (uint64_t)value;
    register uint64_t x3 __asm__("x3") = (uint64_t)timeout;
    __asm__ volatile("svc #0x34" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return (uint32_t)x0;
}

static uint32_t SignalToAddress(void* address, uint32_t type, int32_t value, int32_t count) {
    register uint64_t x0 __asm__("x0") = (uint64_t)address;
    register uint64_t x1 __asm__("x1") = type;
    register uint64_t x2 __asm__("x2") = (uint32_t)value;
    register uint64_t x3 __asm__("x3") = (uint32_t)count;
    __asm__ volatile("svc #0x35" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return (uint32_t)x0;
}

static uint32_t CreateAndStart(void (*entry)(uint64_t), uint64_t argument, int index, int32_t priority) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)entry;
    register uint64_t x2 __asm__("x2") = argument;
    register uint64_t x3 __asm__("x3") = (uint64_t)(stacks[index] + kStackSize);
    register uint64_t x4 __asm__("x4") = (uint32_t)priority;
    register uint64_t x5 __asm__("x5") = (uint32_t)-2;
    __asm__ volatile("svc #0x8" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    if ((uint32_t)x0 != 0) {
        return 0;
    }
    const uint32_t handle = (uint32_t)x1;
    register uint64_t start __asm__("x0") = handle;
    __asm__ volatile("svc #0x9" : "+r"(start) : : "memory");
    return (uint32_t)start == 0 ? handle : 0;
}

__attribute__((noreturn)) static void ExitThread(void) {
    __asm__ volatile("svc #0xA" ::: "memory");
    __builtin_unreachable();
}

static void SleepThread(int64_t nanoseconds) {
    register uint64_t x0 __asm__("x0") = (uint64_t)nanoseconds;
    __asm__ volatile("svc #0xB" : "+r"(x0) : : "memory");
}

static void Join(uint32_t handle) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)&handle;
    register uint64_t x2 __asm__("x2") = 1;
    register uint64_t x3 __asm__("x3") = (uint64_t)-1;
    __asm__ volatile("svc #0x18" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "m"(handle) : "memory");
}

static int32_t word;
static int32_t other;
static int64_t wide;
static uint32_t ready;
static uint32_t woken[3];
static uint32_t woken_count;
static uint32_t results[3];

// Each waits on `word` while it is 0, then notes its priority in the order it woke.
static void Waiter(uint64_t priority) {
    __atomic_fetch_add(&ready, 1, __ATOMIC_RELEASE);
    const uint32_t result = WaitForAddress(&word, kWaitIfEqual, 0, -1);
    const uint32_t turn = __atomic_fetch_add(&woken_count, 1, __ATOMIC_ACQ_REL);
    woken[turn] = (uint32_t)priority;
    results[turn] = result;
    ExitThread();
}

// Waits by decrementing `other` while it is less than 1.
static void Decrementer(uint64_t index) {
    __atomic_fetch_add(&ready, 1, __ATOMIC_RELEASE);
    results[index] = WaitForAddress(&other, kDecrementAndWaitIfLessThan, 1, -1);
    __atomic_fetch_add(&woken_count, 1, __ATOMIC_ACQ_REL);
    ExitThread();
}

// Until `n` threads are ready and have had the time to reach their waits.
static void AwaitReady(uint32_t n) {
    while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) < n) {
        SleepThread(0);
    }
    SleepThread(20000000);
}

static int AwaitWoken(uint32_t n) {
    for (int i = 0; i < 2000 && __atomic_load_n(&woken_count, __ATOMIC_ACQUIRE) < n; ++i) {
        SleepThread(1000000);
    }
    return __atomic_load_n(&woken_count, __ATOMIC_ACQUIRE) == n;
}

int main(void) {
    // Refusals: kernel addresses, alignment (eight bytes for the 64-bit wait), unknown types.
    if (WaitForAddress((void*)0xFFFFFF8000001000, kWaitIfEqual, 0, 0) != kInvalidCurrentMemory ||
        WaitForAddress((char*)&word + 2, kWaitIfEqual, 0, 0) != kInvalidAddress ||
        WaitForAddress((char*)&wide + 4, kWaitIfEqual64, 0, 0) != kInvalidAddress ||
        WaitForAddress(&word, 4, 0, 0) != kInvalidEnumValue ||
        SignalToAddress((char*)&word + 1, kSignal, 0, 1) != kInvalidAddress ||
        SignalToAddress(&word, 3, 0, 1) != kInvalidEnumValue) {
        return 120;
    }

    // Signed comparisons; a comparison that does not hold leaves the word and is InvalidState.
    word = -1;
    if (WaitForAddress(&word, kWaitIfLessThan, 0, 0) != kTimedOut ||
        WaitForAddress(&word, kWaitIfLessThan, -1, 0) != kInvalidState) {
        return 121;
    }
    word = (int32_t)0x80000000;
    if (WaitForAddress(&word, kWaitIfLessThan, 0, 0) != kTimedOut) {
        return 122;
    }
    // The decrement comes before a zero timeout; the ends of the range wrap.
    word = 1;
    if (WaitForAddress(&word, kDecrementAndWaitIfLessThan, 2, 0) != kTimedOut || word != 0) {
        return 123;
    }
    word = (int32_t)0x80000000;
    if (WaitForAddress(&word, kDecrementAndWaitIfLessThan, 0, 0) != kTimedOut || word != 0x7FFFFFFF) {
        return 124;
    }
    word = 3;
    if (WaitForAddress(&word, kDecrementAndWaitIfLessThan, 3, 0) != kInvalidState || word != 3) {
        return 125;
    }
    word = 7;
    wide = 0x100000007;
    if (WaitForAddress(&word, kWaitIfEqual, 7, 0) != kTimedOut ||
        WaitForAddress(&word, kWaitIfEqual, 8, 0) != kInvalidState ||
        WaitForAddress(&wide, kWaitIfEqual64, 0x100000007, 0) != kTimedOut ||
        WaitForAddress(&wide, kWaitIfEqual64, 7, 0) != kInvalidState) {
        return 126;
    }
    if (WaitForAddress(&word, kWaitIfEqual, 7, 1000000) != kTimedOut) {
        return 127;
    }

    // Signals with no waiter: plain, increment if equal (wrapping), modify by the waiting count.
    word = 4;
    if (SignalToAddress(&word, kSignal, 0, 1) != kSuccess || word != 4 ||
        SignalToAddress(&word, kSignalAndIncrementIfEqual, 4, 1) != kSuccess || word != 5 ||
        SignalToAddress(&word, kSignalAndIncrementIfEqual, 4, 1) != kInvalidState || word != 5) {
        return 128;
    }
    word = 0x7FFFFFFF;
    if (SignalToAddress(&word, kSignalAndIncrementIfEqual, 0x7FFFFFFF, 1) != kSuccess || word != (int32_t)0x80000000) {
        return 129;
    }
    word = 10;
    if (SignalToAddress(&word, kSignalAndModifyByWaitingCountIfEqual, 10, 1) != kSuccess || word != 11 ||
        SignalToAddress(&word, kSignalAndModifyByWaitingCountIfEqual, 11, -1) != kSuccess || word != 12 ||
        SignalToAddress(&word, kSignalAndModifyByWaitingCountIfEqual, 10, 1) != kInvalidState || word != 12) {
        return 130;
    }

    // Three waiters at priorities 50, 40 and 45. Waking two of three leaves the word as it is and
    // wakes 40 and 45; waking the last of one writes value - 1.
    // They come lowest priority first, so waking in the order of arrival would show.
    word = 0;
    uint32_t threads[3];
    const int32_t priorities[3] = {50, 45, 40};
    for (int i = 0; i < 3; ++i) {
        threads[i] = CreateAndStart(Waiter, (uint64_t)priorities[i], i, priorities[i]);
        if (threads[i] == 0) {
            return 131;
        }
        AwaitReady((uint32_t)i + 1);
    }
    if (SignalToAddress(&word, kSignalAndModifyByWaitingCountIfEqual, 1, 2) != kInvalidState) {
        return 132;  // nobody woken
    }
    if (SignalToAddress(&word, kSignalAndModifyByWaitingCountIfEqual, 0, 2) != kSuccess || word != 0) {
        return 133;
    }
    if (!AwaitWoken(2) || woken[0] == 50 || woken[1] == 50) {  // the two highest; both run at once
        return 134;
    }
    if (SignalToAddress(&word, kSignalAndModifyByWaitingCountIfEqual, 0, 2) != kSuccess || word != -1 ||
        !AwaitWoken(3) || woken[2] != 50) {
        return 135;
    }
    for (int i = 0; i < 3; ++i) {
        Join(threads[i]);
        if (results[i] != kSuccess) {
            return 136;
        }
    }

    // Two decrementers wait on `other` (0, then -1, then -2): waking all of them writes value - 1;
    // a plain signal before them wakes nobody and changes nothing.
    other = 0;
    ready = 0;
    woken_count = 0;
    for (int i = 0; i < 2; ++i) {
        threads[i] = CreateAndStart(Decrementer, (uint64_t)i, i, 44);
        if (threads[i] == 0) {
            return 137;
        }
    }
    AwaitReady(2);
    if (other != -2 || woken_count != 0) {
        return 138;
    }
    if (SignalToAddress(&other, kSignalAndModifyByWaitingCountIfEqual, -2, -1) != kSuccess || other != -3 ||
        !AwaitWoken(2)) {
        return 139;
    }
    for (int i = 0; i < 2; ++i) {
        Join(threads[i]);
        if (results[i] != kSuccess) {
            return 140;
        }
    }

    // Increment if equal wakes a waiter too; a plain signal wakes the highest priority first.
    word = 0;
    ready = 0;
    woken_count = 0;
    threads[0] = CreateAndStart(Waiter, 50, 0, 50);
    AwaitReady(1);
    threads[1] = CreateAndStart(Waiter, 40, 1, 40);
    AwaitReady(2);
    if (threads[0] == 0 || threads[1] == 0) {
        return 141;
    }
    if (SignalToAddress(&word, kSignal, 0, 1) != kSuccess || !AwaitWoken(1) || woken[0] != 40) {
        return 142;
    }
    if (SignalToAddress(&word, kSignalAndIncrementIfEqual, 0, 1) != kSuccess || word != 1 || !AwaitWoken(2) ||
        woken[1] != 50) {
        return 143;
    }
    Join(threads[0]);
    Join(threads[1]);
    return 0;
}
