// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Calls, tail calls, recursion, a switch through a jump table and calls through a table of
// function pointers (relocated by the runner, as rtld would). Exits with 0 when every result is
// right.

typedef int (*Operation)(int, int);

__attribute__((noinline)) static int Add(int a, int b) { return a + b; }
__attribute__((noinline)) static int Subtract(int a, int b) { return a - b; }
__attribute__((noinline)) static int Multiply(int a, int b) { return a * b; }

static Operation const kOperations[] = {Add, Subtract, Multiply};

__attribute__((noinline)) int Pick(int op, int a, int b) {
    switch (op) {
        case 0:
            return a + 1;
        case 1:
            return b + 2;
        case 2:
            return a * 3;
        case 3:
            return b - 4;
        case 4:
            return a ^ b;
        case 5:
            return a | 5;
        default:
            return -1;
    }
}

__attribute__((noinline)) int Apply(int i, int a, int b) { return kOperations[i % 3](a, b); }

__attribute__((noinline)) int Fibonacci(int n) { return n < 2 ? n : Fibonacci(n - 1) + Fibonacci(n - 2); }

int main(void) {
    int sum = 0;
    for (int i = 0; i < 9; ++i) {
        sum += Pick(i % 7, i, 2 * i);
        sum += Apply(i, i + 1, 3);
    }
    sum += Fibonacci(15);
    return sum == 746 ? 0 : 1;
}
