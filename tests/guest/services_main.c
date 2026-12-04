// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The runtime's services as the SDK uses them, each through sm: as a game gets it: apm (the
// performance mode follows the docked state; configurations are kept for the system). Returns 0
// when all is as the console does it, else the number of the check that failed.

#include "ipc.h"

enum { kSuccess = 0 };
enum { kNormal = 0, kBoost = 1 };
enum { kDefaultConfiguration = 0x00020003, kDockedConfiguration = 0x92220007 };

#define CHECK(number, condition) \
    do {                         \
        if (!(condition)) {      \
            return number;       \
        }                        \
    } while (0)

static uint32_t U32(const Reply* reply) { return Get32(reply->out); }

int main(void) {
    const Req plain = {.type = kCmifRequest};
    const Pair sm = ConnectToNamedPort("sm:");
    CHECK(1, sm.result == kSuccess);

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
    CHECK(22, CloseHandle(other) == kSuccess && CloseHandle(session) == kSuccess && CloseHandle(apm) == kSuccess);
    return 0;
}
