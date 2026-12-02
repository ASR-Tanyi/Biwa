// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The C++ ABI's exception support for the test programs, written for them: allocation, throw,
// catch and the personality routine that reads Clang's LSDAs (catch by type or catch-all, and
// cleanups). It works with unwind.c.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "unwind.h"

// What precedes a thrown object.
struct Exception {
    const void* type;  // its type_info
    void (*destructor)(void*);
    struct _Unwind_Exception unwind;
};

enum { kSlots = 4, kSlotSize = 256, kHeader = (sizeof(struct Exception) + 15) & ~(size_t)15 };

static _Alignas(16) unsigned char g_pool[kSlots][kSlotSize];
static bool g_used[kSlots];
static struct Exception* g_caught;  // the exception of the innermost catch

static struct Exception* FromUnwind(struct _Unwind_Exception* unwind) {
    return (struct Exception*)((char*)unwind - offsetof(struct Exception, unwind));
}

// The type_info of int, which `throw 42` and `catch (int)` name; only its address matters here.
const struct {
    const void* vtable;
    const char* name;
} _ZTIi = {0, "i"};

// std::terminate
__attribute__((noreturn)) void _ZSt9terminatev(void) { __builtin_trap(); }

void* __cxa_allocate_exception(size_t size) {
    if (size > kSlotSize - kHeader) {
        __builtin_trap();
    }
    for (int i = 0; i < kSlots; ++i) {
        if (!g_used[i]) {
            g_used[i] = true;
            return g_pool[i] + kHeader;
        }
    }
    __builtin_trap();
}

void __cxa_free_exception(void* object) {
    for (int i = 0; i < kSlots; ++i) {
        if (g_pool[i] + kHeader == object) {
            g_used[i] = false;
        }
    }
}

__attribute__((noreturn)) void __cxa_throw(void* object, const void* type, void (*destructor)(void*)) {
    struct Exception* exception = (struct Exception*)((char*)object - kHeader);
    exception->type = type;
    exception->destructor = destructor;
    exception->unwind.exception_class = 0x434C4E47432B2B00ull;  // "CLNGC++\0"
    _Unwind_RaiseException(&exception->unwind);
    _ZSt9terminatev();  // no handler
}

void* __cxa_begin_catch(void* unwind) {
    g_caught = FromUnwind(unwind);
    return (char*)g_caught + kHeader;
}

void __cxa_end_catch(void) {
    if (g_caught != NULL) {
        void* object = (char*)g_caught + kHeader;
        if (g_caught->destructor != NULL) {
            g_caught->destructor(object);
        }
        __cxa_free_exception(object);
        g_caught = NULL;
    }
}

static uint64_t Uleb(const uint8_t** p) {
    uint64_t value = 0;
    unsigned shift = 0;
    uint8_t byte = 0;
    do {
        byte = *(*p)++;
        value |= (uint64_t)(byte & 0x7F) << shift;
        shift += 7;
    } while ((byte & 0x80) != 0);
    return value;
}

static int64_t Sleb(const uint8_t** p) {
    uint64_t value = 0;
    unsigned shift = 0;
    uint8_t byte = 0;
    do {
        byte = *(*p)++;
        value |= (uint64_t)(byte & 0x7F) << shift;
        shift += 7;
    } while ((byte & 0x80) != 0);
    if (shift < 64 && (byte & 0x40) != 0) {
        value |= ~(uint64_t)0 << shift;
    }
    return (int64_t)value;
}

static unsigned EncodingSize(uint8_t encoding) {
    switch (encoding & 0x0F) {
        case 0x02:
        case 0x0A:
            return 2;
        case 0x03:
        case 0x0B:
            return 4;
        default:
            return 8;
    }
}

// The LSDA's call site for the frame's pc: whether it has a landing pad, and what its actions say
// about this exception: a catch clause of its type (or catch-all) and its selector, or a cleanup.
_Unwind_Reason_Code __gxx_personality_v0(int version, int actions, uint64_t exception_class,
                                         struct _Unwind_Exception* unwind, struct _Unwind_Context* context) {
    (void)version;
    (void)exception_class;
    const uint8_t* p = (const uint8_t*)(uintptr_t)_Unwind_GetLanguageSpecificData(context);
    if (p == NULL) {
        return _URC_CONTINUE_UNWIND;
    }
    const uint64_t function = _Unwind_GetRegionStart(context);
    const uint64_t ip = _Unwind_GetIP(context) - 1;
    const uint8_t base_encoding = *p++;
    const uint64_t base = base_encoding == 0xFF ? function : UnwindReadPointer(&p, base_encoding, 0);
    const uint8_t type_encoding = *p++;
    const uint8_t* types = NULL;
    if (type_encoding != 0xFF) {
        const uint64_t offset = Uleb(&p);
        types = p + offset;
    }
    const uint8_t site_encoding = *p++;
    const uint64_t length = Uleb(&p);
    const uint8_t* sites_end = p + length;
    const void* thrown = FromUnwind(unwind)->type;
    while (p < sites_end) {
        const uint64_t start = UnwindReadPointer(&p, site_encoding, 0);
        const uint64_t size = UnwindReadPointer(&p, site_encoding, 0);
        const uint64_t pad = UnwindReadPointer(&p, site_encoding, 0);
        const uint64_t action = Uleb(&p);
        if (ip < function + start || ip >= function + start + size) {
            continue;
        }
        if (pad == 0) {
            return _URC_CONTINUE_UNWIND;
        }
        bool caught = false;
        bool cleanup = action == 0;
        int64_t selector = 0;
        if (action != 0) {
            const uint8_t* a = sites_end + action - 1;
            for (;;) {
                const int64_t filter = Sleb(&a);
                const uint8_t* next_at = a;
                const int64_t next = Sleb(&a);
                if (filter > 0) {
                    const uint8_t* entry = types - (uint64_t)filter * EncodingSize(type_encoding);
                    const uint64_t type = UnwindReadPointer(&entry, type_encoding, 0);
                    if (type == 0 || type == (uint64_t)(uintptr_t)thrown) {
                        caught = true;
                        selector = filter;
                        break;
                    }
                } else if (filter == 0) {
                    cleanup = true;
                }
                if (next == 0) {
                    break;
                }
                a = next_at + next;
            }
        }
        if ((actions & _UA_SEARCH_PHASE) != 0) {
            return caught ? _URC_HANDLER_FOUND : _URC_CONTINUE_UNWIND;
        }
        if (!caught && !cleanup) {
            return _URC_CONTINUE_UNWIND;
        }
        _Unwind_SetGR(context, 0, (uint64_t)(uintptr_t)unwind);
        _Unwind_SetGR(context, 1, caught ? (uint64_t)selector : 0);
        _Unwind_SetIP(context, base + pad);
        return _URC_INSTALL_CONTEXT;
    }
    return _URC_CONTINUE_UNWIND;
}
