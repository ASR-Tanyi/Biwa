// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/platform/process.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

using Args = std::vector<std::string>;

// As CommandLineToArgvW splits it: quotes around arguments with spaces or quotes, a quote escaped
// with a backslash, backslashes doubled only before a quote.
TEST(ProcessTest, QuotesArgumentsForWindows) {
    EXPECT_EQ(biwa::platform::WindowsCommandLine(Args{"ninja", "-C", "C:/Games/My Game/build"}),
              "ninja -C \"C:/Games/My Game/build\"");
    EXPECT_EQ(biwa::platform::WindowsCommandLine(Args{"a\"b", "", "c\\d", "e f\\", "g\\\"h"}),
              "\"a\\\"b\" \"\" c\\d \"e f\\\\\" \"g\\\\\\\"h\"");
}

TEST(ProcessTest, RunsAProgramAndGivesItsExitCode) {
#ifdef _WIN32
    const biwa::Result<int> code = biwa::platform::RunProgram(Args{"cmd", "/c", "exit 3"});
#else
    const biwa::Result<int> code = biwa::platform::RunProgram(Args{"sh", "-c", "exit 3"});
#endif
    ASSERT_TRUE(code) << code.error();
    EXPECT_EQ(*code, 3);
}

#ifndef _WIN32
// An argument with spaces and quotes arrives whole: no shell splits it.
TEST(ProcessTest, PassesArgumentsAsTheyAre) {
    const biwa::Result<int> code =
        biwa::platform::RunProgram(Args{"sh", "-c", "test \"$1\" = 'a \"b\" c'", "sh", "a \"b\" c"});
    ASSERT_TRUE(code) << code.error();
    EXPECT_EQ(*code, 0);
}
#endif

TEST(ProcessTest, FailsForAProgramThatDoesNotExist) {
    EXPECT_EQ(biwa::platform::RunProgram(Args{"biwa-no-such-program"}).error().code(), biwa::Errc::kIo);
    EXPECT_EQ(biwa::platform::RunProgram(Args{}).error().code(), biwa::Errc::kInvalidArgument);
}

}  // namespace
