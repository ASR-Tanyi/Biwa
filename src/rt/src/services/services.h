// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

#include "biwa/rt/ipc.h"

// The runtime's services, one file each (docs/design/05-runtime-os.md, "Services"); OpenService
// and OpenNamedPort (biwa/rt/ipc.h) find them by name.

namespace biwa::rt::services {

// A result of module `module` with description `description`, as Horizon makes them.
constexpr std::uint32_t MakeResult(std::uint32_t module, std::uint32_t description) {
    return module | (description << 9);
}

std::shared_ptr<ServiceObject> MakeServiceManager();  // "sm:"
std::shared_ptr<ServiceObject> MakeTestService();     // "biwatest", for tests/guest/ipc_main.c

}  // namespace biwa::rt::services
