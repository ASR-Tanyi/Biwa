// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The runtime's services as the SDK uses them, each through sm: as a game gets it, as far as its
// NPDM allows (guest_pack's: aoc:u, apm, appletOE, biwa*, ectx:aw, lm, pctl): apm (the performance
// mode follows the docked state; configurations are kept for the system), appletOE as far as the
// SDK's oe initialization goes (the application proxy and its interfaces, the first message, the
// modes as apm's), and what the SDK's initialization gets of aoc:u, ectx:aw and pctl. Returns 0
// when all is as the console does it, else the number of the check that failed.

#include "ipc.h"

enum { kSuccess = 0, kTimedOut = 0xEA01, kAmNoMessage = 0x680, kSmNotAllowed = 0x1015 };
enum { kDocked = 1, kInFocus = 1, kFocusStateChanged = 15, kProcessId = 0x81 };
enum { kNormal = 0, kBoost = 1 };
enum { kDefaultConfiguration = 0x00020003, kDockedConfiguration = 0x92220007 };

#define CHECK(number, condition) \
    do {                         \
        if (!(condition)) {      \
            return number;       \
        }                        \
    } while (0)

static uint32_t U32(const Reply* reply) { return Get32(reply->out); }
static uint64_t U64(const Reply* reply) {
    uint64_t value;
    __builtin_memcpy(&value, reply->out, 8);
    return value;
}

// An interface the application proxy gives out by `command`, as a session of its own.
static uint32_t Interface(uint32_t proxy, uint32_t command) {
    const Req plain = {.type = kCmifRequest};
    const Reply reply = CallCmif(proxy, &plain, command, 0, 0, 0);
    return reply.svc == kSuccess && reply.result == kSuccess && reply.nmoves == 1 ? reply.moves[0] : 0;
}

