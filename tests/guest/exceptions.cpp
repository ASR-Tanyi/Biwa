// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// C++ exceptions (with unwind.c and cxa.c as the program's runtime): thrown across three frames
// without landing pads to a catch by type; through a frame whose destructor runs in a cleanup
// before a catch-all; and thrown and caught five hundred times in a loop, where each resume must
// remove the host frames since the guarded call (the runner checks how many guarded calls were
// ever in progress at once). Exits with 0 when every result is right.

namespace {

int g_destroyed = 0;

struct Counted {
    ~Counted() { ++g_destroyed; }
};

[[gnu::noinline]] void Thrower(int n) { throw n; }
[[gnu::noinline]] int Middle(int n) {
    Thrower(n);
    return -1;
}
[[gnu::noinline]] int Outer(int n) { return Middle(n) + 1; }

[[gnu::noinline]] int Catch(int n) {
    try {
        return Outer(n);
    } catch (int thrown) {
        return thrown + 1;
    }
}

[[gnu::noinline]] int WithCleanup(int n) {
    const Counted counted;
    return Outer(n);
}

[[gnu::noinline]] int CatchAll(int n) {
    try {
        return WithCleanup(n);
    } catch (...) {
        return 7;
    }
}

[[gnu::noinline]] int Loop(int times) {
    int caught = 0;
    for (int i = 0; i < times; ++i) {
        try {
            Outer(i);
        } catch (int) {
            ++caught;
        }
    }
    return caught;
}

}  // namespace

extern "C" int main() {
    int sum = 0;
    for (int i = 0; i < 100; ++i) {
        sum += Catch(i);
    }
    const int all = CatchAll(3);
    const int caught = Loop(500);
    return sum == 5050 && all == 7 && g_destroyed == 1 && caught == 500 ? 0 : 1;
}
