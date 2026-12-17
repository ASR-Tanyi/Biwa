// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// vi as an application sets up its window, through vi:u and vi:m (one display service behind
// both): the relay, system and manager services; the "Default" display (opened by name and as the
// default) and its resolution, docked; the application's layer from appletOE (ISelfController's
// CreateManagedDisplayLayer), opened into a native window, a parcel whose flat binder object names
// the layer's binder in "dispdrv"; the binder's reference count and native handle (a signaled
// event) in the relay service; the vsync event, signaled at each of the display's 60 vsyncs a
// second whether or not anything is presented; a stray
// layer on the other service's display, and both layers closed, destroyed and opened again.
// Returns 0 when all is as the console does it, else the number of the check that failed.

#include "vi.h"

enum { kSuccess = 0, kTimedOut = 0xEA01 };

static uint32_t WaitFor(uint32_t handle, uint64_t timeout_ns) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = (uint64_t)&handle;
    register uint64_t x2 __asm__("x2") = 1;
    register uint64_t x3 __asm__("x3") = timeout_ns;
    __asm__ volatile("svc #0x18" : "=r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "m"(handle) : "memory");
    return (uint32_t)x0;
}

static uint32_t ClearEvent(uint32_t handle) {
    register uint64_t x0 __asm__("x0") = handle;
    __asm__ volatile("svc #0x12" : "+r"(x0) : : "memory");
    return (uint32_t)x0;
}

static uint64_t Ticks(void) {  // the system counter, 19.2 MHz
    uint64_t ticks;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(ticks));
    return ticks;
}

#define CHECK(number, condition) \
    do {                         \
        if (!(condition)) {      \
            return number;       \
        }                        \
    } while (0)

static uint8_t window[0x100] __attribute__((aligned(16)));

int main(void) {
    const Req plain = {.type = kCmifRequest};
    const Pair sm = ConnectToNamedPort("sm:");
    CHECK(1, sm.result == kSuccess);
    const uint32_t service = ViDisplayService(sm.value, "vi:u", 0);
    const uint32_t manager = ViDisplayService(sm.value, "vi:m", 2);
    CHECK(2, service != 0 && manager != 0);
    // GetDisplayServiceWithProxyNameExchange, as newer SDKs ask: a display service too.
    const uint32_t exchanged = ViDisplayService(sm.value, "vi:u", 1);
    CHECK(4, exchanged != 0 && CloseHandle(exchanged) == 0);
    const uint32_t relay = ViObject(service, 100, 0, 0);
    CHECK(3, relay != 0 && ViObject(service, 101, 0, 0) != 0 && ViObject(service, 102, 0, 0) != 0);

    // The display, by name and as the default, docked.
    const uint64_t display = ViOpenDisplay(service, "Default");
    CHECK(10, display != 0);
    Reply reply = CallCmif(service, &plain, 1011, 0, 0, 8);
    CHECK(11, reply.result == kSuccess && ViU64(&reply, 0) == display);
    reply = CallCmif(service, &plain, 1102, &display, 8, 16);
    CHECK(12, reply.result == kSuccess && ViU64(&reply, 0) == 1920 && ViU64(&reply, 8) == 1080);

    // The application's layer and its native window.
    const uint64_t layer = ViApplicationLayer(sm.value);
    CHECK(20, layer != 0);
    CHECK(21, ViOpenLayer(service, layer, window) == kViNativeWindowSize);
    CHECK(22,
          Get32(window) == 0x28 && Get32(window + 4) == 0x10 && Get32(window + 8) == 4 && Get32(window + 12) == 0x38);
    CHECK(23, Get32(window + 0x10) == 2 && ViWindowBinder(window) == layer);
    CHECK(24, __builtin_memcmp(window + 0x28, "dispdrv", 8) == 0 && Get32(window + 0x38) == 0);
    const struct {
        uint64_t mode;
        uint64_t layer;
    } scaling = {2, layer};
    CHECK(25, CallCmif(service, &plain, 2101, &scaling, sizeof scaling, 0).result == kSuccess);
    // A separable layer (what newer SDKs create): the application's layer, which opens, and its
    // recording layer, each new.
    uint64_t separable[2] = {0, 0};
    CHECK(26, ViSelfControllerLayers(sm.value, 44, separable) && separable[0] > layer && separable[1] > layer &&
                  separable[0] != separable[1]);
    static uint8_t separable_window[0x100];
    CHECK(27, ViOpenLayer(service, separable[0], separable_window) == kViNativeWindowSize &&
                  ViWindowBinder(separable_window) == separable[0]);

    // The binder in the relay service.
    const int32_t adjust[3] = {(int32_t)layer, 1, 0};
    CHECK(30, CallCmif(relay, &plain, 1, adjust, sizeof adjust, 0).result == kSuccess);
    const uint32_t handle_of[2] = {(uint32_t)layer, 0xF};
    reply = CallCmif(relay, &plain, 2, handle_of, sizeof handle_of, 0);
    CHECK(31, reply.result == kSuccess && reply.ncopies == 1 && Poll(reply.copies[0]) == kSuccess);
    CHECK(32, CloseHandle(reply.copies[0]) == kSuccess);

    // The vsync event, with nothing presented: signaled at each vsync, waited for and cleared six
    // times in at least five vsyncs' time (the first may be signaled already).
    const uint32_t vsync = ViVsyncEvent(service, display);
    CHECK(40, vsync != 0);
    const uint64_t start = Ticks();
    for (int i = 0; i < 6; ++i) {
        CHECK(41, WaitFor(vsync, 1000000000ULL) == kSuccess && ClearEvent(vsync) == kSuccess);
    }
    CHECK(42, Ticks() - start >= 5 * 19200000ULL / 60);

    // A stray layer on the manager's display service, its own binder; both layers closed and
    // destroyed, the application's opened again.
    const struct {
        uint32_t flags;
        uint32_t padding;
        uint64_t display;
    } stray_in = {0, 0, display};
    Req stray = {.type = kCmifRequest, .nb = 1};
    stray.b[0] = (Buf){(uint64_t)window, sizeof window};
    reply = CallCmif(manager, &stray, 2030, &stray_in, sizeof stray_in, 16);
    const uint64_t stray_layer = ViU64(&reply, 0);
    CHECK(50, reply.result == kSuccess && stray_layer != 0 && stray_layer != layer);
    CHECK(51, ViU64(&reply, 8) == kViNativeWindowSize && ViWindowBinder(window) == stray_layer);
    CHECK(52, CallCmif(manager, &plain, 2031, &stray_layer, 8, 0).result == kSuccess);
    CHECK(53, CallCmif(service, &plain, 2021, &layer, 8, 0).result == kSuccess);
    CHECK(54, ViOpenLayer(service, layer, window) == kViNativeWindowSize && ViWindowBinder(window) == layer);
    CHECK(55, CallCmif(service, &plain, 2021, &layer, 8, 0).result == kSuccess);
    CHECK(56, CallCmif(service, &plain, 1020, &display, 8, 0).result == kSuccess);

    CHECK(60, CloseHandle(vsync) == kSuccess && CloseHandle(relay) == kSuccess);
    CHECK(61, CloseHandle(manager) == kSuccess && CloseHandle(service) == kSuccess);
    return 0;
}
