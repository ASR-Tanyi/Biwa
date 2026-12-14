// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The main module of the coverage test: code the analysis cannot find (no symbol, no FDE, nothing
// branches to it or builds its address), reached through a pointer computed at run time from
// another function's address and an offset the assembler stored as data. The lifted game starts
// the interpreter there and writes it to coverage/main.tsv; built again with that coverage, it
// never starts the interpreter. Returns 0 when the hidden code's result is right either way.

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
    return hidden(Anchor(0)) == 43 ? 0 : 40;
}
