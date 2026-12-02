// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Code the analysis cannot find: no symbol, no FDE, nothing branches to it or builds its address.
// main reaches it through a pointer computed at run time from another function's address and an
// offset the assembler stored as data. The lifted run must start the interpreter there once, and
// get the same result.

__asm__(
    "    .text\n"
    "    .balign 4\n"
    "hidden_add:\n"
    "    add w0, w0, #42\n"
    "    ret\n"
    "    .section .rodata\n"
    "    .balign 4\n"
    "    .global hidden_offset\n"
    "hidden_offset:\n"
    "    .word hidden_add - Anchor\n");

extern const int hidden_offset;

__attribute__((noinline)) int Anchor(int x) { return x + 1; }

int main(void) {
    int (*const hidden)(int) = (int (*)(int))((const char*)Anchor + hidden_offset);
    return hidden(Anchor(0)) == 43 ? 0 : 1;
}
