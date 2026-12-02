// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// A small unwinder for the test programs, written for them: the Itanium C++ ABI's two phases over
// .eh_frame, as the unwinder an SDK brings does it, enough for what Clang emits for AArch64 (CIEs
// "zR" and "zPLR", the common CFA rules). Its last step installs the handler's registers and
// branches to the landing pad, which is what lifted code sees of an exception
// (docs/design/04-cpu-recompiler.md, "Leaving functions other than by RET").

#include "unwind.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern const uint8_t __eh_frame_hdr_start[];

// Installs `context`'s registers and branches to its pc (unwind_install.S).
__attribute__((noreturn)) void UnwindInstall(const struct _Unwind_Context* context);

enum {
    kPeOmit = 0xFF,
    kPeIndirect = 0x80,
    kPePcRelative = 0x10,
    kPeDataRelative = 0x30,
};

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

static uint64_t Load(const uint8_t* p, unsigned size) {
    uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i) {
        value |= (uint64_t)p[i] << (8 * i);
    }
    return value;
}

static uint64_t SignExtend(uint64_t value, unsigned bits) {
    const uint64_t sign = (uint64_t)1 << (bits - 1);
    return (value ^ sign) - sign;
}

// A pointer in DWARF encoding `encoding` at *p, moving *p past it.
uint64_t UnwindReadPointer(const uint8_t** p, uint8_t encoding, uint64_t data_base) {
    if (encoding == kPeOmit) {
        return 0;
    }
    const uint8_t* field = *p;
    uint64_t value = 0;
    switch (encoding & 0x0F) {
        case 0x00:
        case 0x04:
        case 0x0C:
            value = Load(*p, 8);
            *p += 8;
            break;
        case 0x01:
            value = Uleb(p);
            break;
        case 0x09:
            value = (uint64_t)Sleb(p);
            break;
        case 0x02:
            value = Load(*p, 2);
            *p += 2;
            break;
        case 0x0A:
            value = SignExtend(Load(*p, 2), 16);
            *p += 2;
            break;
        case 0x03:
            value = Load(*p, 4);
            *p += 4;
            break;
        case 0x0B:
            value = SignExtend(Load(*p, 4), 32);
            *p += 4;
            break;
        default:
            __builtin_trap();
    }
    if (value == 0) {
        return 0;
    }
    switch (encoding & 0x70) {
        case 0x00:
            break;
        case kPePcRelative:
            value += (uint64_t)(uintptr_t)field;
            break;
        case kPeDataRelative:
            value += data_base;
            break;
        default:
            __builtin_trap();
    }
    if ((encoding & kPeIndirect) != 0) {
        value = *(const uint64_t*)(uintptr_t)value;
    }
    return value;
}

uint64_t _Unwind_GetGR(struct _Unwind_Context* context, int index) { return context->x[index]; }
void _Unwind_SetGR(struct _Unwind_Context* context, int index, uint64_t value) { context->x[index] = value; }
uint64_t _Unwind_GetIP(struct _Unwind_Context* context) { return context->pc; }
void _Unwind_SetIP(struct _Unwind_Context* context, uint64_t value) { context->pc = value; }
uint64_t _Unwind_GetLanguageSpecificData(struct _Unwind_Context* context) { return context->lsda; }
uint64_t _Unwind_GetRegionStart(struct _Unwind_Context* context) { return context->function; }

// What the FDE of a frame says.
struct Frame {
    const uint8_t* instructions;  // the CIE's, then the FDE's
    const uint8_t* instructions_end;
    const uint8_t* fde_instructions;
    const uint8_t* fde_instructions_end;
    uint64_t start;
    uint64_t code_align;
    int64_t data_align;
    unsigned return_register;
    Personality* personality;
    uint64_t lsda;
};

