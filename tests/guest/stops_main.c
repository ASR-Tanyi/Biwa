// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The guest side of the stop tests (guest.stops.<case>, stops_expect.cmake): the last byte of the
// program ID (svcGetInfo ProgramId) picks a way to stop, reached through two calls so that the
// report's backtrace has frames to show. Every case must end the process with the runtime's report
// (exit code 3); main returning means the case did not stop.

#include <stdint.h>

#include "ipc.h"
#include "nvn.h"
#include "vi.h"

enum { kPage = 0x1000, kMiB = 0x100000, kStack = 0x10000, kGuard = 0x4000 };
enum { kStateFree = 0 };
enum {
    kLent = 1,               // a read of heap pages lent to the stack region with svcMapMemory
    kNoAccess = 2,           // a read of heap pages made inaccessible with svcSetMemoryPermission
    kReadOnly = 3,           // a write to heap pages made read-only
    kBreak = 4,              // BRK #0x1234
    kSvc = 5,                // an SVC the runtime does not implement (CallSecureMonitor)
    kInfo = 6,               // svcGetInfo for something it does not report (ResourceLimit)
    kThread = 7,             // a read of free memory on a second thread
    kPanic = 8,              // svcOutputDebugString, a notification svcBreak (which returns), then a panic
    kPort = 9,               // svcConnectToNamedPort to a port the runtime does not have
    kService = 10,           // sm: GetServiceHandle of a service the NPDM allows that the runtime does not have
    kCommand = 11,           // a CMIF command the test service does not know
    kSharedTwice = 12,       // time:u's shared memory mapped at a second address while mapped at a first
    kTransferred = 13,       // a read of heap pages lent as transfer memory the process keeps no access to
    kInObject = 14,          // a domain request with an in-object the domain does not have
    kSharedWrite = 15,       // a write to hid's shared memory, read-only for the process, after hid wrote it
    kNvnUnimplemented = 16,  // a call of an NVN function Biwa does not implement
    kNvnUninitialized = 17,  // nvnQueueInitialize with a builder whose device is not initialised
    kViTransact = 18,        // a transaction on an open layer's binder (vi's relay service)
    kViBinder = 19,          // AdjustRefcount of a binder no open layer has
};
enum { kHeapRegion = 4, kStackRegion = 14, kStackRegionSize = 15, kProgramId = 18, kResourceLimit = 9 };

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

static uint64_t Info(uint32_t type) {
    register uint64_t x1 __asm__("x1") = type;
    register uint64_t x2 __asm__("x2") = 0xFFFF8001;  // the current process
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x0 __asm__("x0");
    __asm__ volatile("svc #0x29" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3) : "memory");
    return x0 == 0 ? x1 : 0;
}

static uint64_t Heap(void) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = 2 * kMiB;
    __asm__ volatile("svc #0x1" : "=r"(x0), "+r"(x1) : : "memory");
    return x1;
}

static void SetMemoryPermission(uint64_t address, uint64_t size, uint32_t permission) {
    register uint64_t x0 __asm__("x0") = address;
    register uint64_t x1 __asm__("x1") = size;
    register uint64_t x2 __asm__("x2") = permission;
    __asm__ volatile("svc #0x2" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
}

static void MapMemory(uint64_t destination, uint64_t source, uint64_t size) {
    register uint64_t x0 __asm__("x0") = destination;
    register uint64_t x1 __asm__("x1") = source;
    register uint64_t x2 __asm__("x2") = size;
    __asm__ volatile("svc #0x4" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
}

static uint32_t OutputDebugString(const char* text, uint64_t size) {
    register uint64_t x0 __asm__("x0") = (uint64_t)text;
    register uint64_t x1 __asm__("x1") = size;
    __asm__ volatile("svc #0x27" : "+r"(x0) : "r"(x1) : "memory");
    return (uint32_t)x0;
}

static uint32_t MapShared(uint32_t handle, uint64_t address, uint64_t size, uint32_t permission) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = address;
    register uint64_t x2 __asm__("x2") = size;
    register uint64_t x3 __asm__("x3") = permission;
    __asm__ volatile("svc #0x13" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return (uint32_t)x0;
}

static uint32_t CreateTransferMemory(uint64_t address, uint64_t size, uint32_t permission) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = address;
    register uint64_t x2 __asm__("x2") = size;
    register uint64_t x3 __asm__("x3") = permission;
    __asm__ volatile("svc #0x15" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3) : "memory");
    return (uint32_t)x0;
}

