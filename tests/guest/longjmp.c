// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// longjmp across three frames without resume sites to the function that called setjmp, a thousand
// times; then setjmp and longjmp in one frame a hundred thousand times over, which must not grow
// the host's stack (each resume removes the host frames since the guarded call). Exits with 0 when
// every result is right.

typedef unsigned long JumpBuffer[21];
__attribute__((returns_twice)) int setjmp(JumpBuffer buffer);
__attribute__((noreturn)) void longjmp(JumpBuffer buffer, int value);

static JumpBuffer g_buffer;
volatile int g_deepest;

__attribute__((noinline)) static void Deepest(JumpBuffer buffer, int n) {
    g_deepest = 3;
    longjmp(buffer, n + 1);
}
__attribute__((noinline)) static int Middle(JumpBuffer buffer, int n) {
    Deepest(buffer, n);
    return -1;
}
__attribute__((noinline)) static int Outer(JumpBuffer buffer, int n) { return Middle(buffer, n) + 1; }

__attribute__((noinline)) int Catch(int n) {
    const int result = setjmp(g_buffer);
    if (result != 0) {
        return result;
    }
    return Outer(g_buffer, n);
}

__attribute__((noinline)) int Loop(int times) {
    JumpBuffer here;
    volatile int done = 0;
    setjmp(here);
    if (done < times) {
        ++done;
        Outer(here, 0);
    }
    return done;
}

int main(void) {
    int sum = 0;
    for (int i = 0; i < 1000; ++i) {
        sum += Catch(i);
    }
    return sum == 500500 && g_deepest == 3 && Loop(100000) == 100000 ? 0 : 1;
}