// The FDE covering `pc`, from .eh_frame_hdr's search table.
static bool FindFrame(uint64_t pc, struct Frame* frame) {
    const uint8_t* header = __eh_frame_hdr_start;
    const uint64_t base = (uint64_t)(uintptr_t)header;
    const uint8_t frame_encoding = header[1];
    const uint8_t count_encoding = header[2];
    const uint8_t table_encoding = header[3];
    const uint8_t* p = header + 4;
    UnwindReadPointer(&p, frame_encoding, base);
    const uint64_t count = UnwindReadPointer(&p, count_encoding, base);
    if (table_encoding != 0x3B) {  // datarel sdata4: what linkers write
        return false;
    }
    const uint8_t* table = p;
    uint64_t low = 0;
    uint64_t high = count;
    while (low < high) {  // the last entry starting at or before pc
        const uint64_t middle = low + (high - low) / 2;
        const uint64_t start = base + SignExtend(Load(table + middle * 8, 4), 32);
        if (start <= pc) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    if (low == 0) {
        return false;
    }
    const uint8_t* fde = (const uint8_t*)(uintptr_t)(base + SignExtend(Load(table + (low - 1) * 8 + 4, 4), 32));

    // The FDE: length, CIE pointer, then its fields in the CIE's encodings.
    const uint32_t fde_length = (uint32_t)Load(fde, 4);
    const uint8_t* fde_end = fde + 4 + fde_length;
    const uint8_t* cie = fde + 4 - (uint32_t)Load(fde + 4, 4);
    const uint32_t cie_length = (uint32_t)Load(cie, 4);
    const uint8_t* cie_end = cie + 4 + cie_length;
    const uint8_t* q = cie + 9;  // past length, id and version
    const char* augmentation = (const char*)q;
    while (*q != 0) {
        ++q;
    }
    ++q;
    frame->code_align = Uleb(&q);
    frame->data_align = Sleb(&q);
    frame->return_register = (unsigned)Uleb(&q);
    uint8_t fde_encoding = 0;
    uint8_t lsda_encoding = kPeOmit;
    frame->personality = NULL;
    if (augmentation[0] == 'z') {
        const uint64_t length = Uleb(&q);
        const uint8_t* data_end = q + length;
        for (const char* a = augmentation + 1; *a != 0; ++a) {
            if (*a == 'R') {
                fde_encoding = *q++;
            } else if (*a == 'L') {
                lsda_encoding = *q++;
            } else if (*a == 'P') {
                const uint8_t encoding = *q++;
                frame->personality = (Personality*)(uintptr_t)UnwindReadPointer(&q, encoding, 0);
            }
        }
        q = data_end;
    }
    frame->instructions = q;
    frame->instructions_end = cie_end;

    q = fde + 8;
    frame->start = UnwindReadPointer(&q, fde_encoding, 0);
    const uint64_t range = UnwindReadPointer(&q, fde_encoding & 0x0F, 0);
    frame->lsda = 0;
    if (augmentation[0] == 'z') {
        const uint64_t length = Uleb(&q);
        const uint8_t* data_end = q + length;
        if (lsda_encoding != kPeOmit) {
            frame->lsda = UnwindReadPointer(&q, lsda_encoding, 0);
        }
        q = data_end;
    }
    frame->fde_instructions = q;
    frame->fde_instructions_end = fde_end;
    return pc < frame->start + range;
}

// The CFA rules at a pc: the CFA is a register plus an offset; a register saved in the frame is at
// the CFA plus an offset.
enum { kRegisters = 96 };
struct Rules {
    unsigned cfa_register;
    int64_t cfa_offset;
    bool saved[kRegisters];
    int64_t offset[kRegisters];
};

static void Run(const uint8_t* p, const uint8_t* end, const struct Frame* frame, uint64_t pc, uint64_t location,
                struct Rules* rules, const struct Rules* initial) {
    struct Rules remembered[4];
    unsigned depth = 0;
    while (p < end && location <= pc) {
        const uint8_t op = *p++;
        unsigned reg = 0;
        switch (op >> 6) {
            case 1:  // advance_loc
                location += (op & 0x3F) * frame->code_align;
                continue;
            case 2:  // offset
                reg = op & 0x3F;
                rules->saved[reg] = true;
                rules->offset[reg] = (int64_t)Uleb(&p) * frame->data_align;
                continue;
            case 3:  // restore
                reg = op & 0x3F;
                rules->saved[reg] = initial->saved[reg];
                rules->offset[reg] = initial->offset[reg];
                continue;
            default:
                break;
        }
        switch (op) {
            case 0x00:  // nop
                break;
            case 0x02:  // advance_loc1
                location += *p++ * frame->code_align;
                break;
            case 0x03:  // advance_loc2
                location += Load(p, 2) * frame->code_align;
                p += 2;
                break;
            case 0x04:  // advance_loc4
                location += Load(p, 4) * frame->code_align;
                p += 4;
                break;
            case 0x05:  // offset_extended
                reg = (unsigned)Uleb(&p);
                rules->saved[reg] = true;
                rules->offset[reg] = (int64_t)Uleb(&p) * frame->data_align;
                break;
            case 0x06:  // restore_extended
                reg = (unsigned)Uleb(&p);
                rules->saved[reg] = initial->saved[reg];
                rules->offset[reg] = initial->offset[reg];
                break;
            case 0x07:  // undefined
            case 0x08:  // same_value
                rules->saved[Uleb(&p)] = false;
                break;
            case 0x0A:  // remember_state
                remembered[depth++] = *rules;
                break;
            case 0x0B:  // restore_state
                *rules = remembered[--depth];
                break;
            case 0x0C:  // def_cfa
                rules->cfa_register = (unsigned)Uleb(&p);
                rules->cfa_offset = (int64_t)Uleb(&p);
                break;
            case 0x0D:  // def_cfa_register
                rules->cfa_register = (unsigned)Uleb(&p);
                break;
            case 0x0E:  // def_cfa_offset
                rules->cfa_offset = (int64_t)Uleb(&p);
                break;
            case 0x11:  // offset_extended_sf
                reg = (unsigned)Uleb(&p);
                rules->saved[reg] = true;
                rules->offset[reg] = Sleb(&p) * frame->data_align;
                break;
            case 0x12:  // def_cfa_sf
                rules->cfa_register = (unsigned)Uleb(&p);
                rules->cfa_offset = Sleb(&p) * frame->data_align;
                break;
            case 0x13:  // def_cfa_offset_sf
                rules->cfa_offset = Sleb(&p) * frame->data_align;
                break;
            case 0x2D:  // AArch64 negate_ra_state: no pointer authentication here
                break;
            case 0x2E:  // GNU_args_size
                Uleb(&p);
                break;
            default:
                __builtin_trap();
        }
    }
}

// The value of DWARF register `reg` (x0-x30, sp, then d8-d15 as 72-79).
static uint64_t* Register(struct _Unwind_Context* context, unsigned reg) {
    if (reg <= 31) {
        return &context->x[reg];
    }
    if (reg >= 72 && reg < 80) {
        return &context->d[reg - 72];
    }
    __builtin_trap();
}

// Fills in the frame's pc fields of `context` for `frame`.
static void Describe(struct _Unwind_Context* context, const struct Frame* frame) {
    context->lsda = frame->lsda;
    context->function = frame->start;
}

// Moves `context` from its frame to the caller's: the CFA rules at pc - 1 (pc is a return address).
static void Step(struct _Unwind_Context* context, const struct Frame* frame) {
    struct Rules initial = {.cfa_register = 31, .cfa_offset = 0};
    Run(frame->instructions, frame->instructions_end, frame, ~(uint64_t)0, 0, &initial, &initial);
    struct Rules rules = initial;
    Run(frame->fde_instructions, frame->fde_instructions_end, frame, context->pc - 1, frame->start, &rules, &initial);
    const uint64_t cfa = *Register(context, rules.cfa_register) + (uint64_t)rules.cfa_offset;
    struct _Unwind_Context caller = *context;
    for (unsigned reg = 0; reg < kRegisters; ++reg) {
        if (rules.saved[reg]) {
            *Register(&caller, reg) = *(const uint64_t*)(uintptr_t)(cfa + (uint64_t)rules.offset[reg]);
        }
    }
    caller.x[31] = cfa;
    caller.pc = *Register(&caller, frame->return_register);
    *context = caller;
}

// Phase 2 from `context`'s frame: cleanups, then the handler found in phase 1 (its CFA in
// private_2), whose context is installed.
static _Unwind_Reason_Code Cleanup(struct _Unwind_Exception* exception, struct _Unwind_Context* context) {
    for (;;) {
        struct Frame frame;
        if (!FindFrame(context->pc - 1, &frame)) {
            return _URC_FATAL_PHASE2_ERROR;
        }
        Describe(context, &frame);
        struct _Unwind_Context here = *context;
        Step(context, &frame);  // to know this frame's CFA: the caller's SP
        if (frame.personality != NULL) {
            const int actions = _UA_CLEANUP_PHASE | (context->x[31] == exception->private_2 ? _UA_HANDLER_FRAME : 0);
            const _Unwind_Reason_Code code =
                frame.personality(1, actions, exception->exception_class, exception, &here);
            if (code == _URC_INSTALL_CONTEXT) {
                UnwindInstall(&here);
            }
            if (code != _URC_CONTINUE_UNWIND) {
                return _URC_FATAL_PHASE2_ERROR;
            }
        }
    }
}

// The C side of _Unwind_RaiseException: `context` is the thrower's frame at the call.
_Unwind_Reason_Code UnwindRaise(struct _Unwind_Exception* exception, const struct _Unwind_Context* context) {
    struct _Unwind_Context search = *context;
    for (;;) {  // phase 1: the frame of the handler
        struct Frame frame;
        if (!FindFrame(search.pc - 1, &frame)) {
            return _URC_END_OF_STACK;
        }
        Describe(&search, &frame);
        struct _Unwind_Context here = search;
        Step(&search, &frame);
        if (frame.personality != NULL) {
            const _Unwind_Reason_Code code =
                frame.personality(1, _UA_SEARCH_PHASE, exception->exception_class, exception, &here);
            if (code == _URC_HANDLER_FOUND) {
                exception->private_2 = search.x[31];  // the handler frame's CFA
                break;
            }
            if (code != _URC_CONTINUE_UNWIND) {
                return _URC_FATAL_PHASE1_ERROR;
            }
        }
    }
    struct _Unwind_Context cleanup = *context;
    return Cleanup(exception, &cleanup);
}

// The C side of _Unwind_Resume: `context` is the frame of the cleanup that called it.
void UnwindResume(struct _Unwind_Exception* exception, const struct _Unwind_Context* context) {
    struct _Unwind_Context cleanup = *context;
    Cleanup(exception, &cleanup);
    __builtin_trap();
}
