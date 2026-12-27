// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Guest-side IPC for the test programs, written from the message layouts (HIPC, CMIF, TIPC) as a
// client library would: requests built in the message buffer, replies read back.

#ifndef BIWA_TESTS_GUEST_IPC_H
#define BIWA_TESTS_GUEST_IPC_H

#include <stdint.h>

enum { kTipcClose = 15, kTipcFirst = 16, kCmifClose = 2, kCmifRequest = 4, kCmifControl = 5 };
enum { kDomainSend = 1, kDomainClose = 2 };

typedef struct Buf {
    uint64_t address;
    uint64_t size;
} Buf;

typedef struct Req {
    uint16_t type;
    int send_pid;
    uint32_t copies[2];
    uint32_t ncopies;
    uint32_t moves[2];
    uint32_t nmoves;
    Buf x[2];  // pointers
    uint32_t nx;
    Buf a[2];  // sends
    uint32_t na;
    Buf b[3];  // receives
    uint32_t nb;
    Buf w[1];  // exchanges
    uint32_t nw;
    Buf c[2];  // receive list
    uint32_t nc;
    int to_message_buffer;  // pointer data of the reply into the message buffer (receive list type 1)
    uint16_t out_sizes[2];  // the out pointer sizes CMIF lists after the parameters
    uint32_t nsizes;
    uint32_t objects[2];  // a domain request's in-objects
    uint32_t nobjects;
} Req;

typedef struct Reply {
    uint32_t svc;     // the SVC's result
    uint32_t result;  // the command's
    uint32_t copies[2];
    uint32_t ncopies;
    uint32_t moves[2];
    uint32_t nmoves;
    uint32_t nx;  // pointer descriptors, the first two's addresses and sizes
    uint64_t x_address[2];
    uint32_t x_size[2];
    const uint8_t* out;  // the outputs
    uint32_t objects;    // in a domain: how many objects, and the first's ID
    uint32_t object;
} Reply;

typedef struct Pair {
    uint32_t result;
    uint32_t value;
} Pair;

static inline uint32_t* MessageBuffer(void) {
    uint64_t tls;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(tls));
    return (uint32_t*)tls;
}

static inline void Put32(uint8_t* at, uint32_t value) { __builtin_memcpy(at, &value, 4); }
static inline uint32_t Get32(const uint8_t* at) {
    uint32_t value;
    __builtin_memcpy(&value, at, 4);
    return value;
}

// The headers and descriptors; returns the raw data's word index.
static inline uint32_t Hipc(uint32_t* m, const Req* r, uint32_t raw_words) {
    uint32_t i = 0;
    const int special = r->send_pid || r->ncopies != 0 || r->nmoves != 0;
    const uint32_t list = r->to_message_buffer ? 1 : r->nc == 0 ? 0 : r->nc == 1 ? 2 : r->nc + 2;
    m[i++] = r->type | (r->nx << 16) | (r->na << 20) | (r->nb << 24) | (r->nw << 28);
    m[i++] = raw_words | (list << 10) | (special ? 1u << 31 : 0);
    if (special) {
        m[i++] = (r->send_pid ? 1u : 0u) | (r->ncopies << 1) | (r->nmoves << 5);
        if (r->send_pid) {
            m[i++] = 0xDEADBEEF;  // the kernel writes the process ID over it
            m[i++] = 0xDEADBEEF;
        }
        for (uint32_t k = 0; k < r->ncopies; ++k) m[i++] = r->copies[k];
        for (uint32_t k = 0; k < r->nmoves; ++k) m[i++] = r->moves[k];
    }
    for (uint32_t k = 0; k < r->nx; ++k) {
        const uint64_t a = r->x[k].address;
        m[i++] = k | (uint32_t)(((a >> 36) & 0x3F) << 6) | (uint32_t)(((a >> 32) & 0xF) << 12) |
                 (uint32_t)(r->x[k].size << 16);
        m[i++] = (uint32_t)a;
    }
    const Buf* lists[3] = {r->a, r->b, r->w};
    const uint32_t counts[3] = {r->na, r->nb, r->nw};
    for (int l = 0; l < 3; ++l) {
        for (uint32_t k = 0; k < counts[l]; ++k) {
            const uint64_t a = lists[l][k].address;
            const uint64_t s = lists[l][k].size;
            m[i++] = (uint32_t)s;
            m[i++] = (uint32_t)a;
            m[i++] = (uint32_t)(((a >> 36) & 0x3FFFFF) << 2) | (uint32_t)(((s >> 32) & 0xF) << 24) |
                     (uint32_t)(((a >> 32) & 0xF) << 28);
        }
    }
    return i;
}

