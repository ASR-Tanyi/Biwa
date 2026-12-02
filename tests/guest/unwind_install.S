// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The register side of unwind.c. A context (struct _Unwind_Context) holds x0-x30 at 0, sp at 248,
// pc at 256, d8-d15 at 264.

    .text

// Saves the caller's registers as they are at the call into a context on the stack, pc being the
// return address; then calls `function`(x0, context).
.macro CAPTURE function
    sub     sp, sp, #352
    stp     x19, x20, [sp, #152]
    stp     x21, x22, [sp, #168]
    stp     x23, x24, [sp, #184]
    stp     x25, x26, [sp, #200]
    stp     x27, x28, [sp, #216]
    stp     x29, x30, [sp, #232]
    add     x9, sp, #352
    str     x9, [sp, #248]
    str     x30, [sp, #256]
    stp     d8, d9, [sp, #264]
    stp     d10, d11, [sp, #280]
    stp     d12, d13, [sp, #296]
    stp     d14, d15, [sp, #312]
    mov     x1, sp
    bl      \function
    ldr     x30, [sp, #240]
    add     sp, sp, #352
    ret
.endm

    .balign 4
    .global _Unwind_RaiseException
    .type   _Unwind_RaiseException, %function
_Unwind_RaiseException:  // returns only when no handler takes the exception
    CAPTURE UnwindRaise
    .size   _Unwind_RaiseException, . - _Unwind_RaiseException

    .balign 4
    .global _Unwind_Resume
    .type   _Unwind_Resume, %function
_Unwind_Resume:  // at the end of a cleanup: on with phase 2 from the cleanup's frame
    CAPTURE UnwindResume
    .size   _Unwind_Resume, . - _Unwind_Resume

    .balign 4
    .global UnwindInstall
    .type   UnwindInstall, %function
UnwindInstall:  // x0: the context to install; branches to its pc
    mov     x16, x0
    ldp     x19, x20, [x16, #152]
    ldp     x21, x22, [x16, #168]
    ldp     x23, x24, [x16, #184]
    ldp     x25, x26, [x16, #200]
    ldp     x27, x28, [x16, #216]
    ldp     x29, x30, [x16, #232]
    ldp     d8, d9, [x16, #264]
    ldp     d10, d11, [x16, #280]
    ldp     d12, d13, [x16, #296]
    ldp     d14, d15, [x16, #312]
    ldr     x9, [x16, #248]
    mov     sp, x9
    ldr     x17, [x16, #256]
    ldp     x0, x1, [x16, #0]
    br      x17
    .size   UnwindInstall, . - UnwindInstall
