// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// IPC as Horizon's: sm: over TIPC and CMIF, then Biwa's test service over CMIF with parameters,
// the client's process ID, every buffer kind (A, B, W, X with a receive list C, auto-select),
// handles copied and moved both ways (pseudo-handles and 0 among them), objects as sessions
// (cloned, closed) and in a domain (made, given out with handles, copied out, closed, sent as
// in-objects), a message in the guest's own buffer, the SVC errors, a log line through lm, and the
// reply's pointer data where the kernel puts it by the receive list (the message buffer, one
// entry, an entry each) with the out pointer sizes the request lists. Returns 0 when all is as
// Horizon does it, else the number of the check that failed.

#include "ipc.h"

enum {
    kSuccess = 0,
    kInvalidSize = 0xCA01,
    kInvalidAddress = 0xCC01,
    kInvalidCurrentMemory = 0xD401,
    kInvalidHandle = 0xE401,
    kOutOfResource = 0xCE01,
    kOutOfRange = 0xEE01,
    kSessionClosed = 0xF601,
    kSmInvalidClient = 0x415,
    kSmInvalidServiceName = 0xC15,
};

#define CHECK(number, condition) \
    do {                         \
        if (!(condition)) {      \
            return number;       \
        }                        \
    } while (0)

static Pair CreateEvent(void) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1");
    register uint64_t x2 __asm__("x2");
    __asm__ volatile("svc #0x45" : "=r"(x0), "=r"(x1), "=r"(x2) : : "memory");
    return (Pair){(uint32_t)x1, (uint32_t)x2};  // writable, readable
}

static uint32_t U32(const Reply* reply) { return Get32(reply->out); }
static uint64_t U64(const Reply* reply) {
    uint64_t value;
    __builtin_memcpy(&value, reply->out, 8);
    return value;
}

static uint8_t user_buffer[0x1000] __attribute__((aligned(0x1000)));
static uint8_t data[0x100];
static uint8_t out[0x100] __attribute__((aligned(16)));

// A domain request of `command` to `object` of the domain `session`, with r's in-objects.
static Reply CallDomainWith(uint32_t session, const Req* r, uint32_t object, uint32_t command, const void* in,
                            uint32_t size, uint32_t out_size) {
    uint32_t* m = MessageBuffer();
    Cmif(m, r, command, in, size, object, kDomainSend);
    Reply reply = {0};
    reply.svc = SendSyncRequest(session);
    if (reply.svc == 0) reply = ParseReply(m, 1, 1, out_size);
    return reply;
}

static Reply CallDomain(uint32_t session, uint32_t object, uint32_t command, const void* in, uint32_t size,
                        uint32_t out_size) {
    const Req r = {.type = kCmifRequest};
    return CallDomainWith(session, &r, object, command, in, size, out_size);
}

// The bytes at `address`, `size` of them, are `expected`.
static int Same(uint64_t address, const char* expected, uint32_t size) {
    return __builtin_memcmp((const void*)address, expected, size) == 0;
}

static Reply Control(uint32_t session, uint32_t command, const void* in, uint32_t size) {
    const Req r = {.type = kCmifControl};
    return CallCmif(session, &r, command, in, size, 0);
}

