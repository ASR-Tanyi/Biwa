// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <span>
#include <string_view>

#include "biwa/a64/lifted.h"

namespace biwa::rt::nvn {

// An NVN function Biwa implements: its name and its adapter.
struct Function {
    std::string_view name;
    BiwaLifted* call;
};

// Every NVN function Biwa implements (functions.cpp), each slot's adapter.
std::span<const Function> Functions();

}  // namespace biwa::rt::nvn
