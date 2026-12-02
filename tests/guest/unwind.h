// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The Itanium C++ ABI's unwinder interface, as much of it as the test programs use (unwind.c).

#ifndef BIWA_TESTS_GUEST_UNWIND_H
#define BIWA_TESTS_GUEST_UNWIND_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    _URC_NO_REASON = 0,
    _URC_FATAL_PHASE2_ERROR = 2,
    _URC_FATAL_PHASE1_ERROR = 3,
    _URC_END_OF_STACK = 5,
    _URC_HANDLER_FOUND = 6,
    _URC_INSTALL_CONTEXT = 7,
    _URC_CONTINUE_UNWIND = 8,
} _Unwind_Reason_Code;

enum {
    _UA_SEARCH_PHASE = 1,
    _UA_CLEANUP_PHASE = 2,
    _UA_HANDLER_FRAME = 4,
};

struct _Unwind_Exception {
    uint64_t exception_class;
    void (*exception_cleanup)(_Unwind_Reason_Code, struct _Unwind_Exception*);
    uint64_t private_1;
    uint64_t private_2;  // the handler frame's CFA, from phase 1
} __attribute__((aligned(16)));

// A frame's registers (unwind_install.S knows the layout): x0-x30, sp, pc, d8-d15, and what its
// FDE says.
struct _Unwind_Context {
    uint64_t x[32];  // x0-x30, then sp
    uint64_t pc;
    uint64_t d[8];  // d8-d15
    uint64_t lsda;
    uint64_t function;
};

typedef _Unwind_Reason_Code Personality(int version, int actions, uint64_t exception_class,
                                        struct _Unwind_Exception* exception, struct _Unwind_Context* context);

_Unwind_Reason_Code _Unwind_RaiseException(struct _Unwind_Exception* exception);
__attribute__((noreturn)) void _Unwind_Resume(struct _Unwind_Exception* exception);
uint64_t _Unwind_GetGR(struct _Unwind_Context* context, int index);
void _Unwind_SetGR(struct _Unwind_Context* context, int index, uint64_t value);
uint64_t _Unwind_GetIP(struct _Unwind_Context* context);
void _Unwind_SetIP(struct _Unwind_Context* context, uint64_t value);
uint64_t _Unwind_GetLanguageSpecificData(struct _Unwind_Context* context);
uint64_t _Unwind_GetRegionStart(struct _Unwind_Context* context);

// A pointer in a DWARF encoding at *p, moving *p past it (for the personality's LSDA).
uint64_t UnwindReadPointer(const uint8_t** p, uint8_t encoding, uint64_t data_base);

#ifdef __cplusplus
}
#endif

#endif
