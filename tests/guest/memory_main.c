// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The memory SVCs as Horizon has them: the heap growing and shrinking, a thread stack the way the
// SDK makes one (heap pages moved into the stack region with svcMapMemory, a thread run on them,
// the pages moved back with svcUnmapMemory), permissions, attributes, physical memory in the alias
// region and transfer memory, with svcQueryMemory looking at the blocks after each step. Returns 0 when all is
// as Horizon does it, else the number of the check that failed.

#include <stdint.h>

enum { kPage = 0x1000, kMiB = 0x100000 };
enum { kStateFree = 0, kStateCode = 3, kStateCodeData = 4, kStateNormal = 5, kStateStack = 0xB };
enum { kNone = 0, kRead = 1, kReadWrite = 3, kReadExecute = 5 };
enum { kLocked = 1, kDeviceShared = 4, kUncached = 8, kPermissionLocked = 0x10 };
enum {
    kSuccess = 0,
    kInvalidSize = 0xCA01,
    kInvalidAddress = 0xCC01,
    kOutOfMemory = 0xD001,
    kInvalidCurrentMemory = 0xD401,
    kInvalidNewMemoryPermission = 0xD801,
    kInvalidMemoryRegion = 0xDC01,
    kInvalidCombination = 0xE801,
    kLimitReached = 0x10801,
};
enum { kAliasRegion = 2, kHeapRegion = 4, kUsedMemory = 7, kStackRegion = 14, kStackRegionSize = 15 };

#define CHECK(number, condition) \
    do {                         \
        if (!(condition)) {      \
            return number;       \
        }                        \
    } while (0)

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

static uint32_t SetHeapSize(uint64_t size, uint64_t* address) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = size;
    __asm__ volatile("svc #0x1" : "=r"(x0), "+r"(x1) : : "memory");
    *address = x1;
    return (uint32_t)x0;
}

static uint32_t SetMemoryPermission(uint64_t address, uint64_t size, uint32_t permission) {
    register uint64_t x0 __asm__("x0") = address;
    register uint64_t x1 __asm__("x1") = size;
    register uint64_t x2 __asm__("x2") = permission;
    __asm__ volatile("svc #0x2" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return (uint32_t)x0;
}

static uint32_t SetMemoryAttribute(uint64_t address, uint64_t size, uint32_t mask, uint32_t attribute) {
    register uint64_t x0 __asm__("x0") = address;
    register uint64_t x1 __asm__("x1") = size;
    register uint64_t x2 __asm__("x2") = mask;
    register uint64_t x3 __asm__("x3") = attribute;
    __asm__ volatile("svc #0x3" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return (uint32_t)x0;
}

static uint32_t MapMemory(uint64_t destination, uint64_t source, uint64_t size) {
    register uint64_t x0 __asm__("x0") = destination;
    register uint64_t x1 __asm__("x1") = source;
    register uint64_t x2 __asm__("x2") = size;
    __asm__ volatile("svc #0x4" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return (uint32_t)x0;
}

static uint32_t UnmapMemory(uint64_t destination, uint64_t source, uint64_t size) {
    register uint64_t x0 __asm__("x0") = destination;
    register uint64_t x1 __asm__("x1") = source;
    register uint64_t x2 __asm__("x2") = size;
    __asm__ volatile("svc #0x5" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return (uint32_t)x0;
}

static MemoryInfo Query(uint64_t address) {
    MemoryInfo info = {0};
    register uint64_t x0 __asm__("x0") = (uint64_t)&info;
    register uint64_t x1 __asm__("x1");
    register uint64_t x2 __asm__("x2") = address;
    __asm__ volatile("svc #0x6" : "+r"(x0), "=r"(x1) : "r"(x2) : "memory");
    if ((uint32_t)x0 != 0) {
        info.state = 0xFFFFFFFF;
    }
    return info;
}

static uint32_t CreateAndStart(void (*entry)(uint64_t), uint64_t argument, uint64_t stack_top) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)entry;
    register uint64_t x2 __asm__("x2") = argument;
    register uint64_t x3 __asm__("x3") = stack_top;
    register uint64_t x4 __asm__("x4") = 44;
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

static uint32_t Join(uint32_t handle) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)&handle;
    register uint64_t x2 __asm__("x2") = 1;
    register uint64_t x3 __asm__("x3") = (uint64_t)-1;
    __asm__ volatile("svc #0x18" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "m"(handle) : "memory");
    return (uint32_t)x0;
}

static uint64_t Info(uint32_t type) {
    register uint64_t x1 __asm__("x1") = type;
    register uint64_t x2 __asm__("x2") = 0xFFFF8001;  // the current process
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x0 __asm__("x0");
    __asm__ volatile("svc #0x29" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3) : "memory");
    return x0 == 0 ? x1 : 0;
}

