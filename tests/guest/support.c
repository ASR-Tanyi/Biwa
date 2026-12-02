// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// What a freestanding program still needs: Clang may turn loops and copies into these calls.

#include <stddef.h>

void* memcpy(void* restrict to, const void* restrict from, size_t size) {
    unsigned char* out = to;
    const unsigned char* in = from;
    for (size_t i = 0; i < size; ++i) {
        out[i] = in[i];
    }
    return to;
}

void* memset(void* to, int value, size_t size) {
    unsigned char* out = to;
    for (size_t i = 0; i < size; ++i) {
        out[i] = (unsigned char)value;
    }
    return to;
}
