// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Events and svcWaitSynchronization as Horizon has them: manual-reset events, ClearEvent and
// ResetSignal, the order of a wait's checks (signaled objects, a zero timeout, then a pending
// cancellation), the lowest signaled index, waits on a thread's exit, a cancellation that ends a
// wait in progress, and a handle closed while another thread waits on it. Returns 0 when all is as
// Horizon does it, else the number of the check that failed.

#include <stdint.h>

enum { kStackSize = 0x4000 };
enum { kCurrentThread = 0xFFFF8000, kCurrentProcess = 0xFFFF8001 };
enum {
    kSuccess = 0,
    kInvalidHandle = 0xE401,
    kTimedOut = 0xEA01,
    kCancelled = 0xEC01,
    kOutOfRange = 0xEE01,
    kInvalidState = 0xFA01,
};

typedef struct Pair {
    uint32_t result;
    uint64_t first;
    uint64_t second;
} Pair;

static uint8_t stacks[2][kStackSize] __attribute__((aligned(16)));
static uint32_t results[2];   // what each worker's wait returned
static uint32_t started[2];   // set by each worker just before it waits
static uint32_t read_handle;  // the event the first worker waits on

static Pair CreateEvent(void) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1");
    register uint64_t x2 __asm__("x2");
    __asm__ volatile("svc #0x45" : "=r"(x0), "=r"(x1), "=r"(x2) : : "memory");
    return (Pair){(uint32_t)x0, (uint32_t)x1, (uint32_t)x2};
}

#define ONE_HANDLE_SVC(name, number)                               \
    static uint32_t name(uint32_t handle) {                        \
        register uint64_t x0 __asm__("x0") = handle;               \
        __asm__ volatile("svc #" #number : "+r"(x0) : : "memory"); \
        return (uint32_t)x0;                                       \
    }
ONE_HANDLE_SVC(StartThread, 0x9)
ONE_HANDLE_SVC(SignalEvent, 0x11)
ONE_HANDLE_SVC(ClearEvent, 0x12)
ONE_HANDLE_SVC(CloseHandle, 0x16)
ONE_HANDLE_SVC(ResetSignal, 0x17)
ONE_HANDLE_SVC(CancelSynchronization, 0x19)

static Pair Wait(const uint32_t* handles, int32_t count, int64_t timeout) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)handles;
    register uint64_t x2 __asm__("x2") = (uint32_t)count;
    register uint64_t x3 __asm__("x3") = (uint64_t)timeout;
    __asm__ volatile("svc #0x18" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3) : "memory");
    return (Pair){(uint32_t)x0, (uint32_t)x1, 0};
}

static Pair CreateThread(void (*entry)(uint64_t), uint64_t argument, uint64_t stack_top) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)entry;
    register uint64_t x2 __asm__("x2") = argument;
    register uint64_t x3 __asm__("x3") = stack_top;
    register uint64_t x4 __asm__("x4") = 44;
    register uint64_t x5 __asm__("x5") = (uint32_t)-2;
    __asm__ volatile("svc #0x8" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return (Pair){(uint32_t)x0, (uint32_t)x1, 0};
}

__attribute__((noreturn)) static void ExitThread(void) {
    __asm__ volatile("svc #0xA" ::: "memory");
    __builtin_unreachable();
}

static void Sleep(int64_t nanoseconds) {
    register uint64_t x0 __asm__("x0") = (uint64_t)nanoseconds;
    __asm__ volatile("svc #0xB" : "+r"(x0) : : "memory");
}

static void Yield(void) { Sleep(0); }

// Worker 0 waits for the event; worker 1 waits with no handles until it is cancelled.
static void Worker(uint64_t index) {
    const uint32_t handle = read_handle;
    __atomic_store_n(&started[index], 1, __ATOMIC_RELEASE);
    const Pair waited = index == 0 ? Wait(&handle, 1, -1) : Wait(0, 0, -1);
    __atomic_store_n(&results[index], waited.result == kSuccess && waited.first != 0 ? 99U : waited.result,
                     __ATOMIC_RELEASE);
    ExitThread();
}

static void WaitStarted(uint64_t index) {
    while (__atomic_load_n(&started[index], __ATOMIC_ACQUIRE) == 0) {
        Yield();
    }
    Sleep(20000000);  // 20 ms to reach its wait (20 yields were not always enough under load)
}