static uint32_t MapPhysicalMemory(uint64_t address, uint64_t size) {
    register uint64_t x0 __asm__("x0") = address;
    register uint64_t x1 __asm__("x1") = size;
    __asm__ volatile("svc #0x2C" : "+r"(x0) : "r"(x1) : "memory");
    return (uint32_t)x0;
}

static uint32_t UnmapPhysicalMemory(uint64_t address, uint64_t size) {
    register uint64_t x0 __asm__("x0") = address;
    register uint64_t x1 __asm__("x1") = size;
    __asm__ volatile("svc #0x2D" : "+r"(x0) : "r"(x1) : "memory");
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

static uint32_t CloseHandle(uint32_t handle) {
    register uint64_t x0 __asm__("x0") = handle;
    __asm__ volatile("svc #0x16" : "+r"(x0) : : "memory");
    return (uint32_t)x0;
}

static int Is(MemoryInfo info, uint64_t base, uint64_t size, uint32_t state, uint32_t permission, uint32_t attribute) {
    return info.base == base && info.size == size && info.state == state && info.permission == permission &&
           info.attribute == attribute;
}

static volatile uint64_t* At(uint64_t address) { return (volatile uint64_t*)address; }

static const uint64_t kConstant = 0x1234;
static uint8_t spare[2 * kPage] __attribute__((aligned(kPage)));  // .bss pages: CodeData
static uint64_t seen_stack;                                       // the thread's stack pointer

// Runs on the stack the SDK way: notes where its stack is and leaves a mark at its bottom.
static void OnMappedStack(uint64_t bottom) {
    volatile uint64_t local = 0x535441434B000000;
    seen_stack = (uint64_t)&local;
    *At(bottom) = local + 1;
    ExitThread();
}

int main(void) {
    const uint64_t heap = Info(kHeapRegion);
    const uint64_t alias = Info(kAliasRegion);
    const uint64_t stack_region = Info(kStackRegion);
    const uint64_t stack_region_end = stack_region + Info(kStackRegionSize);
    const uint64_t used = Info(kUsedMemory);
    uint64_t address = 1;

    // svcSetHeapSize: 2 MiB steps below 8 GiB, no more than the process's memory.
    CHECK(1, SetHeapSize(kPage, &address) == kInvalidSize);
    CHECK(2, SetHeapSize(8ULL << 30, &address) == kInvalidSize);
    CHECK(3, SetHeapSize(4ULL << 30, &address) == kOutOfMemory);
    CHECK(4, Query(heap).state == kStateFree);
    CHECK(5, SetHeapSize(4 * kMiB, &address) == kSuccess && address == heap);
    CHECK(6, Is(Query(heap + kMiB), heap, 4 * kMiB, kStateNormal, kReadWrite, 0));
    CHECK(7, Info(kUsedMemory) == used + (4 * kMiB));
    *At(heap) = 11;
    *At(heap + (3 * kMiB)) = 33;
    CHECK(8, SetHeapSize(6 * kMiB, &address) == kSuccess && address == heap);
    CHECK(9, Is(Query(heap), heap, 6 * kMiB, kStateNormal, kReadWrite, 0));
    CHECK(10, *At(heap) == 11 && *At(heap + (3 * kMiB)) == 33 && *At(heap + (5 * kMiB)) == 0);
    // Shrinking takes only plain heap pages.
    CHECK(11, SetMemoryPermission(heap + (5 * kMiB), kPage, kRead) == kSuccess);
    CHECK(12, SetHeapSize(2 * kMiB, &address) == kInvalidCurrentMemory);
    CHECK(13, SetMemoryPermission(heap + (5 * kMiB), kPage, kReadWrite) == kSuccess);
    CHECK(14, Is(Query(heap + (5 * kMiB)), heap, 6 * kMiB, kStateNormal, kReadWrite, 0));
    CHECK(15, SetHeapSize(2 * kMiB, &address) == kSuccess && address == heap);
    CHECK(16, Query(heap + (2 * kMiB)).state == kStateFree && Query(heap + (2 * kMiB)).base == heap + (2 * kMiB));
    CHECK(17, Info(kUsedMemory) == used + (2 * kMiB));
    CHECK(18, SetHeapSize(4 * kMiB, &address) == kSuccess);
    CHECK(19, *At(heap) == 11 && *At(heap + (3 * kMiB)) == 0);  // pages given back come back zeroed
    CHECK(20, SetHeapSize(0, &address) == kSuccess && Query(heap).state == kStateFree);
    CHECK(21, Info(kUsedMemory) == used);
    CHECK(22, SetHeapSize(8 * kMiB, &address) == kSuccess && *At(heap) == 0);

    // svcSetMemoryPermission: None, R or RW, on memory that may be reprotected.
    CHECK(30, SetMemoryPermission(heap + 1, kPage, kRead) == kInvalidAddress);
    CHECK(31, SetMemoryPermission(heap, 0, kRead) == kInvalidSize);
    CHECK(32, SetMemoryPermission(heap, kPage, kReadExecute) == kInvalidNewMemoryPermission);
    CHECK(33, SetMemoryPermission(heap, kPage, 2) == kInvalidNewMemoryPermission);
    CHECK(34, SetMemoryPermission(1ULL << 40, kPage, kReadExecute) == kInvalidNewMemoryPermission);
    CHECK(35, SetMemoryPermission(1ULL << 40, kPage, kRead) == kInvalidCurrentMemory);
    CHECK(36, SetMemoryPermission((uint64_t)&main & ~(uint64_t)(kPage - 1), kPage, kRead) == kInvalidCurrentMemory);
    CHECK(37, SetMemoryPermission(heap + (8 * kMiB), kPage, kRead) == kInvalidCurrentMemory);  // Free
    *At(heap + kPage) = 77;
    CHECK(38, SetMemoryPermission(heap + kPage, kPage, kRead) == kSuccess);
    CHECK(39, Is(Query(heap + kPage), heap + kPage, kPage, kStateNormal, kRead, 0));
    CHECK(40, *At(heap + kPage) == 77);
    CHECK(41, SetMemoryPermission(heap + kPage, kPage, kNone) == kSuccess);
    CHECK(42, Query(heap + kPage).permission == kNone);
    CHECK(43, SetMemoryPermission(heap, 2 * kPage, kReadWrite) == kInvalidCurrentMemory);  // two permissions
    CHECK(44, SetMemoryPermission(heap + kPage, kPage, kReadWrite) == kSuccess);
    CHECK(45, Is(Query(heap + kPage), heap, 8 * kMiB, kStateNormal, kReadWrite, 0) && *At(heap + kPage) == 77);
    const uint64_t data = (uint64_t)spare;
    CHECK(46, Query(data).state == kStateCodeData);
    CHECK(47, SetMemoryPermission(data, kPage, kRead) == kSuccess && Query(data).permission == kRead);
    CHECK(48, SetMemoryPermission(data, kPage, kReadWrite) == kSuccess && Query(data).permission == kReadWrite);
    CHECK(49, kConstant == 0x1234 && Query((uint64_t)&kConstant).state == kStateCode);

    // svcSetMemoryAttribute: Uncached comes and goes; PermissionLocked is only ever set.
    CHECK(50, SetMemoryAttribute(heap, kPage, 0, kUncached) == kInvalidCombination);
    CHECK(51, SetMemoryAttribute(heap, kPage, kDeviceShared, kDeviceShared) == kInvalidCombination);
    CHECK(52, SetMemoryAttribute(heap, kPage, kPermissionLocked, 0) == kInvalidCombination);
    CHECK(53, SetMemoryAttribute(heap + 8, kPage, kUncached, kUncached) == kInvalidAddress);
    CHECK(54, SetMemoryAttribute(heap + (8 * kMiB), kPage, kUncached, kUncached) == kInvalidCurrentMemory);
    CHECK(55, SetMemoryAttribute((uint64_t)&main & ~(uint64_t)(kPage - 1), kPage, kUncached, kUncached) ==
                  kInvalidCurrentMemory);
    CHECK(56, SetMemoryAttribute(heap, kPage, kUncached, kUncached) == kSuccess);
    CHECK(57, Is(Query(heap), heap, kPage, kStateNormal, kReadWrite, kUncached));
    CHECK(58, SetMemoryPermission(heap, kPage, kRead) == kInvalidCurrentMemory);
    CHECK(59, SetHeapSize(0, &address) == kInvalidCurrentMemory);
    // The blocks of a range may differ in the attributes that are set; nothing else.
    CHECK(60, SetMemoryAttribute(heap, 2 * kPage, kUncached, 0) == kSuccess);
    CHECK(61, Is(Query(heap), heap, 8 * kMiB, kStateNormal, kReadWrite, 0));
    CHECK(62, SetMemoryPermission(heap + kPage, kPage, kRead) == kSuccess);
    CHECK(63, SetMemoryAttribute(heap, 2 * kPage, kUncached, kUncached) == kInvalidCurrentMemory);
    CHECK(64, SetMemoryPermission(heap + kPage, kPage, kReadWrite) == kSuccess);
    CHECK(65, SetMemoryAttribute(heap, 2 * kPage, kPermissionLocked, kPermissionLocked) == kInvalidCurrentMemory);

    // The SDK's thread stack: heap pages moved into the stack region, a thread on them, then back.
    enum { kStack = 0x10000, kGuard = 0x4000 };
    const uint64_t source = heap + kMiB;
    uint64_t stack = 0;
    for (uint64_t at = stack_region; at < stack_region_end && stack == 0;) {
        const MemoryInfo block = Query(at);
        if (block.state == kStateFree && block.base + block.size - at >= kStack + (2 * kGuard)) {
            stack = at + kGuard;
        }
        at = block.base + block.size;
    }
    CHECK(70, stack != 0);
    for (uint64_t offset = 0; offset < kStack; offset += kPage) {
        *At(source + offset) = offset + 1;
    }
    CHECK(71, MapMemory(stack + 8, source, kStack) == kInvalidAddress);
    CHECK(72, MapMemory(stack, source, 0) == kInvalidSize);
    CHECK(73, MapMemory(heap + (16 * kMiB), source, kStack) == kInvalidMemoryRegion);
    CHECK(74, MapMemory(stack, (uint64_t)&main & ~(uint64_t)(kPage - 1), kPage) == kInvalidCurrentMemory);
    CHECK(75, MapMemory(stack, heap + (8 * kMiB), kStack) == kInvalidCurrentMemory);  // Free
    CHECK(76, MapMemory(stack, source, kStack) == kSuccess);
    CHECK(77, Is(Query(source), source, kStack, kStateNormal, kNone, kLocked));
    CHECK(78, Is(Query(stack), stack, kStack, kStateStack, kReadWrite, 0));
    CHECK(79, Is(Query(heap), heap, kMiB, kStateNormal, kReadWrite, 0));
    CHECK(80, *At(stack) == 1 && *At(stack + kStack - kPage) == kStack - kPage + 1);
    CHECK(81, MapMemory(stack, heap, kPage) == kInvalidCurrentMemory);                      // not Free
    CHECK(82, MapMemory(stack + kStack + kGuard, source, kPage) == kInvalidCurrentMemory);  // lent
    CHECK(83, SetMemoryPermission(source, kPage, kRead) == kInvalidCurrentMemory);
    CHECK(84, SetMemoryAttribute(stack, kPage, kUncached, kUncached) == kInvalidCurrentMemory &&
                  SetMemoryPermission(stack, kPage, kRead) == kInvalidCurrentMemory);
    CHECK(85, SetHeapSize(0, &address) == kInvalidCurrentMemory);
    const uint32_t thread = CreateAndStart(OnMappedStack, stack, stack + kStack);
    CHECK(86, thread != 0 && Join(thread) == kSuccess);
    CHECK(87, seen_stack >= stack && seen_stack < stack + kStack);
    CHECK(88, *At(stack) == 0x535441434B000001);
    // Unmapping needs the pages that were lent, page for page; a part of them is fine.
    const uint64_t other = heap + (2 * kMiB);
    const uint64_t other_stack = stack + kStack + kGuard;
    CHECK(89, MapMemory(other_stack, other, kPage) == kSuccess);
    CHECK(90, UnmapMemory(stack, heap, kPage) == kInvalidCurrentMemory);  // not lent
    CHECK(91, UnmapMemory(stack, other, kPage) == kInvalidMemoryRegion);  // lent, but elsewhere
    CHECK(92, UnmapMemory(other_stack, source, kPage) == kInvalidMemoryRegion);
    CHECK(93, UnmapMemory(stack + kPage, source, kPage) == kInvalidMemoryRegion);  // off by a page
    CHECK(94, UnmapMemory(heap + (16 * kMiB), source, kPage) == kInvalidMemoryRegion);
    CHECK(95, UnmapMemory(other_stack, other, kPage) == kSuccess);
    // The source's pages lent no longer join their neighbours again; those still lent stay apart.
    const uint64_t heap_end = heap + (8 * kMiB);
    CHECK(96, Query(other_stack).state == kStateFree);
    CHECK(97, Is(Query(other), source + kStack, heap_end - (source + kStack), kStateNormal, kReadWrite, 0));
    const uint64_t last = source + kStack - kPage;
    CHECK(98, UnmapMemory(stack + kStack - kPage, last, kPage) == kSuccess);
    CHECK(99, Is(Query(last), last, heap_end - last, kStateNormal, kReadWrite, 0) && *At(last) == kStack - kPage + 1);
    CHECK(100, Is(Query(stack), stack, kStack - kPage, kStateStack, kReadWrite, 0));
    CHECK(101, UnmapMemory(stack, source, kStack - kPage) == kSuccess);
    CHECK(102, Query(stack).state == kStateFree);
    CHECK(103, Is(Query(source), heap, heap_end - heap, kStateNormal, kReadWrite, 0));  // whole again
    CHECK(104, *At(source) == 0x535441434B000001 && *At(source + kPage) == kPage + 1);

    // Physical memory in the alias region.
    CHECK(110, MapPhysicalMemory(alias + 8, kPage) == kInvalidAddress);
    CHECK(111, MapPhysicalMemory(alias, 0) == kInvalidSize);
    CHECK(112, MapPhysicalMemory(0xFFFFFFFFFFFFF000ULL, 2 * kPage) == kInvalidMemoryRegion);
    CHECK(113, MapPhysicalMemory(heap, kPage) == kInvalidMemoryRegion);
    CHECK(114, MapPhysicalMemory(alias + (16 * kMiB), 4ULL << 30) == kLimitReached);
    const uint64_t used_before = Info(kUsedMemory);
    CHECK(115, MapPhysicalMemory(alias, 2 * kMiB) == kSuccess);
    CHECK(116, Is(Query(alias), alias, 2 * kMiB, kStateNormal, kReadWrite, 0));
    *At(alias + kMiB) = 55;
    CHECK(117, MapPhysicalMemory(alias + kMiB, 2 * kMiB) == kSuccess);  // only what is not mapped
    CHECK(118, Is(Query(alias), alias, 3 * kMiB, kStateNormal, kReadWrite, 0));
    CHECK(119, *At(alias + kMiB) == 55 && *At(alias + (2 * kMiB)) == 0);
    CHECK(120, Info(kUsedMemory) == used_before + (3 * kMiB));
    CHECK(121, MapPhysicalMemory(alias, 3 * kMiB) == kSuccess && Info(kUsedMemory) == used_before + (3 * kMiB));
    CHECK(122, UnmapPhysicalMemory(alias + kMiB, kMiB) == kSuccess);
    CHECK(123, Is(Query(alias), alias, kMiB, kStateNormal, kReadWrite, 0));
    CHECK(124, Is(Query(alias + kMiB), alias + kMiB, kMiB, kStateFree, kNone, 0));
    CHECK(125, Is(Query(alias + (2 * kMiB)), alias + (2 * kMiB), kMiB, kStateNormal, kReadWrite, 0));
    CHECK(126, SetMemoryAttribute(alias, kPage, kUncached, kUncached) == kSuccess);
    CHECK(127, UnmapPhysicalMemory(alias, 3 * kMiB) == kInvalidCurrentMemory);
    CHECK(128, SetMemoryAttribute(alias, kPage, kUncached, 0) == kSuccess);
    CHECK(129, UnmapPhysicalMemory(heap, kPage) == kInvalidMemoryRegion);
    CHECK(130, UnmapPhysicalMemory(alias, 3 * kMiB) == kSuccess);
    CHECK(131, Query(alias).state == kStateFree && Query(alias).base + Query(alias).size >= alias + (3 * kMiB));
    CHECK(132, Info(kUsedMemory) == used_before);
    CHECK(133, UnmapPhysicalMemory(alias, kMiB) == kSuccess);  // nothing mapped: nothing to do

    // Transfer memory: pages lent in place, Locked with what the process keeps of them (None here)
    // until the handle closes; then read-write again, one block with the heap.
    const uint64_t lent = heap + (6 * kMiB);
    uint32_t transfer = 0;
    CHECK(140, CreateTransferMemory(&transfer, lent + 8, kPage, kNone) == kInvalidAddress);
    CHECK(141, CreateTransferMemory(&transfer, lent, 0, kNone) == kInvalidSize &&
                   CreateTransferMemory(&transfer, lent, kPage + 8, kNone) == kInvalidSize);
    CHECK(142, CreateTransferMemory(&transfer, 0xFFFFFFFFFFFFF000ULL, 2 * kPage, kNone) == kInvalidCurrentMemory);
    CHECK(143, CreateTransferMemory(&transfer, lent, kPage, 2) == kInvalidNewMemoryPermission &&
                   CreateTransferMemory(&transfer, lent, kPage, kReadExecute) == kInvalidNewMemoryPermission);
    CHECK(144, CreateTransferMemory(&transfer, 1ULL << 40, kPage, kNone) == kInvalidCurrentMemory);
    CHECK(145, CreateTransferMemory(&transfer, heap + (8 * kMiB), kPage, kNone) == kInvalidCurrentMemory);  // Free
    CHECK(146, CreateTransferMemory(&transfer, (uint64_t)&address & ~(uint64_t)(kPage - 1), kPage, kRead) ==
                   kInvalidCurrentMemory);  // the main thread's stack: Stack pages may not be transferred
    CHECK(147, SetMemoryPermission(lent, kPage, kRead) == kSuccess &&
                   CreateTransferMemory(&transfer, lent, kPage, kRead) == kInvalidCurrentMemory &&
                   SetMemoryPermission(lent, kPage, kReadWrite) == kSuccess);  // read-write pages only
    CHECK(148, SetMemoryAttribute(lent, kPage, kUncached, kUncached) == kSuccess &&
                   CreateTransferMemory(&transfer, lent, kPage, kNone) == kInvalidCurrentMemory &&
                   SetMemoryAttribute(lent, kPage, kUncached, 0) == kSuccess);  // with no attribute
    *At(lent) = 66;
    CHECK(150, CreateTransferMemory(&transfer, lent, 2 * kPage, kNone) == kSuccess && transfer != 0);
    CHECK(151, Is(Query(lent + kPage), lent, 2 * kPage, kStateNormal, kNone, kLocked));
    CHECK(152, Is(Query(heap), heap, 6 * kMiB, kStateNormal, kReadWrite, 0));
    uint32_t again = 0;
    CHECK(153, CreateTransferMemory(&again, lent, kPage, kNone) == kInvalidCurrentMemory);  // Locked already
    CHECK(154, SetMemoryPermission(lent, kPage, kReadWrite) == kInvalidCurrentMemory &&
                   SetMemoryAttribute(lent, kPage, kUncached, kUncached) == kInvalidCurrentMemory);
    CHECK(155, MapMemory(stack, lent, kPage) == kInvalidCurrentMemory);
    CHECK(156, SetHeapSize(6 * kMiB, &address) == kInvalidCurrentMemory);  // shrinking over them
    CHECK(157, CloseHandle(transfer) == kSuccess && CloseHandle(transfer) != kSuccess);
    CHECK(158, Is(Query(lent), heap, 8 * kMiB, kStateNormal, kReadWrite, 0) && *At(lent) == 66);
    // Two next to each other stay two blocks, as lent pages do.
    CHECK(159, CreateTransferMemory(&transfer, lent, kPage, kNone) == kSuccess &&
                   CreateTransferMemory(&again, lent + kPage, kPage, kNone) == kSuccess);
    CHECK(160, Is(Query(lent + kPage), lent + kPage, kPage, kStateNormal, kNone, kLocked));
    CHECK(161, CloseHandle(transfer) == kSuccess && CloseHandle(again) == kSuccess);
    CHECK(162, Is(Query(lent), heap, 8 * kMiB, kStateNormal, kReadWrite, 0));
    // Read-only, the process reads on; .bss pages may be lent too.
    CHECK(163, CreateTransferMemory(&transfer, lent, kPage, kRead) == kSuccess && *At(lent) == 66);
    CHECK(164, Is(Query(lent), lent, kPage, kStateNormal, kRead, kLocked) && CloseHandle(transfer) == kSuccess);
    CHECK(165, CreateTransferMemory(&transfer, data, 2 * kPage, kReadWrite) == kSuccess);
    CHECK(166, Is(Query(data), data, 2 * kPage, kStateCodeData, kReadWrite, kLocked));
    CHECK(167, CloseHandle(transfer) == kSuccess && Query(data).attribute == 0);
    CHECK(168, SetHeapSize(6 * kMiB, &address) == kSuccess);

    // PermissionLocked, last: .bss pages may take it, and keep it.
    CHECK(170, SetMemoryAttribute(data, kPage, kPermissionLocked, kPermissionLocked) == kSuccess);
    CHECK(171, Is(Query(data), data, kPage, kStateCodeData, kReadWrite, kPermissionLocked));
    CHECK(172, SetMemoryPermission(data, kPage, kRead) == kInvalidCurrentMemory);
    CHECK(173, SetMemoryAttribute(data, kPage, kPermissionLocked, kPermissionLocked) == kSuccess);
    return 0;
}