int main(void) {
    const Req plain = {.type = kCmifRequest};
    const uint32_t numbers[2] = {3, 4};
    Reply reply;

    // Named ports: a name of 12 characters has no room for its zero.
    const Pair sm = ConnectToNamedPort("sm:");
    CHECK(1, sm.result == kSuccess && sm.value != 0);
    CHECK(2, ConnectToNamedPort("abcdefghijkl").result == kOutOfRange);

    // sm: over TIPC: a client registers before it gets services; names are checked.
    Req get = {0};
    const uint64_t test_name = ServiceName("biwatest");
    reply = CallTipc(sm.value, &get, 1, &test_name, 8);
    CHECK(3, reply.svc == kSuccess && reply.result == kSmInvalidClient && reply.nmoves == 1 && reply.moves[0] == 0);
    Req registration = {.send_pid = 1};
    const uint64_t zero = 0;
    reply = CallTipc(sm.value, &registration, 0, &zero, 8);
    CHECK(4, reply.svc == kSuccess && reply.result == kSuccess);
    const uint64_t bad_name = 0x61006962ULL;  // "bi", a zero, then an 'a'
    reply = CallTipc(sm.value, &get, 1, &bad_name, 8);
    CHECK(5, reply.result == kSmInvalidServiceName);
    reply = CallTipc(sm.value, &get, 1, &test_name, 8);
    CHECK(6, reply.result == kSuccess && reply.nmoves == 1 && reply.moves[0] != 0);
    const uint32_t test = reply.moves[0];

    // sm: over CMIF, on a session of its own.
    const Pair sm2 = ConnectToNamedPort("sm:");
    CHECK(7, sm2.result == kSuccess);
    const Req with_pid = {.type = kCmifRequest, .send_pid = 1};
    CHECK(8, CallCmif(sm2.value, &with_pid, 0, &zero, 8, 0).result == kSuccess);
    reply = CallCmif(sm2.value, &plain, 1, &test_name, 8, 0);
    CHECK(9, reply.svc == kSuccess && reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t test2 = reply.moves[0];

    // Parameters, the process ID, the pointer buffer's size.
    reply = CallCmif(test, &plain, 0, numbers, 8, 4);
    CHECK(10, reply.svc == kSuccess && reply.result == kSuccess && U32(&reply) == 7);
    reply = CallCmif(test, &with_pid, 9, 0, 0, 12);
    CHECK(11, U64(&reply) == 0x81 && Get32(reply.out + 8) == 1);
    reply = CallCmif(test, &plain, 9, 0, 0, 12);
    CHECK(12, Get32(reply.out + 8) == 0);
    reply = Control(test, 3, 0, 0);
    CHECK(13, reply.result == kSuccess && (Get32(reply.out) & 0xFFFF) == 0x400);

    // Buffers: send into receive, pointer into the receive list (the reply's pointer descriptor
    // names where the data went), auto-select either way, exchange.
    __builtin_memcpy(data, "hello", 5);
    Req ab = {.type = kCmifRequest, .na = 1, .nb = 1};
    ab.a[0] = (Buf){(uint64_t)data, 5};
    ab.b[0] = (Buf){(uint64_t)out, sizeof out};
    reply = CallCmif(test, &ab, 1, 0, 0, 8);
    CHECK(20, reply.result == kSuccess && U64(&reply) == 5 && __builtin_memcmp(out, "olleh", 5) == 0);
    __builtin_memcpy(data, "abc", 3);
    __builtin_memset(out, 0, sizeof out);
    Req xc = {.type = kCmifRequest, .nx = 1, .nc = 1};
    xc.x[0] = (Buf){(uint64_t)data, 3};
    xc.c[0] = (Buf){(uint64_t)out, sizeof out};
    reply = CallCmif(test, &xc, 2, 0, 0, 8);
    CHECK(21, reply.result == kSuccess && U64(&reply) == 3 && __builtin_memcmp(out, "abc", 3) == 0);
    CHECK(22, reply.nx == 1 && reply.x_address[0] == (uint64_t)out && reply.x_size[0] == 3);
    __builtin_memcpy(data, "auto", 4);
    __builtin_memset(out, 0, sizeof out);
    Req by_send = {.type = kCmifRequest, .na = 1, .nb = 1, .nx = 1, .nc = 1};
    by_send.a[0] = (Buf){(uint64_t)data, 4};
    by_send.b[0] = (Buf){(uint64_t)out, 4};
    by_send.x[0] = (Buf){0, 0};
    by_send.c[0] = (Buf){0, 0};
    reply = CallCmif(test, &by_send, 3, 0, 0, 8);
    CHECK(23, U64(&reply) == 4 && __builtin_memcmp(out, "auto", 4) == 0 && reply.nx == 0);
    __builtin_memset(out, 0, sizeof out);
    Req by_pointer = {.type = kCmifRequest, .na = 1, .nb = 1, .nx = 1, .nc = 1};
    by_pointer.a[0] = (Buf){0, 0};
    by_pointer.b[0] = (Buf){0, 0};
    by_pointer.x[0] = (Buf){(uint64_t)data, 4};
    by_pointer.c[0] = (Buf){(uint64_t)out, 16};
    reply = CallCmif(test, &by_pointer, 3, 0, 0, 8);
    CHECK(24, U64(&reply) == 4 && __builtin_memcmp(out, "auto", 4) == 0 && reply.nx == 1);
    data[0] = 1;
    data[1] = 2;
    data[2] = 0xFF;
    Req w = {.type = kCmifRequest, .nw = 1};
    w.w[0] = (Buf){(uint64_t)data, 3};
    reply = CallCmif(test, &w, 4, 0, 0, 0);
    CHECK(25, reply.result == kSuccess && data[0] == 2 && data[1] == 3 && data[2] == 0);

    // Handles: a copied one stays the client's, a moved one does not; the reply's are new.
    const Pair event = CreateEvent();
    Req copy = {.type = kCmifRequest, .ncopies = 1};
    copy.copies[0] = event.result;
    reply = CallCmif(test, &copy, 6, 0, 0, 4);
    CHECK(30, U32(&reply) == 1 && Poll(event.value) == kSuccess);
    CHECK(31, CloseHandle(event.result) == kSuccess && CloseHandle(event.value) == kSuccess);
    const Pair moved = CreateEvent();
    Req move = {.type = kCmifRequest, .nmoves = 1};
    move.moves[0] = moved.result;
    reply = CallCmif(test, &move, 7, 0, 0, 4);
    CHECK(32, U32(&reply) == 1 && CloseHandle(moved.result) == kInvalidHandle);
    CHECK(33, CloseHandle(moved.value) == kSuccess);
    reply = CallCmif(test, &plain, 8, 0, 0, 0);
    CHECK(34, reply.ncopies == 1 && Poll(reply.copies[0]) == kSuccess && CloseHandle(reply.copies[0]) == kSuccess);

    // A copied handle may be the current process's or thread's pseudo-handle, or 0 (none); a moved
    // one may be 0 but no pseudo-handle; any other handle that names nothing fails the call.
    Req kind = {.type = kCmifRequest, .ncopies = 1};
    kind.copies[0] = 0xFFFF8001;
    reply = CallCmif(test, &kind, 10, 0, 0, 4);
    CHECK(35, reply.svc == kSuccess && reply.result == kSuccess && U32(&reply) == 2);
    kind.copies[0] = 0xFFFF8000;
    reply = CallCmif(test, &kind, 10, 0, 0, 4);
    CHECK(36, reply.svc == kSuccess && U32(&reply) == 1);
    kind.copies[0] = 0;
    reply = CallCmif(test, &kind, 10, 0, 0, 4);
    CHECK(37, reply.svc == kSuccess && U32(&reply) == 0);
    kind.copies[0] = 0x1234;
    CHECK(38, CallCmif(test, &kind, 10, 0, 0, 4).svc == kInvalidHandle);
    Req pseudo_move = {.type = kCmifRequest, .nmoves = 1};
    pseudo_move.moves[0] = 0xFFFF8001;
    const uint32_t pseudo_moved = CallCmif(test, &pseudo_move, 7, 0, 0, 4).svc;
    pseudo_move.moves[0] = 0;
    reply = CallCmif(test, &pseudo_move, 7, 0, 0, 4);
    CHECK(39, pseudo_moved == kInvalidHandle && reply.svc == kSuccess && U32(&reply) == 0);

    // Objects as sessions: a sub-object, a clone of it (the same object), a close.
    reply = CallCmif(test, &plain, 5, 0, 0, 0);
    CHECK(40, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t counter = reply.moves[0];
    reply = CallCmif(counter, &plain, 0, 0, 0, 4);
    CHECK(41, U32(&reply) == 1);
    reply = CallCmif(counter, &plain, 0, 0, 0, 4);
    CHECK(42, U32(&reply) == 2);
    reply = Control(counter, 2, 0, 0);
    CHECK(43, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t clone = reply.moves[0];
    reply = CallCmif(clone, &plain, 0, 0, 0, 4);
    CHECK(44, U32(&reply) == 3);
    uint32_t* m = MessageBuffer();
    const Req close = {.type = kCmifClose};
    Hipc(m, &close, 0);
    CHECK(45, SendSyncRequest(clone) == kSessionClosed);
    CHECK(46, CallCmif(clone, &plain, 0, 0, 0, 4).svc == kSessionClosed && CloseHandle(clone) == kSuccess);
    reply = CallCmif(counter, &plain, 1, 0, 0, 4);
    CHECK(47, U32(&reply) == 3);
    reply = CallCmif(test, &plain, 11, 0, 0, 0);
    CHECK(48, reply.result == kSuccess && reply.ncopies == 1 && reply.nmoves == 1 && Poll(reply.copies[0]) == kSuccess);
    CHECK(49, CloseHandle(reply.copies[0]) == kSuccess && CloseHandle(reply.moves[0]) == kSuccess);

    // A domain: the session's object is 1; objects it gives out get IDs; one copied out to a
    // session of its own outlives its closing in the domain.
    reply = Control(test2, 0, 0, 0);
    CHECK(50, reply.result == kSuccess && U32(&reply) == 1);
    const uint32_t five_six[2] = {5, 6};
    reply = CallDomain(test2, 1, 0, five_six, 8, 4);
    CHECK(51, reply.svc == kSuccess && reply.result == kSuccess && U32(&reply) == 11 && reply.objects == 0);
    reply = CallDomain(test2, 1, 5, 0, 0, 0);
    CHECK(52, reply.result == kSuccess && reply.objects == 1 && reply.object > 1 && reply.nmoves == 0);
    const uint32_t object = reply.object;
    reply = CallDomain(test2, object, 0, 0, 0, 4);
    CHECK(53, U32(&reply) == 1);
    reply = Control(test2, 1, &object, 4);
    CHECK(54, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t copied = reply.moves[0];
    reply = CallCmif(copied, &plain, 0, 0, 0, 4);
    CHECK(55, U32(&reply) == 2);
    Cmif(m, &plain, 0, 0, 0, object, kDomainClose);
    CHECK(56, SendSyncRequest(test2) == kSuccess);
    reply = CallCmif(copied, &plain, 0, 0, 0, 4);
    CHECK(57, U32(&reply) == 3);
    // Closing one object leaves the domain's others; a domain's reply carries copied handles
    // along with its objects' IDs.
    reply = CallDomain(test2, 1, 0, five_six, 8, 4);
    CHECK(58, reply.result == kSuccess && U32(&reply) == 11);
    reply = CallDomain(test2, 1, 11, 0, 0, 0);
    const uint32_t with_event = reply.object;
    const int domain_copy = reply.result == kSuccess && reply.objects == 1 && reply.ncopies == 1 && reply.nmoves == 0 &&
                            Poll(reply.copies[0]) == kSuccess && CloseHandle(reply.copies[0]) == kSuccess &&
                            with_event != object;
    reply = CallDomain(test2, with_event, 0, 0, 0, 4);
    CHECK(59, domain_copy && reply.result == kSuccess && U32(&reply) == 1);
    // In-objects: the domain's own objects, by their IDs after the payload.
    reply = CallDomain(test2, 1, 5, 0, 0, 0);
    const uint32_t second = reply.object;
    CallDomain(test2, second, 0, 0, 0, 4);
    reply = CallDomain(test2, second, 0, 0, 0, 4);
    CHECK(65, reply.result == kSuccess && U32(&reply) == 2);
    Req counters = {.type = kCmifRequest, .nobjects = 2};
    counters.objects[0] = with_event;
    counters.objects[1] = second;
    reply = CallDomainWith(test2, &counters, 1, 15, 0, 0, 4);
    CHECK(66, reply.svc == kSuccess && reply.result == kSuccess && U32(&reply) == 3);
    // The out pointer sizes come after the in-objects too.
    const uint8_t none = 0;
    __builtin_memcpy(data, "wxyz", 4);
    Req sized = {.type = kCmifRequest, .nx = 1, .nc = 1, .nsizes = 2, .nobjects = 1};
    sized.objects[0] = second;
    sized.x[0] = (Buf){(uint64_t)data, 4};
    sized.c[0] = (Buf){(uint64_t)out, 0x40};
    sized.out_sizes[0] = 2;
    sized.out_sizes[1] = 4;
    reply = CallDomainWith(test2, &sized, 1, 14, &none, 1, 4);
    CHECK(67, reply.svc == kSuccess && Get32(reply.out) == (2u | (4u << 16)) && Same((uint64_t)out + 16, "wxyz", 4));
    // A clone of a domain's session is another session of the same domain (the SDK's session pools
    // clone with CloneCurrentObjectEx): objects made through either are the other's too, and the
    // domain outlives the clone's closing.
    reply = Control(test2, 4, 0, 0);
    const uint32_t twin = reply.moves[0];
    const int cloned = reply.result == kSuccess && reply.nmoves == 1;
    reply = CallDomain(twin, 1, 5, 0, 0, 0);
    const uint32_t shared = reply.object;
    const int made = reply.result == kSuccess && reply.objects == 1 && shared > second;
    reply = CallDomain(test2, shared, 0, 0, 0, 4);
    const int seen = reply.result == kSuccess && U32(&reply) == 1;
    reply = CallDomain(twin, shared, 0, 0, 0, 4);
    CHECK(68, cloned && made && seen && reply.result == kSuccess && U32(&reply) == 2);
    CHECK(69, CloseHandle(twin) == kSuccess);
    reply = CallDomain(test2, shared, 0, 0, 0, 4);
    CHECK(73, reply.result == kSuccess && U32(&reply) == 3);

    // The guest's own buffer: whole pages.
    Cmif((uint32_t*)user_buffer, &plain, 0, numbers, 8, 0, 0);
    CHECK(60, SendSyncRequestWithUserBuffer((uint64_t)user_buffer, sizeof user_buffer, test) == kSuccess);
    reply = ParseReply((const uint32_t*)user_buffer, 1, 0, 4);
    CHECK(61, reply.result == kSuccess && U32(&reply) == 7);
    CHECK(62, SendSyncRequestWithUserBuffer((uint64_t)user_buffer + 8, sizeof user_buffer, test) == kInvalidAddress);
    CHECK(63, SendSyncRequestWithUserBuffer((uint64_t)user_buffer, 0, test) == kInvalidSize);
    CHECK(64, SendSyncRequestWithUserBuffer((uint64_t)user_buffer, sizeof user_buffer, 0x1234) == kInvalidHandle);

    // The SVC's own errors: no session, a buffer the client may not use.
    Cmif(m, &plain, 0, numbers, 8, 0, 0);
    CHECK(70, SendSyncRequest(0x1234) == kInvalidHandle);
    const Pair other = CreateEvent();
    Cmif(m, &plain, 0, numbers, 8, 0, 0);
    CHECK(71, SendSyncRequest(other.value) == kInvalidHandle);
    Req unmapped = {.type = kCmifRequest, .na = 1, .nb = 1};
    unmapped.a[0] = (Buf){0x1300000000ULL, 16};
    unmapped.b[0] = (Buf){(uint64_t)out, 16};
    CHECK(72, CallCmif(test, &unmapped, 1, 0, 0, 8).svc == kInvalidCurrentMemory);

    // lm: a logger, and a log packet with one line of text.
    const uint32_t lm = GetService(sm.value, "lm");
    CHECK(80, lm != 0);
    reply = CallCmif(lm, &with_pid, 0, &zero, 8, 0);
    CHECK(81, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t logger = reply.moves[0];
    static const char kLine[] = "hello from lm";
    uint8_t* packet = data;
    __builtin_memset(packet, 0, 0x18);
    packet[0x10] = 3;  // the message's head and tail
    packet[0x12] = 1;  // info
    const uint32_t payload = 2 + (sizeof kLine - 1);
    Put32(packet + 0x14, payload);
    packet[0x18] = 2;                 // text
    packet[0x19] = sizeof kLine - 1;  // its size
    __builtin_memcpy(packet + 0x1A, kLine, sizeof kLine - 1);
    Req log = {.type = kCmifRequest, .na = 1, .nx = 1};
    log.a[0] = (Buf){(uint64_t)packet, 0x18 + payload};
    log.x[0] = (Buf){0, 0};
    CHECK(82, CallCmif(logger, &log, 0, 0, 0, 0).result == kSuccess);

    // Closing: TIPC's close, CMIF's detach.
    Hipc(m, &(Req){.type = kTipcClose}, 0);
    CHECK(90, SendSyncRequest(sm.value) == kSessionClosed && CloseHandle(sm.value) == kSuccess);
    CHECK(91, CallCmif(sm2.value, &with_pid, 4, &zero, 8, 0).result == kSuccess);

    // The reply's pointer data, two pieces (the second each byte plus one), with the sizes the
    // request lists after its one byte of parameters: packed 16-byte aligned into the one entry.
    const uint8_t one = 1;
    __builtin_memcpy(data, "abcde", 5);
    __builtin_memset(out, 0, sizeof out);
    Req split = {.type = kCmifRequest, .nx = 1, .nc = 1, .nsizes = 2};
    split.x[0] = (Buf){(uint64_t)data, 5};
    split.c[0] = (Buf){(uint64_t)out, 0x40};
    split.out_sizes[0] = 3;
    split.out_sizes[1] = 5;
    reply = CallCmif(test, &split, 14, &one, 1, 4);
    CHECK(100, reply.svc == kSuccess && Get32(reply.out) == (3u | (5u << 16)) && reply.nx == 2);
    CHECK(101, reply.x_address[0] == (uint64_t)out && reply.x_size[0] == 3 && Same((uint64_t)out, "abc", 3));
    CHECK(102,
          reply.x_address[1] == (uint64_t)out + 16 && reply.x_size[1] == 5 && Same((uint64_t)out + 16, "bcdef", 5));
    // An entry each: each piece into its own.
    __builtin_memset(out, 0, sizeof out);
    split.nc = 2;
    split.c[0] = (Buf){(uint64_t)out + 0x40, 3};
    split.c[1] = (Buf){(uint64_t)out, 5};
    reply = CallCmif(test, &split, 14, &one, 1, 4);
    CHECK(103,
          reply.svc == kSuccess && reply.x_address[0] == (uint64_t)out + 0x40 && Same((uint64_t)out + 0x40, "abc", 3));
    CHECK(104, reply.x_address[1] == (uint64_t)out && reply.x_size[1] == 5 && Same((uint64_t)out, "bcdef", 5));
    // The message buffer itself: after the reply's raw data, 16-byte aligned.
    split.nc = 0;
    split.to_message_buffer = 1;
    reply = CallCmif(test, &split, 14, &one, 1, 4);
    const uint64_t tls = (uint64_t)MessageBuffer();
    CHECK(105, reply.svc == kSuccess && reply.nx == 2 && reply.x_address[0] > (uint64_t)(reply.out + 4) &&
                   reply.x_address[0] % 16 == 0 && reply.x_address[1] == reply.x_address[0] + 16 &&
                   reply.x_address[1] + 5 <= tls + 0x100);
    CHECK(106, Same(reply.x_address[0], "abc", 3) && Same(reply.x_address[1], "bcdef", 5));
    // Pieces that do not fit fail the request: OutOfResource, and no reply.
    split.to_message_buffer = 0;
    split.nc = 1;
    split.c[0] = (Buf){(uint64_t)out, 20};
    CHECK(107, CallCmif(test, &split, 14, &one, 1, 4).svc == kOutOfResource);
    split.nc = 2;
    split.c[0] = (Buf){(uint64_t)out, 3};
    split.c[1] = (Buf){(uint64_t)out + 0x40, 4};
    CHECK(108, CallCmif(test, &split, 14, &one, 1, 4).svc == kOutOfResource);
    split.nc = 0;
    CHECK(109, CallCmif(test, &split, 14, &one, 1, 4).svc == kOutOfResource);  // no receive list
    return 0;
}
