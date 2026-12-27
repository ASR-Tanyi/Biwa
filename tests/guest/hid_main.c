// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// hid as an application uses it: CreateAppletResource and GetSharedMemoryHandle, the memory mapped
// read-only with svcMapSharedMemory, player 1 a wired Pro Controller (style, colours, device type),
// the settings and activations an application sends, and samples biwatest pushes as the input
// would (one before the memory is mapped): each read back from the newest entry of player 1's
// full-key ring buffer with its buttons, sticks and sampling number (the entry's sequence word
// twice it: even, as written whole), the ring buffer wrapping around and keeping the 17 newest; the keyboard's and
// touch screen's ring buffers with their first sample. Then more players: player 2 connected only
// once the application supports its npad and while biwatest says it has a controller, each time
// signaling its style-set event; and player 1 the handheld console while the application supports
// that and not Pro Controllers. Returns 0 when all is as the console does it, else the number of
// the check that failed.

#include "ipc.h"

enum { kSuccess = 0, kRead = 1, kHidSize = 0x40000 };
enum { kLifoEntries = 17, kNpadEntry = 0x30, kKeyboardEntry = 0x38, kTouchEntry = 0x298 };
enum { kButtonA = 1, kButtonB = 2, kButtonX = 4, kConnectedWired = 3, kHandheldAttributes = 0x3F };

#define CHECK(number, condition) \
    do {                         \
        if (!(condition)) {      \
            return number;       \
        }                        \
    } while (0)

static const uint64_t kAt = 0x1100000000ULL;  // where the memory is mapped
static const uint64_t kPlayer1 = 0x1100000000ULL + 0x9A00;
static const uint64_t kFullKey = 0x1100000000ULL + 0x9A00 + 0x28;  // player 1's full-key ring buffer
static const uint64_t kPlayer2 = 0x1100000000ULL + 0x9A00 + 0x5000;
static const uint64_t kHandheld = 0x1100000000ULL + 0x9A00 + (8 * 0x5000);
static const uint64_t kKeyboard = 0x1100000000ULL + 0x3800;
static const uint64_t kTouch = 0x1100000000ULL + 0x400;

static uint32_t MapShared(uint32_t handle, uint64_t address, uint64_t size, uint32_t permission) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = address;
    register uint64_t x2 __asm__("x2") = size;
    register uint64_t x3 __asm__("x3") = permission;
    __asm__ volatile("svc #0x13" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return (uint32_t)x0;
}

static uint32_t ClearEvent(uint32_t handle) {
    register uint64_t x0 __asm__("x0") = handle;
    __asm__ volatile("svc #0x12" : "+r"(x0) : : "memory");
    return (uint32_t)x0;
}

static uint64_t Load64(uint64_t address) { return *(const volatile uint64_t*)address; }
static uint32_t Load32(uint64_t address) { return *(const volatile uint32_t*)address; }
static int32_t LoadS32(uint64_t address) { return *(const volatile int32_t*)address; }

// The entry `index` of player 1's full-key ring buffer.
static uint64_t Npad(uint64_t index) { return kFullKey + 0x20 + (index * kNpadEntry); }

// The newest entry of the ring buffer at `lifo` (an npad's).
static uint64_t Newest(uint64_t lifo) { return lifo + 0x20 + (Load64(lifo + 0x10) * kNpadEntry); }

// Pushes a sample of player `player` (0 to 7) through biwatest, or says it has no controller.
static uint32_t PushPlayer(uint32_t test, uint32_t player, uint32_t present, uint64_t buttons) {
    const Req plain = {.type = kCmifRequest};
    const struct {
        uint32_t player;
        uint32_t present;
        uint64_t buttons;
        int32_t sticks[4];
    } in = {player, present, buttons, {0, 0, 0, 0}};
    return CallCmif(test, &plain, 18, &in, sizeof in, 0).result;
}

// How strongly player `player`'s controller vibrates, through biwatest: the low band's bits, then the high's.
static uint64_t Vibration(uint32_t test, uint32_t player) {
    const Req plain = {.type = kCmifRequest};
    const Reply reply = CallCmif(test, &plain, 19, &player, sizeof player, 8);
    return reply.result == kSuccess ? ((uint64_t)Get32(reply.out + 4) << 32) | Get32(reply.out) : ~0ULL;
}

// Pushes a sample of player 1 through biwatest.
static uint32_t Push(uint32_t test, uint64_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry) {
    const Req plain = {.type = kCmifRequest};
    const struct {
        uint64_t buttons;
        int32_t sticks[4];
    } in = {buttons, {lx, ly, rx, ry}};
    return CallCmif(test, &plain, 16, &in, sizeof in, 0).result;
}

