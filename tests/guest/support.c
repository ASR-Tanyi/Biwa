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

int memcmp(const void* a, const void* b, size_t size) {
    const unsigned char* left = a;
    const unsigned char* right = b;
    for (size_t i = 0; i < size; ++i) {
        if (left[i] != right[i]) {
            return left[i] < right[i] ? -1 : 1;
        }
    }
    return 0;
}
