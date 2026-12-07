// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// vi as an application sets up its window (nn::vi's requests, written out): the display service
// from a root service, the "Default" display, the application's layer from appletOE's
// ISelfController, the layer's native window (a parcel naming its binder), the vsync event.

#ifndef BIWA_TESTS_GUEST_VI_H
#define BIWA_TESTS_GUEST_VI_H

#include "ipc.h"

enum { kViNativeWindowSize = 0x3C, kViProcessId = 0x81 };

typedef struct ViName {
    char name[0x40];
} ViName;

static inline ViName ViDisplayName(const char* text) {
    ViName name = {{0}};
    for (int i = 0; i < 0x3F && text[i] != '\0'; ++i) name.name[i] = text[i];
    return name;
}

static inline uint64_t ViU64(const Reply* reply, uint32_t at) {
    uint64_t value;
    __builtin_memcpy(&value, reply->out + at, 8);
    return value;
}

// A session to the object command `command` of `session` gives (with `in` as its parameters); 0 on
// failure.
static inline uint32_t ViObject(uint32_t session, uint32_t command, const void* in, uint32_t size) {
    const Req plain = {.type = kCmifRequest};
    const Reply reply = CallCmif(session, &plain, command, in, size, 0);
    return reply.svc == 0 && reply.result == 0 && reply.nmoves == 1 ? reply.moves[0] : 0;
}

// The display service of root service `root` ("vi:u": GetDisplayService is command 0, "vi:m": 2).
static inline uint32_t ViDisplayService(uint32_t sm, const char* root, uint32_t command) {
    const uint32_t service = GetService(sm, root);
    if (service == 0) return 0;
    const uint32_t policy = 0;
    const uint32_t display = ViObject(service, command, &policy, 4);
    CloseHandle(service);
    return display;
}

// OpenDisplay(name): the display's ID, 0 on failure.
static inline uint64_t ViOpenDisplay(uint32_t service, const char* text) {
    const Req plain = {.type = kCmifRequest};
    const ViName name = ViDisplayName(text);
    const Reply reply = CallCmif(service, &plain, 1010, &name, sizeof name, 8);
    return reply.svc == 0 && reply.result == 0 ? ViU64(&reply, 0) : 0;
}

// Layers from appletOE's ISelfController: `command` 40 (CreateManagedDisplayLayer: the application's
// layer) or 44 (CreateManagedDisplaySeparableLayer: that and its recording layer) into `layers`;
// whether it worked. Closes the sessions it opens.
static inline int ViSelfControllerLayers(uint32_t sm, uint32_t command, uint64_t layers[2]) {
    const uint32_t applet = GetService(sm, "appletOE");
    if (applet == 0) return 0;
    Req open = {.type = kCmifRequest, .send_pid = 1, .ncopies = 1};
    open.copies[0] = 0xFFFF8001;  // the process
    const uint64_t reserved = 0;
    Reply reply = CallCmif(applet, &open, 0, &reserved, 8, 0);
    int worked = 0;
    if (reply.svc == 0 && reply.result == 0 && reply.nmoves == 1) {
        const uint32_t proxy = reply.moves[0];
        const uint32_t self = ViObject(proxy, 1, 0, 0);  // GetSelfController
        if (self != 0) {
            const Req plain = {.type = kCmifRequest};
            reply = CallCmif(self, &plain, command, 0, 0, command == 44 ? 16 : 8);
            worked = reply.svc == 0 && reply.result == 0;
            layers[0] = worked ? ViU64(&reply, 0) : 0;
            layers[1] = worked && command == 44 ? ViU64(&reply, 8) : 0;
            CloseHandle(self);
        }
        CloseHandle(proxy);
    }
    CloseHandle(applet);
    return worked;
}

// The application's layer (CreateManagedDisplayLayer); 0 on failure.
static inline uint64_t ViApplicationLayer(uint32_t sm) {
    uint64_t layers[2] = {0, 0};
    return ViSelfControllerLayers(sm, 40, layers) ? layers[0] : 0;
}

// OpenLayer("Default", layer, the process's ID): the native window into `window` (0x100 bytes),
// and its size; 0 on failure.
static inline uint64_t ViOpenLayer(uint32_t service, uint64_t layer, uint8_t* window) {
    Req r = {.type = kCmifRequest, .send_pid = 1, .nb = 1};
    r.b[0] = (Buf){(uint64_t)window, 0x100};
    struct {
        ViName name;
        uint64_t layer;
        uint64_t aruid;
    } in = {ViDisplayName("Default"), layer, kViProcessId};
    const Reply reply = CallCmif(service, &r, 2020, &in, sizeof in, 8);
    return reply.svc == 0 && reply.result == 0 ? ViU64(&reply, 0) : 0;
}

// The binder a native window names (its flat binder object's ID).
static inline uint64_t ViWindowBinder(const uint8_t* window) {
    uint64_t binder;
    __builtin_memcpy(&binder, window + Get32(window + 4) + 8, 8);
    return binder;
}

// GetDisplayVsyncEvent(display): the event's handle, 0 on failure.
static inline uint32_t ViVsyncEvent(uint32_t service, uint64_t display) {
    const Req plain = {.type = kCmifRequest};
    const Reply reply = CallCmif(service, &plain, 5202, &display, 8, 0);
    return reply.svc == 0 && reply.result == 0 && reply.ncopies == 1 ? reply.copies[0] : 0;
}

#endif  // BIWA_TESTS_GUEST_VI_H