static inline void ReceiveList(uint32_t* m, uint32_t at, const Req* r) {
    for (uint32_t k = 0; k < r->nc; ++k) {
        m[at++] = (uint32_t)r->c[k].address;
        m[at++] = (uint32_t)((r->c[k].address >> 32) & 0xFFFF) | (uint32_t)(r->c[k].size << 16);
    }
}

// A CMIF request (or control request, by r->type) of `command` with `size` bytes of parameters;
// with a domain object, a domain request of `domain_type` to it, with r's in-objects after the
// payload. r's out pointer sizes follow, where libnx's cmifMakeRequest puts them: counted from
// the raw data's start with 16 bytes kept for alignment, then halfword-aligned.
static inline void Cmif(uint32_t* m, const Req* r, uint32_t command, const void* in, uint32_t size, uint32_t object,
                        uint8_t domain_type) {
    const uint32_t domain = object != 0 ? 16 + (4 * r->nobjects) : 0;
    const uint32_t sizes_at = (16 + domain + 16 + size + 1) & ~1u;
    const uint32_t raw_words = (sizes_at + (2 * r->nsizes) + 3) / 4;
    const uint32_t raw = Hipc(m, r, raw_words);
    uint8_t* base = (uint8_t*)m;
    __builtin_memset(base + raw * 4, 0, raw_words * 4);
    uint32_t at = (raw * 4 + 15) & ~15u;
    if (object != 0) {
        base[at] = domain_type;
        base[at + 1] = (uint8_t)r->nobjects;
        const uint16_t data = (uint16_t)(16 + size);
        __builtin_memcpy(base + at + 2, &data, 2);
        Put32(base + at + 4, object);
        for (uint32_t k = 0; k < r->nobjects; ++k) Put32(base + at + 16 + data + (4 * k), r->objects[k]);
        at += 16;
    }
    Put32(base + at, 0x49434653);  // SFCI
    Put32(base + at + 4, 0);
    Put32(base + at + 8, command);
    Put32(base + at + 12, 0);
    if (size != 0) __builtin_memcpy(base + at + 16, in, size);
    for (uint32_t k = 0; k < r->nsizes; ++k) __builtin_memcpy(base + raw * 4 + sizes_at + (2 * k), &r->out_sizes[k], 2);
    ReceiveList(m, raw + raw_words, r);
}

// A TIPC request: the type is the command + 16, the raw data the parameters.
static inline void Tipc(uint32_t* m, Req* r, uint32_t command, const void* in, uint32_t size) {
    r->type = (uint16_t)(kTipcFirst + command);
    const uint32_t raw_words = (size + 3) / 4;
    const uint32_t raw = Hipc(m, r, raw_words);
    if (size != 0) __builtin_memcpy((uint8_t*)m + raw * 4, in, size);
    ReceiveList(m, raw + raw_words, r);
}

static inline Reply ParseReply(const uint32_t* m, int cmif, int domain, uint32_t out_size) {
    Reply reply = {0};
    uint32_t i = 2;
    if ((m[1] >> 31) != 0) {
        const uint32_t special = m[i++];
        if ((special & 1) != 0) i += 2;
        reply.ncopies = (special >> 1) & 0xF;
        reply.nmoves = (special >> 5) & 0xF;
        for (uint32_t k = 0; k < reply.ncopies; ++k) {
            const uint32_t h = m[i++];
            if (k < 2) reply.copies[k] = h;
        }
        for (uint32_t k = 0; k < reply.nmoves; ++k) {
            const uint32_t h = m[i++];
            if (k < 2) reply.moves[k] = h;
        }
    }
    reply.nx = (m[0] >> 16) & 0xF;
    for (uint32_t k = 0; k < reply.nx; ++k, i += 2) {
        if (k < 2) {
            reply.x_address[k] =
                m[i + 1] | ((uint64_t)((m[i] >> 12) & 0xF) << 32) | ((uint64_t)((m[i] >> 6) & 0x3F) << 36);
            reply.x_size[k] = m[i] >> 16;
        }
    }
    i += 3 * (((m[0] >> 20) & 0xF) + ((m[0] >> 24) & 0xF) + ((m[0] >> 28) & 0xF));
    const uint8_t* base = (const uint8_t*)m;
    if (!cmif) {
        reply.result = m[i];
        reply.out = base + (i + 1) * 4;
        return reply;
    }
    uint32_t at = (i * 4 + 15) & ~15u;
    if (domain) {
        reply.objects = Get32(base + at);
        at += 16;
    }
    reply.result = Get32(base + at) == 0x4F434653 ? Get32(base + at + 8) : 0xFFFFFFFF;  // SFCO
    reply.out = base + at + 16;
    if (reply.objects != 0) reply.object = Get32(reply.out + out_size);
    return reply;
}

