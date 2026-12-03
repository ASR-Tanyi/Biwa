// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Guest mutexes and condition variables as the SDK builds them on Horizon's kernel: the mutex word
// is taken and given with exclusives, and the kernel is called only when others wait. Checks the
// SVCs' refusals, mutual exclusion under contention, the handover to waiters by priority (and the
// owner's inherited priority meanwhile), a producer and consumers on a queue with single and
// broadcast signals, and condition variable timeouts. Returns 0 when all is as Horizon does it,
// else the number of the check that failed.

#include <stdint.h>

enum { kStackSize = 0x4000, kWorkers = 4 };
enum { kWaitMask = 0x40000000, kCurrentThread = 0xFFFF8000 };
enum {
    kSuccess = 0,
    kInvalidAddress = 0xCC01,
    kInvalidCurrentMemory = 0xD401,
    kInvalidHandle = 0xE401,
    kInvalidPointer = 0xE601,
    kTimedOut = 0xEA01,
};

static uint8_t stacks[kWorkers][kStackSize] __attribute__((aligned(16)));

typedef struct Pair {
    uint32_t result;
    uint64_t value;
} Pair;

static uint32_t Svc1A(uint32_t owner, uint32_t* mutex, uint32_t tag) {
    register uint64_t x0 __asm__("x0") = owner;
    register uint64_t x1 __asm__("x1") = (uint64_t)mutex;
    register uint64_t x2 __asm__("x2") = tag;
    __asm__ volatile("svc #0x1A" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return (uint32_t)x0;
}

static uint32_t Svc1B(uint32_t* mutex) {
    register uint64_t x0 __asm__("x0") = (uint64_t)mutex;
    __asm__ volatile("svc #0x1B" : "+r"(x0) : : "memory");
    return (uint32_t)x0;
}

static uint32_t Svc1C(uint32_t* mutex, uint32_t* condition, uint32_t tag, int64_t timeout) {
    register uint64_t x0 __asm__("x0") = (uint64_t)mutex;
    register uint64_t x1 __asm__("x1") = (uint64_t)condition;
    register uint64_t x2 __asm__("x2") = tag;
    register uint64_t x3 __asm__("x3") = (uint64_t)timeout;
    __asm__ volatile("svc #0x1C" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return (uint32_t)x0;
}

static void Svc1D(uint32_t* condition, int32_t count) {
    register uint64_t x0 __asm__("x0") = (uint64_t)condition;
    register uint64_t x1 __asm__("x1") = (uint32_t)count;
    __asm__ volatile("svc #0x1D" : : "r"(x0), "r"(x1) : "memory");
}

static Pair CreateThread(void (*entry)(uint64_t), uint64_t argument, uint64_t stack_top, int32_t priority) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)entry;
    register uint64_t x2 __asm__("x2") = argument;
    register uint64_t x3 __asm__("x3") = stack_top;
    register uint64_t x4 __asm__("x4") = (uint32_t)priority;
    register uint64_t x5 __asm__("x5") = (uint32_t)-2;
    __asm__ volatile("svc #0x8" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return (Pair){(uint32_t)x0, (uint32_t)x1};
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

static uint32_t Priority(void) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = kCurrentThread;
    __asm__ volatile("svc #0xC" : "=r"(x0), "+r"(x1) : : "memory");
    return (uint32_t)x1;
}

static Pair WaitOne(uint32_t handle) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)&handle;
    register uint64_t x2 __asm__("x2") = 1;
    register uint64_t x3 __asm__("x3") = (uint64_t)-1;
    __asm__ volatile("svc #0x18" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "m"(handle) : "memory");
    return (Pair){(uint32_t)x0, x1};
}

// This thread's handle: the tag it writes into mutexes it holds.
static uint32_t Self(void) {
    uint64_t local = 0;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(local));
    return *(const volatile uint32_t*)(local + 0x110);
}

