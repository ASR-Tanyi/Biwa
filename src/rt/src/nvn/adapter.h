// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <cstring>
#include <tuple>
#include <type_traits>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/lifted.h"
#include "biwa/rt/host_fp.h"
#include "biwa/rt/nvn.h"

// Adapters between guest calls and NVN's host functions (docs/notes/nvn-abi.md, "Calls"): each is
// made from its host function's own signature, so the table that names them cannot disagree with
// what they take. A host function takes the Nvn, then its C arguments: integers, pointers as guest
// addresses (std::uint64_t), floats and doubles.

namespace biwa::rt::nvn {

// Where the next argument of each class is (AAPCS64): x0-x7, v0-v7, then 8-byte stack slots.
struct ArgumentCursor {
    unsigned integers = 0;
    unsigned floats = 0;
    unsigned stack = 0;
};

template <class T>
T ReadArgument(const BiwaCpu& c, ArgumentCursor& at) {
    static_assert(std::is_arithmetic_v<T>, "NVN arguments are integers, guest addresses or floats");
    std::uint64_t bits = 0;
    if constexpr (std::is_floating_point_v<T>) {
        if (at.floats < 8) {
            T value{};
            std::memcpy(&value, c.v[at.floats++], sizeof value);
            return value;
        }
    } else if (at.integers < 8) {
        bits = c.x[at.integers++];
        return static_cast<T>(bits);
    }
    bits = sem_read(c.sp + (std::uint64_t{8} * at.stack++), 8);
    T value{};
    std::memcpy(&value, &bits, sizeof value);
    return value;
}

template <class R>
void WriteResult(BiwaCpu& c, R result) {
    if constexpr (std::is_floating_point_v<R>) {
        std::memset(c.v[0], 0, sizeof c.v[0]);
        std::memcpy(c.v[0], &result, sizeof result);
    } else if constexpr (std::is_same_v<R, bool>) {
        c.x[0] = result ? 1 : 0;
    } else {
        c.x[0] = static_cast<std::uint64_t>(static_cast<std::make_unsigned_t<R>>(result));  // zero-extended
    }
}

// The Nvn of the run (Stop when none is installed).
Nvn& Current();

template <auto F>
struct Adapter;

template <class R, class... A, R (*F)(Nvn&, A...)>
struct Adapter<F> {
    static void Call(BiwaCpu* c, std::uint64_t /*ret*/) {
        const HostFp host(*c);
        ArgumentCursor at;
        const std::tuple<A...> arguments{ReadArgument<A>(*c, at)...};  // in order: a braced list
        Nvn& nvn = Current();
        if constexpr (std::is_void_v<R>) {
            std::apply([&](A... a) { F(nvn, a...); }, arguments);
        } else {
            WriteResult(*c, std::apply([&](A... a) { return F(nvn, a...); }, arguments));
        }
    }
};

}  // namespace biwa::rt::nvn
