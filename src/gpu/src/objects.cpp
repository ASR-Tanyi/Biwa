// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/gpu/commands.h"

#include <type_traits>

namespace biwa::gpu {

static_assert(std::is_nothrow_move_constructible_v<Command>);

}  // namespace biwa::gpu