static inline Pair ConnectToNamedPort(const char* name) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)name;
    __asm__ volatile("svc #0x1F" : "=r"(x0), "+r"(x1) : : "memory");
    return (Pair){(uint32_t)x0, (uint32_t)x1};
}

static inline uint32_t SendSyncRequest(uint32_t session) {
    register uint64_t x0 __asm__("x0") = session;
    __asm__ volatile("svc #0x21" : "+r"(x0) : : "memory");
    return (uint32_t)x0;
}

static inline uint32_t SendSyncRequestWithUserBuffer(uint64_t address, uint64_t size, uint32_t session) {
    register uint64_t x0 __asm__("x0") = address;
    register uint64_t x1 __asm__("x1") = size;
    register uint64_t x2 __asm__("x2") = session;
    __asm__ volatile("svc #0x22" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return (uint32_t)x0;
}

// svcWaitSynchronization on one handle without waiting: success when it is signaled, else TimedOut.
static inline uint32_t Poll(uint32_t handle) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)&handle;
    register uint64_t x2 __asm__("x2") = 1;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("svc #0x18" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "m"(handle) : "memory");
    return (uint32_t)x0;
}

static inline uint32_t CloseHandle(uint32_t handle) {
    register uint64_t x0 __asm__("x0") = handle;
    __asm__ volatile("svc #0x16" : "+r"(x0) : : "memory");
    return (uint32_t)x0;
}

// Sends a CMIF request of `command` to `session` and reads its reply.
static inline Reply CallCmif(uint32_t session, const Req* r, uint32_t command, const void* in, uint32_t size,
                             uint32_t out_size) {
    uint32_t* m = MessageBuffer();
    Cmif(m, r, command, in, size, 0, 0);
    Reply reply = {0};
    reply.svc = SendSyncRequest(session);
    if (reply.svc == 0) {
        reply = ParseReply(m, 1, 0, out_size);
    }
    return reply;
}

static inline Reply CallTipc(uint32_t session, Req* r, uint32_t command, const void* in, uint32_t size) {
    uint32_t* m = MessageBuffer();
    Tipc(m, r, command, in, size);
    Reply reply = {0};
    reply.svc = SendSyncRequest(session);
    if (reply.svc == 0) {
        reply = ParseReply(m, 0, 0, 0);
    }
    return reply;
}

// A domain request of `command` to `object` of the domain `session`, with r's in-objects.
static inline Reply CallDomainWith(uint32_t session, const Req* r, uint32_t object, uint32_t command, const void* in,
                                   uint32_t size, uint32_t out_size) {
    uint32_t* m = MessageBuffer();
    Cmif(m, r, command, in, size, object, kDomainSend);
    Reply reply = {0};
    reply.svc = SendSyncRequest(session);
    if (reply.svc == 0) reply = ParseReply(m, 1, 1, out_size);
    return reply;
}

static inline Reply CallDomain(uint32_t session, uint32_t object, uint32_t command, const void* in, uint32_t size,
                               uint32_t out_size) {
    const Req r = {.type = kCmifRequest};
    return CallDomainWith(session, &r, object, command, in, size, out_size);
}

// A service's name as sm: takes it: up to 8 characters in a u64, zeros after.
static inline uint64_t ServiceName(const char* name) {
    uint64_t value = 0;
    for (int i = 0; i < 8 && name[i] != '\0'; ++i) value |= (uint64_t)(uint8_t)name[i] << (8 * i);
    return value;
}

// sm: over TIPC: registers the client and gets a session to `name`; 0 on failure.
static inline uint32_t GetService(uint32_t sm, const char* name) {
    Req r = {0};
    r.send_pid = 1;
    const uint64_t zero = 0;
    if (CallTipc(sm, &r, 0, &zero, 8).result != 0) return 0;
    Req get = {0};
    const uint64_t service = ServiceName(name);
    const Reply reply = CallTipc(sm, &get, 1, &service, 8);
    return reply.svc == 0 && reply.result == 0 && reply.nmoves == 1 ? reply.moves[0] : 0;
}

#endif  // BIWA_TESTS_GUEST_IPC_H
