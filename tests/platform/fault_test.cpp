// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/platform/fault.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <stdexcept>

#include "biwa/platform/thread.h"
#include "biwa/platform/virtual_memory.h"

namespace {

using biwa::platform::Fault;
using biwa::platform::FaultAction;

constexpr int kReported = 42;
std::byte* g_page = nullptr;  // the page the faulting access was meant for

// Says what it saw, as a fault report would, and ends the process with kReported.
FaultAction Report(const Fault& fault, bool /*first_chance*/, int& exit_code) {
    biwa::platform::WriteError(fault.kind != Fault::Kind::kAccess      ? "fault: not an access"
                               : fault.access == Fault::Access::kWrite ? "fault: write"
                               : fault.access == Fault::Access::kRead  ? "fault: read"
                                                                       : "fault: access");
    const bool there = fault.address_known && fault.address == reinterpret_cast<std::uintptr_t>(g_page);
    biwa::platform::WriteError(there ? " at the page\n" : " elsewhere\n");
    exit_code = kReported;
    return FaultAction::kEnd;
}

// A reserved page: nothing may touch it.
std::byte* Untouchable() { return *biwa::platform::Reserve(nullptr, biwa::platform::kPageSize); }

void Write(std::byte* page) { *static_cast<volatile std::byte*>(page) = std::byte{1}; }
[[maybe_unused]] std::byte Read(const std::byte* page) { return *static_cast<const volatile std::byte*>(page); }

TEST(FaultDeathTest, HandsAccessesToNoPageToTheHandler) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            biwa::platform::InstallFaultHandler(Report);
            g_page = Untouchable();
            Write(g_page);
        },
        ::testing::ExitedWithCode(kReported), "fault: write at the page");
#if defined(__x86_64__) || defined(_M_X64)  // the access is known on x86-64 hosts
    EXPECT_EXIT(
        {
            biwa::platform::InstallFaultHandler(Report);
            g_page = Untouchable();
            (void)Read(g_page);
        },
        ::testing::ExitedWithCode(kReported), "fault: read at the page");
#endif
}

// On threads HostThread starts too, with the stack the handler needs.
TEST(FaultDeathTest, HandlesFaultsOnHostThreads) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            biwa::platform::InstallFaultHandler(Report);
            g_page = Untouchable();
            biwa::Result<biwa::platform::HostThread> thread = biwa::platform::HostThread::Start([] { Write(g_page); });
            thread->Join();
        },
        ::testing::ExitedWithCode(kReported), "fault: write at the page");
}

// C++ exceptions (on Windows, exceptions to the vectored handler too) are not faults: the handler
// never sees them, though it would end the process if it did.
TEST(FaultTest, LeavesCppExceptionsAlone) {
    biwa::platform::InstallFaultHandler(Report);
    int caught = 0;
    for (int i = 0; i < 3; ++i) {
        try {
            throw std::runtime_error("not a fault");
        } catch (const std::runtime_error&) {
            ++caught;
        }
    }
    EXPECT_EQ(caught, 3);
}

}  // namespace