int main(void) {
    const Req plain = {.type = kCmifRequest};
    const Pair sm = ConnectToNamedPort("sm:");
    CHECK(1, sm.result == kSuccess);

    // sm: hands out what the NPDM lists, a '*' standing for any end; nothing else, even a name
    // that starts like a listed one.
    CHECK(2, GetService(sm.value, "biwatest") != 0);
    Req get = {0};
    const uint64_t privileged = ServiceName("pctl:s");
    Reply denied = CallTipc(sm.value, &get, 1, &privileged, 8);
    CHECK(3, denied.svc == kSuccess && denied.result == kSmNotAllowed && denied.nmoves == 0);
    const uint64_t unlisted = ServiceName("time:u");
    denied = CallTipc(sm.value, &get, 1, &unlisted, 8);
    CHECK(4, denied.result == kSmNotAllowed);

    // apm: docked, so Boost; the configuration of each mode is the console's default until set,
    // and a set one is the system's, so a second session sees it.
    const uint32_t apm = GetService(sm.value, "apm");
    CHECK(10, apm != 0);
    Reply reply = CallCmif(apm, &plain, 1, 0, 0, 4);
    CHECK(11, reply.svc == kSuccess && reply.result == kSuccess && U32(&reply) == kBoost);
    reply = CallCmif(apm, &plain, 0, 0, 0, 0);
    CHECK(12, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t session = reply.moves[0];
    const uint32_t normal = kNormal;
    const uint32_t boost = kBoost;
    reply = CallCmif(session, &plain, 1, &normal, 4, 4);
    CHECK(13, reply.result == kSuccess && U32(&reply) == kDefaultConfiguration);
    reply = CallCmif(session, &plain, 1, &boost, 4, 4);
    CHECK(14, reply.result == kSuccess && U32(&reply) == kDefaultConfiguration);
    const uint32_t set[2] = {kBoost, kDockedConfiguration};
    CHECK(15, CallCmif(session, &plain, 0, set, 8, 0).result == kSuccess);
    reply = CallCmif(apm, &plain, 0, 0, 0, 0);
    CHECK(16, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t other = reply.moves[0];
    reply = CallCmif(other, &plain, 1, &boost, 4, 4);
    CHECK(17, U32(&reply) == kDockedConfiguration);
    reply = CallCmif(other, &plain, 1, &normal, 4, 4);
    CHECK(18, U32(&reply) == kDefaultConfiguration);
    reply = CallCmif(apm, &plain, 6, 0, 0, 1);
    CHECK(19, reply.result == kSuccess && reply.out[0] == 0);
    const uint8_t enable = 1;
    CHECK(20, CallCmif(session, &plain, 2, &enable, 1, 0).result == kSuccess);
    reply = CallCmif(apm, &plain, 6, 0, 0, 1);
    CHECK(21, reply.out[0] == 1);
    CHECK(22, CloseHandle(other) == kSuccess && CloseHandle(session) == kSuccess);

    // appletOE: the proxy, for the client's process ID and its process's handle.
    const uint32_t applet = GetService(sm.value, "appletOE");
    CHECK(30, applet != 0);
    Req open = {.type = kCmifRequest, .send_pid = 1, .ncopies = 1};
    open.copies[0] = 0xFFFF8001;
    const uint64_t reserved = 0;
    reply = CallCmif(applet, &open, 0, &reserved, 8, 0);
    CHECK(31, reply.svc == kSuccess && reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t proxy = reply.moves[0];
    const uint32_t functions = Interface(proxy, 20);
    const uint32_t creator = Interface(proxy, 11);
    const uint32_t state = Interface(proxy, 0);
    const uint32_t self = Interface(proxy, 1);
    const uint32_t window = Interface(proxy, 2);
    CHECK(32, functions != 0 && creator != 0 && state != 0 && self != 0 && window != 0);
    CHECK(33, Interface(proxy, 3) != 0 && Interface(proxy, 4) != 0 && Interface(proxy, 1000) != 0);

    // The first message says the focus came; the event is clear once it is taken.
    reply = CallCmif(state, &plain, 0, 0, 0, 0);
    CHECK(34, reply.result == kSuccess && reply.ncopies == 1);
    const uint32_t messages = reply.copies[0];
    CHECK(35, Poll(messages) == kSuccess);
    reply = CallCmif(state, &plain, 1, 0, 0, 4);
    CHECK(36, reply.result == kSuccess && U32(&reply) == kFocusStateChanged);
    CHECK(37, Poll(messages) == kTimedOut && CallCmif(state, &plain, 1, 0, 0, 4).result == kAmNoMessage);
    reply = CallCmif(state, &plain, 9, 0, 0, 1);
    CHECK(38, reply.result == kSuccess && reply.out[0] == kInFocus);

    // Docked, in am's modes as in apm's.
    reply = CallCmif(state, &plain, 5, 0, 0, 1);
    CHECK(40, reply.result == kSuccess && reply.out[0] == kDocked);
    reply = CallCmif(state, &plain, 6, 0, 0, 4);
    const uint32_t am_mode = U32(&reply);
    reply = CallCmif(apm, &plain, 1, 0, 0, 4);
    CHECK(41, am_mode == kBoost && U32(&reply) == am_mode);

    // What the SDK's oe initialization sets and asks for; the events it gets are not signaled.
    CHECK(50, CallCmif(state, &plain, 900, 0, 0, 0).result == kSuccess);
    reply = CallCmif(window, &plain, 1, 0, 0, 8);
    CHECK(51, reply.result == kSuccess && U64(&reply) == kProcessId);
    CHECK(52, CallCmif(window, &plain, 10, 0, 0, 0).result == kSuccess);
    const uint8_t focus_handling[3] = {0, 0, 1};
    CHECK(53, CallCmif(self, &plain, 13, focus_handling, 3, 0).result == kSuccess);
    const uint8_t suspending = 0;
    CHECK(54, CallCmif(self, &plain, 16, &suspending, 1, 0).result == kSuccess);
    reply = CallCmif(self, &plain, 91, 0, 0, 0);
    CHECK(55, reply.result == kSuccess && reply.ncopies == 1 && Poll(reply.copies[0]) == kTimedOut);
    reply = CallCmif(functions, &plain, 130, 0, 0, 0);
    CHECK(56, reply.result == kSuccess && reply.ncopies == 1 && Poll(reply.copies[0]) == kTimedOut);
    CHECK(57, CloseHandle(proxy) == kSuccess && CloseHandle(applet) == kSuccess && CloseHandle(apm) == kSuccess);

    // What the SDK's initialization does with aoc:u (gets it), ectx:aw (makes it a domain) and
    // pctl (a service for its process ID, initialized).
    const uint32_t aoc = GetService(sm.value, "aoc:u");
    CHECK(60, aoc != 0 && CloseHandle(aoc) == kSuccess);
    const uint32_t ectx = GetService(sm.value, "ectx:aw");
    CHECK(61, ectx != 0);
    const Req control = {.type = kCmifControl};
    reply = CallCmif(ectx, &control, 0, 0, 0, 4);
    CHECK(62, reply.result == kSuccess && U32(&reply) == 1 && CloseHandle(ectx) == kSuccess);
    const uint32_t pctl = GetService(sm.value, "pctl");
    CHECK(63, pctl != 0);
    const Req with_pid = {.type = kCmifRequest, .send_pid = 1};
    reply = CallCmif(pctl, &with_pid, 1, &reserved, 8, 0);
    CHECK(64, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t parental = reply.moves[0];
    CHECK(65, CallCmif(parental, &plain, 1, 0, 0, 0).result == kSuccess);
    CHECK(66, CloseHandle(parental) == kSuccess && CloseHandle(pctl) == kSuccess);
    return 0;
}
