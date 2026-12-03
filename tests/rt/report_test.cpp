// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Stop and crash reports: their text, the SVCs a thread made last, and backtraces from frame records
// that end where the records stop being plausible instead of faulting. In the address space test
// program: the frame records are in the process's guest window. The reports of real stops and
// faults are tested end to end by guest.stops.* (tests/guest/stops_main.c).

#include "biwa/rt/report.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/kernel.h"

namespace {

using biwa::rt::kStackRegion;
using biwa::rt::MemoryState;

constexpr std::uint64_t kPage = biwa::platform::kPageSize;
constexpr std::uint64_t kMain = biwa::rt::kWindow.base + 0x3000;  // a module "main" of 4 pages
constexpr std::uint64_t kStack = kStackRegion.base + 0x10'0000;   // 4 pages of stack

void NoCode(BiwaCpu* /*c*/, uint64_t /*ret*/) {}

const std::array<BiwaModule, 1> kModules = {
    BiwaModule{.name = "main", .base = kMain, .size = 4 * kPage, .build_id = {}}};
const std::array<BiwaLiftedFunction, 3> kFunctions = {
    BiwaLiftedFunction{kMain + 0x100, NoCode},
    BiwaLiftedFunction{kMain + 0x200, NoCode},
    BiwaLiftedFunction{kMain + 0x300, NoCode},
};

const std::array<BiwaSymbol, 2> kSymbols = {
    BiwaSymbol{kMain + 0x200, 0x40, "_ZN4game6Level2Ev"},
    BiwaSymbol{kMain + 0x300, 0, "Level3"},  // no size: only its first instruction
};

biwa::rt::ProcessInfo Process() {
    return {.program_id = 0x0100'0000'0000'1000, .core_mask = 1, .memory_size = 0x1000'0000};
}

// A kernel with 4 pages of stack mapped, whose memory map backtraces read.
class ReportTest : public ::testing::Test {
   protected:
    void SetUp() override {
        ASSERT_TRUE(biwa::rt::CommitGuest(kStack, 4 * kPage, biwa::platform::Protection::kReadWrite));
        ASSERT_TRUE(kernel_.memory().Set(
            kStack, 4 * kPage,
            {.state = MemoryState::kStack, .permission = biwa::rt::kPermissionRead | biwa::rt::kPermissionWrite},
            biwa::rt::Mapping::kMap));
        biwa::rt::InstallKernel(&kernel_);
        biwa::rt::SetReportGame(kModules, kFunctions, kSymbols);
        biwa::rt::ForgetRecentSvcs();
    }
    void TearDown() override {
        biwa::rt::InstallKernel(nullptr);
        biwa::rt::SetReportGame({}, {});
        EXPECT_TRUE(biwa::rt::DecommitGuest(kStack, 4 * kPage));
    }

    // A frame record at `at`: the caller's record, then the return address.
    static void Record(std::uint64_t at, std::uint64_t next, std::uint64_t ret) {
        sem_write(at, 8, next);
        sem_write(at + 8, 8, ret);
    }

    std::vector<std::uint64_t> Frames(const BiwaCpu& c, std::uint64_t pc) {
        std::array<std::uint64_t, 8> frames{};
        const std::size_t count = biwa::rt::Backtrace(c, pc, frames);
        return {frames.begin(), frames.begin() + static_cast<std::ptrdiff_t>(count)};
    }