// The SDK's mutex: exclusives while nobody waits, the kernel otherwise.
static void Lock(uint32_t* mutex) {
    const uint32_t self = Self();
    for (;;) {
        uint32_t seen = 0;
        if (__atomic_compare_exchange_n(mutex, &seen, self, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return;
        }
        if ((seen & kWaitMask) == 0 &&
            !__atomic_compare_exchange_n(mutex, &seen, seen | kWaitMask, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            continue;
        }
        Svc1A((seen | kWaitMask) & ~(uint32_t)kWaitMask, mutex, self);
        if ((__atomic_load_n(mutex, __ATOMIC_ACQUIRE) & ~(uint32_t)kWaitMask) == self) {
            return;  // handed over
        }
    }
}

static void Unlock(uint32_t* mutex) {
    uint32_t expected = Self();
    if (!__atomic_compare_exchange_n(mutex, &expected, 0, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        Svc1B(mutex);  // others wait
    }
}

static int Holds(const uint32_t* mutex) {
    return (__atomic_load_n(mutex, __ATOMIC_ACQUIRE) & ~(uint32_t)kWaitMask) == Self();
}

// The SDK's condition variable wait: on a timeout the kernel does not give the mutex back.
static uint32_t Wait(uint32_t* condition, uint32_t* mutex, int64_t timeout) {
    const uint32_t result = Svc1C(mutex, condition, Self(), timeout);
    if (result == kTimedOut) {
        Lock(mutex);
    }
    return result;
}

static uint32_t mutex;
static uint64_t counter;
static uint32_t inside;
static uint32_t broken;
static uint32_t order[3];
static uint32_t order_count;
static uint32_t ready;

// Contention: every worker adds under the mutex, yielding inside so others must wait.
static void Adder(uint64_t index) {
    for (int i = 0; i < 300; ++i) {
        Lock(&mutex);
        if (__atomic_exchange_n(&inside, 1, __ATOMIC_RELAXED) != 0) {
            broken = 1;
        }
        counter += 1;
        if ((i + (int)index) % 7 == 0) {
            SleepThread(0);
        }
        __atomic_store_n(&inside, 0, __ATOMIC_RELAXED);
        Unlock(&mutex);
    }
    ExitThread();
}

// The handover: each waits for the mutex main holds, then notes its turn.
static void Waiter(uint64_t priority) {
    __atomic_fetch_add(&ready, 1, __ATOMIC_RELEASE);
    Lock(&mutex);
    order[order_count++] = (uint32_t)priority;
    Unlock(&mutex);
    ExitThread();
}

enum { kCapacity = 4, kItems = 200, kDone = 0xFFFF };
static uint32_t queue_mutex;
static uint32_t not_empty;
static uint32_t not_full;
static uint32_t queue[kCapacity];
static uint32_t head;
static uint32_t count;
static uint64_t consumed_sum;
static uint32_t consumed;

static void Consumer(uint64_t index) {
    (void)index;
    Lock(&queue_mutex);
    for (;;) {
        while (count == 0) {
            Wait(&not_empty, &queue_mutex, -1);
            if (!Holds(&queue_mutex)) {
                broken = 2;
            }
        }
        const uint32_t item = queue[head];
        if (item == kDone) {
            break;  // left in the queue for the other consumer
        }
        head = (head + 1) % kCapacity;
        --count;
        consumed_sum += item;
        ++consumed;
        Svc1D(&not_full, 1);
    }
    Unlock(&queue_mutex);
    ExitThread();
}

static uint32_t Start(void (*entry)(uint64_t), uint64_t argument, int index, int32_t priority) {
    const Pair created = CreateThread(entry, argument, (uint64_t)(stacks[index] + kStackSize), priority);
    if (created.result != kSuccess || StartThread((uint32_t)created.value) != kSuccess) {
        return 0;
    }
    return (uint32_t)created.value;
}

int main(void) {
    const uint32_t self = Self();
    // Refusals, and an owner who let go meanwhile.
    if (Svc1A(self, (uint32_t*)((uint64_t)&mutex + 2), self) != kInvalidAddress ||
        Svc1A(self, (uint32_t*)0xFFFFFF8000001000, self) != kInvalidCurrentMemory ||
        Svc1B((uint32_t*)((uint64_t)&mutex + 1)) != kInvalidAddress ||
        Svc1C((uint32_t*)0xFFFFFF8000001000, &not_empty, self, 0) != kInvalidPointer) {
        return 100;
    }
    if (Svc1A(0x1234, &mutex, self) != kSuccess) {  // the word is 0, not 0x1234 with waiters
        return 101;
    }
    mutex = 0x1234 | kWaitMask;
    if (Svc1A(0x1234, &mutex, self) != kInvalidHandle) {
        return 102;
    }
    mutex = 0;

    // Mutual exclusion under contention.
    uint32_t threads[kWorkers];
    for (int i = 0; i < kWorkers; ++i) {
        threads[i] = Start(Adder, (uint64_t)i, i, 44);
        if (threads[i] == 0) {
            return 103;
        }
    }
    for (int i = 0; i < kWorkers; ++i) {
        if (WaitOne(threads[i]).result != kSuccess) {
            return 104;
        }
    }
    if (broken != 0 || counter != kWorkers * 300 || mutex != 0) {
        return 105;
    }

    // The handover by priority: main holds the mutex while three wait for it; it inherits the
    // highest waiter's priority, and unlocking hands the mutex to 40, then 45, then 50.
    // They come lowest priority first, so handing over in the order of arrival would show.
    Lock(&mutex);
    const int32_t priorities[3] = {50, 45, 40};
    for (int i = 0; i < 3; ++i) {
        threads[i] = Start(Waiter, (uint64_t)priorities[i], i, priorities[i]);
        if (threads[i] == 0) {
            return 106;
        }
        while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) < (uint32_t)i + 1) {
            SleepThread(0);
        }
        for (int j = 0; j < 200 && Priority() != (uint32_t)priorities[i]; ++j) {
            SleepThread(1000000);  // until it waits: main inherits its priority
        }
    }
    if (Priority() != 40 || (mutex & kWaitMask) == 0) {
        return 107;
    }
    Unlock(&mutex);
    for (int i = 0; i < 3; ++i) {
        WaitOne(threads[i]);
    }
    if (order_count != 3 || order[0] != 40 || order[1] != 45 || order[2] != 50 || Priority() != 44 || mutex != 0) {
        return 108;
    }

    // Condition variable timeouts: the wait gives the mutex up, and the SDK takes it back.
    Lock(&queue_mutex);
    if (Svc1C(&queue_mutex, &not_empty, self, 0) != kTimedOut || queue_mutex != 0 || not_empty != 1) {
        return 109;  // a zero timeout still releases the mutex, and marks the variable as waited on
    }
    Lock(&queue_mutex);
    if (Wait(&not_empty, &queue_mutex, 1000000) != kTimedOut || !Holds(&queue_mutex)) {
        return 110;
    }
    Svc1D(&not_empty, -1);
    if (not_empty != 0) {
        return 111;  // no waiters left
    }

    // A producer (main) and two consumers on a queue of four: single signals for each item, a
    // broadcast for the end.
    Unlock(&queue_mutex);
    for (int i = 0; i < 2; ++i) {
        threads[i] = Start(Consumer, (uint64_t)i, i, 44);
        if (threads[i] == 0) {
            return 112;
        }
    }
    uint64_t produced_sum = 0;
    for (uint32_t item = 1; item <= kItems; ++item) {
        Lock(&queue_mutex);
        while (count == kCapacity) {
            Wait(&not_full, &queue_mutex, -1);
            if (!Holds(&queue_mutex)) {
                return 113;
            }
        }
        queue[(head + count) % kCapacity] = item;
        ++count;
        produced_sum += item;
        Svc1D(&not_empty, 1);
        Unlock(&queue_mutex);
    }
    Lock(&queue_mutex);
    while (count == kCapacity) {
        Wait(&not_full, &queue_mutex, -1);
    }
    queue[(head + count) % kCapacity] = kDone;
    ++count;
    Svc1D(&not_empty, -1);
    Unlock(&queue_mutex);
    for (int i = 0; i < 2; ++i) {
        if (WaitOne(threads[i]).result != kSuccess) {
            return 114;
        }
    }
    if (broken != 0 || consumed != kItems || consumed_sum != produced_sum) {
        return 115;
    }
    return 0;
}
