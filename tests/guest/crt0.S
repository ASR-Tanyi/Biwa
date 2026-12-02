// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The start of every homebrew test program: as Horizon's modules do, the module begins with a
// branch to its entry and the offset of its MOD0 header, which locates .dynamic, .bss and
// .eh_frame_hdr. The entry is main, which returns to whoever started the module.

    .section .text.crt0, "ax"
    .global __module_start
__module_start:
    b       main
    .word   __mod0 - __module_start

    .section .rodata.mod0, "a"
    .balign 4
__mod0:
    .ascii  "MOD0"
    .word   _DYNAMIC - __mod0
    .word   __bss_start - __mod0
    .word   __bss_end - __mod0
    .word   __eh_frame_hdr_start - __mod0
    .word   __eh_frame_hdr_end - __mod0
    .word   0                           // the runtime's module object: none