    biwa::rt::Kernel kernel_{Process()};
};

TEST(ReportNamesTest, NamesHorizonsSvcs) {
    EXPECT_STREQ(biwa::rt::SvcName(0x01), "SetHeapSize");
    EXPECT_STREQ(biwa::rt::SvcName(0x29), "GetInfo");
    EXPECT_STREQ(biwa::rt::SvcName(0x45), "CreateEvent");
    EXPECT_STREQ(biwa::rt::SvcName(0x7F), "CallSecureMonitor");
    EXPECT_EQ(biwa::rt::SvcName(0x38), nullptr);
    EXPECT_EQ(biwa::rt::SvcName(0x80), nullptr);
}

TEST(ReportTextTest, WritesNumbersAndCutsOffWhatDoesNotFit) {
    biwa::rt::ReportText text;
    text.Add("pc ").Hex(0x1a4).Add(" ").Hex(0x1a4, 8).Add(" ").Decimal(1234).Add(" ").Hex(0, 2);
    EXPECT_EQ(text.view(), "pc 0x1a4 000001a4 1234 00");
    const std::string long_line(20'000, 'a');
    text.Add(long_line).Add("lost");
    EXPECT_EQ(text.view().size(), 16U * 1024);
    text.Clear();
    EXPECT_TRUE(text.view().empty());
}

// The last 16, oldest first; one that stopped the code did not return.
TEST(ReportSvcTest, KeepsTheThreadsLastSvcs) {
    biwa::rt::ForgetRecentSvcs();
    BiwaCpu c{};
    for (std::uint32_t i = 0; i < 20; ++i) {
        c.x[0] = i;
        c.pc = kMain + (std::uint64_t{4} * i);
        biwa::rt::RecordSvcStart(c, i);
        c.x[0] = 0x100 + i;
        if (i != 19) {
            biwa::rt::RecordSvcEnd(c);
        }
    }
    std::array<biwa::rt::SvcRecord, biwa::rt::kRecentSvcs> svcs{};
    ASSERT_EQ(biwa::rt::RecentSvcs(svcs), 16U);
    EXPECT_EQ(svcs[0].imm, 4U);
    EXPECT_EQ(svcs[0].arguments[0], 4U);
    EXPECT_EQ(svcs[0].result, 0x104U);
    EXPECT_TRUE(svcs[0].returned);
    EXPECT_EQ(svcs[15].imm, 19U);
    EXPECT_EQ(svcs[15].pc, kMain + 0x4C);
    EXPECT_FALSE(svcs[15].returned);
    biwa::rt::ForgetRecentSvcs();
    EXPECT_EQ(biwa::rt::RecentSvcs(svcs), 0U);
}

// pc, then x30 while the function has not saved it, then each record's return address.
TEST_F(ReportTest, FollowsTheFrameRecords) {
    Record(kStack + 0x100, kStack + 0x200, kMain + 0x214);
    Record(kStack + 0x200, kStack + 0x300, kMain + 0x318);
    Record(kStack + 0x300, 0, 0xFFFF'FFFF'FFFF'F000);
    BiwaCpu c{};
    c.x[29] = kStack + 0x100;
    c.x[30] = kMain + 0x214;  // saved in the record already
    EXPECT_EQ(Frames(c, kMain + 0x120),
              (std::vector<std::uint64_t>{kMain + 0x120, kMain + 0x214, kMain + 0x318, 0xFFFF'FFFF'FFFF'F000}));
    c.x[30] = kMain + 0x234;  // a leaf: its caller is in x30 only
    EXPECT_EQ(Frames(c, kMain + 0x120), (std::vector<std::uint64_t>{kMain + 0x120, kMain + 0x234, kMain + 0x214,
                                                                    kMain + 0x318, 0xFFFF'FFFF'FFFF'F000}));
    c.x[30] = kMain + 0x130;  // where a call in the same function returned: not a frame
    EXPECT_EQ(Frames(c, kMain + 0x120).size(), 4U);
}

TEST_F(ReportTest, EndsTheBacktraceWhereTheRecordsAreNotPlausible) {
    BiwaCpu c{};
    c.x[30] = kMain + 0x234;
    Record(kStack + 0x100, kStack + 0x80, kMain + 0x214);  // the caller's record below this one
    c.x[29] = kStack + 0x100;
    EXPECT_EQ(Frames(c, kMain + 0x120), (std::vector<std::uint64_t>{kMain + 0x120, kMain + 0x234, kMain + 0x214}));
    Record(kStack + 0x100, kStack + 0x100, kMain + 0x214);  // itself
    EXPECT_EQ(Frames(c, kMain + 0x120).size(), 3U);
    Record(kStack + 0x100, kStack + (4 * kPage) - 8, kMain + 0x214);  // half outside the stack
    EXPECT_EQ(Frames(c, kMain + 0x120).size(), 3U);
    Record(kStack + 0x100, kStack + 0x204, kMain + 0x214);  // misaligned
    EXPECT_EQ(Frames(c, kMain + 0x120).size(), 3U);
    c.x[29] = kStack + (4 * kPage);  // unmapped
    EXPECT_EQ(Frames(c, kMain + 0x120), (std::vector<std::uint64_t>{kMain + 0x120, kMain + 0x234}));
    c.x[29] = kStack + 0x101;  // misaligned
    EXPECT_EQ(Frames(c, kMain + 0x120).size(), 2U);
    c.x[29] = 0;
    c.x[30] = 0;
    EXPECT_EQ(Frames(c, kMain + 0x120), (std::vector<std::uint64_t>{kMain + 0x120}));
    std::array<std::uint64_t, 2> two{};
    Record(kStack + 0x100, kStack + 0x200, kMain + 0x214);
    Record(kStack + 0x200, 0, kMain + 0x318);
    c.x[29] = kStack + 0x100;
    EXPECT_EQ(biwa::rt::Backtrace(c, kMain + 0x120, two), 2U);  // no further than it may write
}

TEST_F(ReportTest, NamesAddressesBySymbolsWhereTheyHaveThem) {
    const auto where = [](std::uint64_t address) {
        biwa::rt::ReportText text;
        const bool named = biwa::rt::AddWhere(text, address);
        return std::string(text.view()) + (named ? " named" : "");
    };
    EXPECT_EQ(where(kMain + 0x200), "main+0x200 [_ZN4game6Level2Ev] named");
    EXPECT_EQ(where(kMain + 0x23C), "main+0x23c [_ZN4game6Level2Ev+0x3c] named");
    EXPECT_EQ(where(kMain + 0x240), "main+0x240");  // past its size
    EXPECT_EQ(where(kMain + 0x300), "main+0x300 [Level3] named");
    EXPECT_EQ(where(kMain + 0x304), "main+0x304");
    EXPECT_EQ(where(kMain + 0x100), "main+0x100");
    EXPECT_EQ(where(kMain - 4), "0x1000002ffc");
}

TEST_F(ReportTest, ReportsAStopWithItsContext) {
    Record(kStack + 0x100, 0, kMain + 0x318);
    BiwaCpu c{};
    c.x[29] = kStack + 0x100;
    c.x[30] = kMain + 0x214;
    c.x[3] = 0xABCD;
    c.sp = kStack + 0xF0;
    c.pc = kMain + 0x124;
    biwa::rt::RecordSvcStart(c, 0x7F);
    biwa::rt::ReportText text;
    biwa::rt::WriteStopReport(text, biwa::rt::GuestStop(biwa::rt::GuestStop::Kind::kSupervisorCall, 0x7F, c.pc), c, 5);
    const std::string_view report = text.view();
    EXPECT_TRUE(report.starts_with(
        "biwa: thread 5: SVC 0x7f CallSecureMonitor is not implemented at main+0x120 (in main+0x100)\n"))
        << report;
    EXPECT_TRUE(report.contains("  x3  000000000000abcd")) << report;
    EXPECT_TRUE(report.contains("\n  #0  0000001000003120 main+0x120 (in main+0x100)\n")) << report;
    EXPECT_TRUE(report.contains("\n  #1  0000001000003214 main+0x214 [_ZN4game6Level2Ev+0x14]\n")) << report;
    EXPECT_TRUE(report.contains("\n  #2  0000001000003318 main+0x318 (in main+0x300 [Level3])\n")) << report;
    EXPECT_TRUE(
        report.contains("  SVC 0x7f CallSecureMonitor(0x0, 0x0, 0x0, 0xabcd, 0x0, 0x0) did not return at "
                        "main+0x120\n"))
        << report;
}

// Not a fault of guest code: the handler leaves it to the host, saying nothing before the last
// chance.
TEST(ReportFaultTest, PassesOnFaultsOutsideGuestCode) {
    biwa::platform::Fault fault;
    fault.kind = biwa::platform::Fault::Kind::kAccess;
    fault.address_known = true;
    fault.address = 0x10;
    int exit_code = 0;
    EXPECT_EQ(biwa::rt::ReportFault(fault, true, exit_code), biwa::platform::FaultAction::kPass);
    EXPECT_EQ(biwa::rt::ReportFault(fault, false, exit_code), biwa::platform::FaultAction::kPass);  // no guest runs
    EXPECT_EQ(exit_code, 0);
    EXPECT_EQ(biwa::rt::LiftedFunctionAt(reinterpret_cast<std::uintptr_t>(&NoCode)), 0U);  // not lifted code
}

}  // namespace