int main(void) {
    const Pair a = CreateEvent();
    const Pair b = CreateEvent();
    if (a.result != kSuccess || b.result != kSuccess || a.first == a.second) {
        return 70;
    }
    const uint32_t a_write = (uint32_t)a.first, a_read = (uint32_t)a.second;
    const uint32_t b_write = (uint32_t)b.first, b_read = (uint32_t)b.second;

    // Manual reset: signaled until cleared; waking does not clear it.
    uint32_t handles[3] = {b_read, a_read, a_read};
    if (Wait(handles, 3, 0).result != kTimedOut || SignalEvent(a_write) != kSuccess) {
        return 71;
    }
    Pair waited = Wait(handles, 3, 0);
    if (waited.result != kSuccess || waited.first != 1 || Wait(handles, 3, 1000).first != 1) {
        return 72;  // the lowest index of the signaled event, twice
    }
    if (SignalEvent(a_read) != kInvalidHandle || Wait(&a_write, 1, 0).result != kInvalidHandle) {
        return 73;  // only the writable handle signals; only the readable one is waited on
    }
    if (ClearEvent(a_read) != kSuccess || ClearEvent(a_write) != kSuccess || Wait(&a_read, 1, 0).result != kTimedOut) {
        return 74;  // clearing a clear event succeeds
    }
    if (ResetSignal(a_read) != kInvalidState || SignalEvent(a_write) != kSuccess || ResetSignal(a_read) != kSuccess ||
        ResetSignal(a_write) != kInvalidHandle || ResetSignal(kCurrentProcess) != kInvalidState) {
        return 75;
    }
    if (Wait(handles, 65, 0).result != kOutOfRange || Wait(handles, -1, 0).result != kOutOfRange) {
        return 76;
    }
    if (Wait(0, 0, 1000000).result != kTimedOut) {  // no handles: a timed sleep
        return 77;
    }

    // A cancellation pending on this thread: a signaled object still comes first, and so does a
    // zero timeout; the next wait that would block ends Cancelled and spends it.
    if (CancelSynchronization(kCurrentThread) != kSuccess || SignalEvent(b_write) != kSuccess ||
        Wait(&b_read, 1, -1).result != kSuccess || ClearEvent(b_write) != kSuccess ||
        Wait(&b_read, 1, 0).result != kTimedOut || Wait(&b_read, 1, -1).result != kCancelled ||
        Wait(&b_read, 1, 0).result != kTimedOut) {
        return 78;
    }
    if (CancelSynchronization(0x1234) != kInvalidHandle) {
        return 79;
    }

    // Worker 0 waits on an event whose readable handle main then closes: the event lives on, and
    // signaling it wakes the worker. Worker 1's endless wait ends when main cancels it.
    read_handle = a_read;
    uint32_t threads[2];
    for (uint64_t i = 0; i < 2; ++i) {
        const Pair created = CreateThread(Worker, i, (uint64_t)(stacks[i] + kStackSize));
        if (created.result != kSuccess || StartThread((uint32_t)created.first) != kSuccess) {
            return 80;
        }
        threads[i] = (uint32_t)created.first;
    }
    WaitStarted(0);
    WaitStarted(1);
    if (Wait(threads, 2, 0).result != kTimedOut) {
        return 81;
    }
    if (CloseHandle(a_read) != kSuccess || CloseHandle(a_read) != kInvalidHandle ||
        CloseHandle(kCurrentThread) != kInvalidHandle) {
        return 82;
    }
    if (SignalEvent(a_write) != kSuccess || CancelSynchronization(threads[1]) != kSuccess) {
        return 83;
    }
    // Wait for each thread's exit: a thread is signaled once it ends.
    for (int i = 0; i < 2; ++i) {
        waited = Wait(&threads[i], 1, -1);
        if (waited.result != kSuccess || waited.first != 0) {
            return 84 + i;
        }
    }
    waited = Wait(threads, 2, -1);
    if (waited.result != kSuccess || waited.first != 0) {
        return 86;
    }
    if (__atomic_load_n(&results[0], __ATOMIC_ACQUIRE) != kSuccess) {
        return 87;
    }
    if (__atomic_load_n(&results[1], __ATOMIC_ACQUIRE) != kCancelled) {
        return 88;
    }
    // An ended thread's object stays until its handle closes.
    if (CloseHandle(threads[0]) != kSuccess || Wait(&threads[0], 1, 0).result != kInvalidHandle) {
        return 89;
    }
    return 0;
}