static void Break(uint32_t reason, uint64_t address, uint64_t size) {
    register uint64_t x0 __asm__("x0") = reason;
    register uint64_t x1 __asm__("x1") = address;
    register uint64_t x2 __asm__("x2") = size;
    __asm__ volatile("svc #0x26" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
}

static MemoryInfo Query(uint64_t address) {
    MemoryInfo info = {0};
    register uint64_t x0 __asm__("x0") = (uint64_t)&info;
    register uint64_t x1 __asm__("x1");
    register uint64_t x2 __asm__("x2") = address;
    __asm__ volatile("svc #0x6" : "+r"(x0), "=r"(x1) : "r"(x2) : "memory");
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
    const uint32_t handle = (uint32_t)x1;
    register uint64_t start __asm__("x0") = handle;
    __asm__ volatile("svc #0x9" : "+r"(start) : : "memory");
    return handle;
}

static void Join(uint32_t handle) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)&handle;
    register uint64_t x2 __asm__("x2") = 1;
    register uint64_t x3 __asm__("x3") = (uint64_t)-1;
    __asm__ volatile("svc #0x18" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "m"(handle) : "memory");
}

static volatile uint64_t sink;
static uint8_t thread_stack[0x4000] __attribute__((aligned(16)));

// Leaves: the report finds their caller in x30.
__attribute__((noinline)) static uint64_t Read(uint64_t address) { return *(volatile uint64_t*)address; }
__attribute__((noinline)) static void Write(uint64_t address, uint64_t value) { *(volatile uint64_t*)address = value; }

static void ReadOnThread(uint64_t address) {
    sink = Read(address);
    __asm__ volatile("svc #0xA" ::: "memory");  // ExitThread
}

// A free range in the stack region, between guard pages, as the SDK finds one.
static uint64_t FreeStack(void) {
    const uint64_t end = Info(kStackRegion) + Info(kStackRegionSize);
    for (uint64_t at = Info(kStackRegion); at < end;) {
        const MemoryInfo block = Query(at);
        if (block.state == kStateFree && block.base + block.size - at >= kStack + (2 * kGuard)) {
            return at + kGuard;
        }
        at = block.base + block.size;
    }
    return 0;
}

// NVN calls, each in a frame of its own below Stop's.
__attribute__((noinline)) static void CallUnimplemented(void) {
    void (*const missing)(int) = (void (*)(int))(void*)nvnBootstrapLoader("nvnNoSuchFunction");
    missing(1);
    sink += 1;
}

__attribute__((noinline)) static void InitializeQueue(void) {
    static NVNdevice device;  // never initialised
    static NVNqueue queue;
    NvnLoad((PFNNVNDEVICEGETPROCADDRESSPROC)(void*)nvnBootstrapLoader("nvnDeviceGetProcAddress"), 0);
    NVNqueueBuilder builder;
    nvnQueueBuilderSetDevice(&builder, &device);
    nvnQueueBuilderSetDefaults(&builder);
    sink = (uint64_t)nvnQueueInitialize(&queue, &builder);
}

__attribute__((noinline)) static void Transact(void) {
    static uint8_t window[0x100];
    static uint8_t parcel[0x40];
    static uint8_t parcel_reply[0x40];
    const uint32_t sm = ConnectToNamedPort("sm:").value;
    const uint32_t service = ViDisplayService(sm, "vi:u", 0);
    const uint32_t relay = ViObject(service, 100, 0, 0);
    const uint64_t layer = ViApplicationLayer(sm);
    ViOpenLayer(service, layer, window);
    Req r = {.type = kCmifRequest, .na = 1, .nb = 1};
    r.a[0] = (Buf){(uint64_t)parcel, sizeof parcel};
    r.b[0] = (Buf){(uint64_t)parcel_reply, sizeof parcel_reply};
    const uint32_t in[3] = {(uint32_t)ViWindowBinder(window), 1, 0};  // binder, code 1 (RequestBuffer), flags
    sink = CallCmif(relay, &r, 0, in, sizeof in, 0).result;
}

__attribute__((noinline)) static void AdjustRefcount(void) {
    const uint32_t sm = ConnectToNamedPort("sm:").value;
    const uint32_t relay = ViObject(ViDisplayService(sm, "vi:u", 0), 100, 0, 0);
    const Req plain = {.type = kCmifRequest};
    const int32_t in[3] = {99, 1, 0};  // binder 99: no layer has it
    sink = CallCmif(relay, &plain, 1, in, sizeof in, 0).result;
}

