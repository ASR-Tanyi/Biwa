// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/platform/thread.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>

namespace {

// Deep recursion needs the reserved stack: 64 MiB of frames, far past a default thread's.
__attribute__((noinline)) std::size_t Deep(std::size_t depth) {
    volatile char frame[4096];
    frame[depth % sizeof(frame)] = 1;
    return depth == 0 ? 0 : Deep(depth - 1) + static_cast<std::size_t>(frame[depth % sizeof(frame)]);
}

TEST(HostThreadTest, RunsTheBodyOnAThreadWithALargeStack) {
    std::atomic<std::size_t> result{0};
    biwa::Result<biwa::platform::HostThread> thread =
        biwa::platform::HostThread::Start([&] { result = Deep(std::size_t{16} * 1024); });
    ASSERT_TRUE(thread) << thread.error();
    EXPECT_TRUE(thread->joinable());
    thread->Join();
    EXPECT_FALSE(thread->joinable());
    EXPECT_EQ(result.load(), 16U * 1024);
}

TEST(HostThreadTest, DetachesAThreadNobodyJoins) {
    std::atomic<bool> ran{false};
    {
        biwa::Result<biwa::platform::HostThread> thread = biwa::platform::HostThread::Start([&] { ran = true; });
        ASSERT_TRUE(thread);
    }
    while (!ran) {
    }
    SUCCEED();
}

}  // namespace