int main(void) {
    const Req plain = {.type = kCmifRequest};
    const Req with_pid = {.type = kCmifRequest, .send_pid = 1};
    const Pair sm = ConnectToNamedPort("sm:");
    const uint32_t hid = GetService(sm.value, "hid");
    const uint32_t test = GetService(sm.value, "biwatest");
    CHECK(1, hid != 0 && test != 0);
    CHECK(2, Push(test, kButtonX, 0, 0, 0, 0) == kSuccess);  // before the memory is mapped

    // The memory, mapped read-only.
    const uint64_t aruid = 0x81;
    Reply reply = CallCmif(hid, &with_pid, 0, &aruid, 8, 0);
    CHECK(10, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t resource = reply.moves[0];
    reply = CallCmif(resource, &plain, 0, 0, 0, 0);
    CHECK(11, reply.result == kSuccess && reply.ncopies == 1);
    const uint32_t memory = reply.copies[0];
    CHECK(12, MapShared(memory, kAt, kHidSize, kRead) == kSuccess);

    // Player 1: a wired Pro Controller with its colours; its first sample at rest, then the one
    // pushed before the mapping.
    CHECK(20, Load32(kPlayer1) == 1 && Load32(kPlayer1 + 8) == 0 && Load32(kPlayer1 + 12) == 0x2D2D2D);
    CHECK(21, Load32(kPlayer1 + 0x4188) == 1);  // device type: full key
    // NpadCondition: player 1 last active, held vertically, both set.
    CHECK(26, Load32(kAt + 0x3E200) == 0 && (Load32(kAt + 0x3E204) & 0xFF) == 1 && Load32(kAt + 0x3E208) == 0 &&
                  (Load32(kAt + 0x3E20C) & 0xFF) == 1);
    CHECK(22, Load64(kFullKey + 8) == kLifoEntries && Load64(kFullKey + 0x18) == 2 && Load64(kFullKey + 0x10) == 2);
    CHECK(23, Load64(Npad(1)) == 2 && Load64(Npad(1) + 8) == 1 && Load64(Npad(1) + 16) == 0);
    CHECK(24, Load64(Npad(2)) == 4 && Load64(Npad(2) + 8) == 2 && Load64(Npad(2) + 16) == kButtonX);
    CHECK(25, Load32(Npad(2) + 40) == kConnectedWired);

    // What an application sends: activations, the styles and IDs it supports.
    CHECK(30, CallCmif(hid, &with_pid, 11, &aruid, 8, 0).result == kSuccess);
    CHECK(31, CallCmif(hid, &with_pid, 31, &aruid, 8, 0).result == kSuccess);
    struct {
        uint32_t styles;
        uint32_t pad;
        uint64_t aruid;
    } styles = {3, 0, aruid};
    CHECK(32, CallCmif(hid, &with_pid, 100, &styles, sizeof styles, 0).result == kSuccess);
    // The SDK sends the IDs as pointer data only when the server's pointer buffer holds them.
    const Req control = {.type = kCmifControl};
    reply = CallCmif(hid, &control, 3, 0, 0, 4);
    CHECK(36, reply.result == kSuccess && (Get32(reply.out) & 0xFFFF) >= 0x100);
    static const uint32_t ids[2] = {0, 0x20};
    Req with_ids = {.type = kCmifRequest, .send_pid = 1, .nx = 1};
    with_ids.x[0] = (Buf){(uint64_t)ids, sizeof ids};
    CHECK(33, CallCmif(hid, &with_ids, 102, &aruid, 8, 0).result == kSuccess);
    CHECK(34, CallCmif(hid, &with_pid, 103, &aruid, 8, 0).result == kSuccess);
    const uint64_t revision_aruid[2] = {5, aruid};  // s32 revision, padding, u64 ARUID
    CHECK(35, CallCmif(hid, &with_pid, 109, revision_aruid, sizeof revision_aruid, 0).result == kSuccess);
    const uint64_t id_aruid[3] = {0, aruid, 0};  // u32 No1, padding, u64 ARUID, u64
    reply = CallCmif(hid, &with_pid, 106, id_aruid, sizeof id_aruid, 0);
    CHECK(37, reply.result == kSuccess && reply.ncopies == 1 && Poll(reply.copies[0]) == kSuccess &&
                  CloseHandle(reply.copies[0]) == kSuccess);
    // Dual assignment, the default, for player 1 and the handheld npad.
    const uint64_t player1_dual[2] = {0, aruid}, handheld_dual[2] = {0x20, aruid};
    CHECK(39, CallCmif(hid, &with_pid, 124, player1_dual, 16, 0).result == kSuccess &&
                  CallCmif(hid, &with_pid, 124, handheld_dual, 16, 0).result == kSuccess && Load32(kPlayer1 + 4) == 0);
    // The hold type the application sets is the one NpadCondition shows.
    const uint64_t horizontal[2] = {aruid, 1};
    CHECK(38, CallCmif(hid, &with_pid, 120, horizontal, sizeof horizontal, 0).result == kSuccess &&
                  Load32(kAt + 0x3E208) == 1 && (Load32(kAt + 0x3E20C) & 0xFF) == 1);

    // A sample with buttons and both sticks, read back from the newest entry, with the buttons hid
    // adds for the right stick held right and down (StickRRight, StickRDown); the left one is
    // too near the middle for any.
    CHECK(40, Push(test, kButtonA | kButtonB, 1000, -2000, 0x7FFF, -0x7FFF) == kSuccess);
    const uint64_t tail = Load64(kFullKey + 0x10);
    CHECK(41, tail == 3 && Load64(kFullKey + 0x18) == 3);
    const uint64_t newest = Npad(tail);
    const uint64_t stick_r_right_down = (1ULL << 22) | (1ULL << 23);
    CHECK(42, Load64(newest) == 6 && Load64(newest + 8) == 3 &&
                  Load64(newest + 16) == (kButtonA | kButtonB | stick_r_right_down));
    CHECK(43, LoadS32(newest + 24) == 1000 && LoadS32(newest + 28) == -2000);
    CHECK(44, LoadS32(newest + 32) == 0x7FFF && LoadS32(newest + 36) == -0x7FFF);
    CHECK(45, Load32(newest + 40) == kConnectedWired);

    // Twenty more: the ring buffer wraps and holds the 17 newest, numbered in turn.
    for (uint64_t i = 0; i < 20; ++i) {
        CHECK(50, Push(test, i, 0, 0, 0, 0) == kSuccess);
    }
    const uint64_t last = Load64(kFullKey + 0x10);
    CHECK(51, last == (3 + 20) % kLifoEntries && Load64(kFullKey + 0x18) == kLifoEntries);
    CHECK(52, Load64(Npad(last)) == 46 && Load64(Npad(last) + 16) == 19);
    for (uint64_t back = 0; back < kLifoEntries; ++back) {
        const uint64_t entry = Npad((last + kLifoEntries - back) % kLifoEntries);
        CHECK(53, Load64(entry) == 2 * (23 - back) && Load64(entry + 8) == 23 - back);
    }

    // The keyboard's and touch screen's ring buffers: one sample each.
    CHECK(60, Load64(kKeyboard + 8) == kLifoEntries && Load64(kKeyboard + 0x18) == 1);
    CHECK(61, Load64(kKeyboard + 0x20 + (Load64(kKeyboard + 0x10) * kKeyboardEntry)) == 2);
    CHECK(62, Load64(kTouch + 8) == kLifoEntries && Load64(kTouch + 0x18) == 1);
    CHECK(63, Load64(kTouch + 0x20 + (Load64(kTouch + 0x10) * kTouchEntry)) == 2);

    // Vibrations: each side's value (amplitude and frequency of the low band, then of the high), one at a
    // time and several; the player feels the stronger side of each band, 1 at most.
    enum { k160Hz = 0x43200000, k320Hz = 0x43A00000, kNaN = 0x7FC00000 };
    enum { kEighth = 0x3E000000, kQuarter = 0x3E800000, kHalf = 0x3F000000, kOne = 0x3F800000, kSeven = 0x40E00000 };
    const struct {
        uint32_t handle;
        uint32_t value[4];
        uint32_t padding;
        uint64_t aruid;
    } left = {0x00003, {kHalf, k160Hz, kQuarter, k320Hz}, 0, aruid};
    CHECK(85, CallCmif(hid, &with_pid, 201, &left, sizeof left, 0).result == kSuccess);
    CHECK(86, Vibration(test, 0) == (((uint64_t)kQuarter << 32) | kHalf));
    static const uint32_t sides[2] = {0x00003, 0x10003};
    static const uint32_t values[2][4] = {{kEighth, k160Hz, kSeven, k320Hz}, {kHalf, k160Hz, kNaN, k320Hz}};
    Req with_values = {.type = kCmifRequest, .nx = 2};
    with_values.x[0] = (Buf){(uint64_t)sides, sizeof sides};
    with_values.x[1] = (Buf){(uint64_t)values, sizeof values};
    CHECK(87, CallCmif(hid, &with_values, 206, &aruid, 8, 0).result == kSuccess);
    CHECK(88, Vibration(test, 0) == (((uint64_t)kOne << 32) | kHalf) && Vibration(test, 1) == 0);

    // Player 2: its style-set event, cleared; a controller for it changes nothing while the
    // application supports only No1 and Handheld.
    const uint64_t no2_aruid[3] = {1, aruid, 0};
    reply = CallCmif(hid, &with_pid, 106, no2_aruid, sizeof no2_aruid, 0);
    CHECK(70, reply.result == kSuccess && reply.ncopies == 1 && Poll(reply.copies[0]) == kSuccess);
    const uint32_t no2_event = reply.copies[0];
    CHECK(71, ClearEvent(no2_event) == kSuccess && Poll(no2_event) != kSuccess);
    CHECK(72, PushPlayer(test, 1, 1, kButtonB) == kSuccess && Load32(kPlayer2) == 0 && Poll(no2_event) != kSuccess);
    // Supported: connected, a wired Pro Controller, with a sample at rest; the event signaled.
    static const uint32_t three_ids[3] = {0, 1, 0x20};
    with_ids.x[0] = (Buf){(uint64_t)three_ids, sizeof three_ids};
    CHECK(73, CallCmif(hid, &with_ids, 102, &aruid, 8, 0).result == kSuccess && Poll(no2_event) == kSuccess);
    CHECK(74, Load32(kPlayer2) == 1 && Load32(kPlayer2 + 8) == 0 && Load32(kPlayer2 + 0x4188) == 1);
    const uint64_t player2_lifo = kPlayer2 + 0x28;
    CHECK(75, Load64(player2_lifo + 0x18) == 1 && Load32(Newest(player2_lifo) + 40) == kConnectedWired);
    CHECK(76, PushPlayer(test, 1, 1, kButtonB) == kSuccess && Load64(Newest(player2_lifo) + 16) == kButtonB &&
                  Load64(player2_lifo + 0x18) == 2);
    // Its controller gone: disconnected, the event signaled again, its last sample unconnected.
    CHECK(77, ClearEvent(no2_event) == kSuccess && PushPlayer(test, 1, 0, 0) == kSuccess);
    CHECK(78, Poll(no2_event) == kSuccess && Load32(kPlayer2) == 0 && Load32(kPlayer2 + 0x4188) == 0 &&
                  Load32(Newest(player2_lifo) + 40) == 0);
    // The game puts player 1 on No2 and back (SwapNpadAssignment), and disconnects No2's controller,
    // which stays the host's.
    const struct {
        uint32_t ids[2];
        uint64_t aruid;
    } swap = {{1, 0}, aruid};
    CHECK(65,
          ClearEvent(no2_event) == kSuccess && CallCmif(hid, &with_pid, 130, &swap, sizeof swap, 0).result == kSuccess);
    CHECK(66, Load32(kPlayer1) == 0 && Load32(kPlayer2) == 1 && Poll(no2_event) == kSuccess);
    CHECK(67, Push(test, kButtonX, 0, 0, 0, 0) == kSuccess && Load64(Newest(player2_lifo) + 16) == kButtonX);
    const uint64_t no2[2] = {1, aruid};
    CHECK(68, CallCmif(hid, &with_pid, 107, no2, sizeof no2, 0).result == kSuccess && Load32(kPlayer2) == 1);
    CHECK(69, CallCmif(hid, &with_pid, 130, &swap, sizeof swap, 0).result == kSuccess && Load32(kPlayer1) == 1 &&
                  Load32(kPlayer2) == 0);
    CHECK(79, CloseHandle(no2_event) == kSuccess);

    // Handheld only: player 1 is the handheld console (both Joy-Cons attached), and No1 is free.
    styles.styles = 2;
    CHECK(80, CallCmif(hid, &with_pid, 100, &styles, sizeof styles, 0).result == kSuccess);
    CHECK(81, Load32(kPlayer1) == 0 && Load32(kHandheld) == 2 && Load32(kHandheld + 0x4188) == 0xC &&
                  Load32(kHandheld + 0x14) == 0 && Load32(kAt + 0x3E200) == 0x20);
    const uint64_t handheld_lifo = kHandheld + 0x28 + 0x350;
    CHECK(82, Push(test, kButtonA, 0, 0, 0, 0) == kSuccess && Load64(Newest(handheld_lifo) + 16) == kButtonA &&
                  Load32(Newest(handheld_lifo) + 40) == kHandheldAttributes);
    // Pro Controllers again: player 1 back on No1.
    styles.styles = 3;
    CHECK(83, CallCmif(hid, &with_pid, 100, &styles, sizeof styles, 0).result == kSuccess);
    reply = CallCmif(hid, &with_pid, 101, &aruid, 8, 4);
    CHECK(90, reply.result == kSuccess && Get32(reply.out) == 3);
    CHECK(84, Load32(kPlayer1) == 1 && Load32(kHandheld) == 0 && Load32(kAt + 0x3E200) == 0);

    CHECK(64, CloseHandle(memory) == kSuccess && CloseHandle(resource) == kSuccess && CloseHandle(hid) == kSuccess);
    return 0;
}
