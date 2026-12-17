// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "before_exit.h"

#include <functional>
#include <mutex>
#include <utility>

namespace biwa::rt {

namespace {

std::mutex g_mutex;
std::function<void()> g_hook;

}  // namespace

void SetBeforeExit(std::function<void()> hook) {
    const std::scoped_lock lock(g_mutex);
    g_hook = std::move(hook);
}

void BeforeExit() {
    const std::scoped_lock lock(g_mutex);
    if (g_hook) {
        const std::function<void()> hook = std::move(g_hook);
        g_hook = nullptr;
        hook();
    }
}

}  // namespace biwa::rt