__attribute__((noinline)) static void Stop(int which) {
    switch (which) {
        case kLent: {
            const uint64_t heap = Heap();
            MapMemory(FreeStack(), heap, kStack);
            sink = Read(heap);
            break;
        }
        case kNoAccess: {
            const uint64_t heap = Heap();
            SetMemoryPermission(heap, kPage, 0);
            sink = Read(heap);
            break;
        }
        case kReadOnly: {
            const uint64_t heap = Heap();
            SetMemoryPermission(heap, kPage, 1);
            Write(heap + 8, 1);
            break;
        }
        case kBreak:
            __asm__ volatile("brk #0x1234" ::: "memory");
            break;
        case kSvc:
            __asm__ volatile("svc #0x7F" ::: "memory");
            break;
        case kInfo:
            sink = Info(kResourceLimit);
            break;
        case kPanic: {
            static const char kText[] = "about to panic\n";
            static const uint8_t kNotice[8] = {1, 2, 3, 4, 5, 6, 7, 8};
            static const uint32_t kResult = 0x2A02;  // module 2, description 21: what the SDK's aborts pass
            if (OutputDebugString(kText, sizeof kText - 1) != 0) {
                break;
            }
            Break(0x80000004, (uint64_t)kNotice, sizeof kNotice);  // PostLoadDll, only a notification
            Break(0, (uint64_t)&kResult, sizeof kResult);          // Panic
            break;
        }
        case kPort:
            sink = ConnectToNamedPort("nope:").result;
            break;
        case kService:
            sink = GetService(ConnectToNamedPort("sm:").value, "biwanope");
            break;
        case kCommand: {
            const Req plain = {.type = kCmifRequest};
            sink = CallCmif(GetService(ConnectToNamedPort("sm:").value, "biwatest"), &plain, 99, 0, 0, 0).result;
            break;
        }
        case kSharedTwice: {
            const Req plain = {.type = kCmifRequest};
            const Reply reply = CallCmif(GetService(ConnectToNamedPort("sm:").value, "time:u"), &plain, 20, 0, 0, 0);
            if (MapShared(reply.copies[0], 0x1100000000ULL, 0x1000, 1) == 0) {
                sink = MapShared(reply.copies[0], 0x1100010000ULL, 0x1000, 1);
            }
            break;
        }
        case kTransferred: {
            const uint64_t heap = Heap();
            if (CreateTransferMemory(heap, kPage, 0) == 0) {
                sink = Read(heap);
            }
            break;
        }
        case kInObject: {
            const uint32_t test = GetService(ConnectToNamedPort("sm:").value, "biwatest");
            const Req control = {.type = kCmifControl};
            CallCmif(test, &control, 0, 0, 0, 0);  // a domain: its object is 1
            Req request = {.type = kCmifRequest, .nobjects = 1};
            request.objects[0] = 99;
            Cmif(MessageBuffer(), &request, 15, 0, 0, 1, kDomainSend);
            sink = SendSyncRequest(test);
            break;
        }
        case kSharedWrite: {
            const uint32_t sm = ConnectToNamedPort("sm:").value;
            const Req plain = {.type = kCmifRequest};
            const Req with_pid = {.type = kCmifRequest, .send_pid = 1};
            const uint64_t aruid = 0x81;
            const Reply resource = CallCmif(GetService(sm, "hid"), &with_pid, 0, &aruid, 8, 0);
            const Reply memory = CallCmif(resource.moves[0], &plain, 0, 0, 0, 0);
            if (MapShared(memory.copies[0], 0x1100000000ULL, 0x40000, 1) == 0) {
                const uint64_t sample[3] = {0, 0, 0};  // no buttons, the sticks at rest
                CallCmif(GetService(sm, "biwatest"), &plain, 16, sample, sizeof sample, 0);
                Write(0x1100000000ULL + 0x9A00, 1);
            }
            break;
        }
        case kNvnUnimplemented:
            CallUnimplemented();
            break;
        case kNvnUninitialized:
            InitializeQueue();
            break;
        case kViTransact:
            Transact();
            break;
        case kViBinder:
            AdjustRefcount();
            break;
        case kThread:
            Join(CreateAndStart(ReadOnThread, Info(kHeapRegion) + (64 * kMiB),
                                (uint64_t)(thread_stack + sizeof thread_stack)));
            break;
        default:
            break;
    }
}

__attribute__((noinline)) static void Level2(int which) {
    Stop(which);
    sink += 2;
}

__attribute__((noinline)) static void Level1(int which) {
    Level2(which);
    sink += 1;
}

int main(void) {
    const int which = (int)(Info(kProgramId) & 0xFF);
    Level1(which);
    return 0x40 + which;
}
