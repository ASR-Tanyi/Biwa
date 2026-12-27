// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The controller applet: what a game asks of it, what it answers, and when the host's screen for it
// closes.

#include "services/controller_applet.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/rt/system.h"

namespace {

using biwa::rt::services::ControllerRequest;
using biwa::rt::services::RunControllerApplet;
using Npads = std::vector<std::uint32_t>;
using Answer = std::array<std::uint32_t, 3>;  // players, the first one's npad, 0 or 1 for cancelled

TEST(ControllerAppletTest, ReadsWhatAGameAsks) {
    std::vector<std::byte> opened(0x14);
    std::vector<std::byte> asked(0x430);
    asked[0] = std::byte{2};
    asked[1] = std::byte{4};
    const ControllerRequest request = ControllerRequest::Read(opened, asked).value();
    EXPECT_EQ(request.least, 2U);
    EXPECT_EQ(request.most, 4U);
    EXPECT_FALSE(request.single);
    EXPECT_EQ(request.Text(), "The game asks for 2 to 4 players' controllers.");
    asked[5] = std::byte{1};
    EXPECT_TRUE(ControllerRequest::Read(opened, asked).value().single);
    opened[0x0A] = std::byte{3};
    EXPECT_EQ(ControllerRequest::Read(opened, asked).error().code(), biwa::Errc::kUnsupported);
    EXPECT_FALSE(ControllerRequest::Read(asked, asked));
}

TEST(ControllerAppletTest, AnswersWithThePlayersConnected) {
    const ControllerRequest one{.least = 1, .most = 1};
    EXPECT_EQ(one.Answer(Npads{0, 1}), (Answer{1, 0, 0}));  // a second controller is left out
    EXPECT_EQ(one.Answer(Npads{0x20}), (Answer{1, 0x20, 0}));
    EXPECT_EQ(one.Answer({}), (Answer{0, 0, 1}));
    const ControllerRequest several{.least = 2, .most = 4};
    EXPECT_EQ(several.Answer(Npads{0}), (Answer{1, 0, 1}));
    EXPECT_EQ(several.Answer(Npads{0, 1, 2}), (Answer{3, 0, 0}));
    EXPECT_EQ(several.Answer(Npads{0, 1, 2, 3, 4}), (Answer{4, 0, 0}));
    const ControllerRequest any{.least = 0, .most = 4, .single = true};
    EXPECT_EQ(any.Answer(Npads{2, 3}), (Answer{1, 2, 0}));
    EXPECT_EQ(any.Answer({}), (Answer{0, 0, 1}));
}

// A screen on which a player connects a controller each time it is looked at, and closed by the players
// after so many looks.
class Screen final : public biwa::rt::ControllerScreen {
   public:
    explicit Screen(int looks) : looks_(looks) {}
    void Open(const std::string& message) override { said = message; }
    void Close() override { ++closed; }
    [[nodiscard]] bool IsOpen() const override { return looked++ < looks_; }
    std::string said;
    int closed = 0;
    mutable int looked = 0;

   private:
    int looks_;
};

TEST(ControllerAppletTest, WaitsForThePlayers) {
    const std::atomic<bool> stop = false;
    const ControllerRequest two{.least = 2, .most = 2};
    // Too few: it closes by itself once there are enough.
    Screen screen(1000);
    const auto joining = [&] { return screen.looked < 3 ? Npads{0} : Npads{0, 1}; };
    EXPECT_EQ(RunControllerApplet(two, joining, &screen, stop), (Answer{2, 0, 0}));
    EXPECT_EQ(screen.looked, 3);
    EXPECT_EQ(screen.closed, 1);
    EXPECT_EQ(screen.said, "The game asks for 2 players' controllers. It goes on once they are connected.");
    // Closed with too few: cancelled.
    Screen closed(2);
    EXPECT_EQ(RunControllerApplet(two, [] { return Npads{0}; }, &closed, stop), (Answer{1, 0, 1}));
    // Enough from the start, to change them: until the players close it.
    Screen changing(4);
    EXPECT_EQ(RunControllerApplet(two, [] { return Npads{0, 1}; }, &changing, stop), (Answer{2, 0, 0}));
    EXPECT_EQ(changing.looked, 5);
    EXPECT_EQ(changing.said, "The game asks for 2 players' controllers. Close this window to go on.");
    // No window to show it on: at once.
    EXPECT_EQ(RunControllerApplet(two, [] { return Npads{0, 1}; }, nullptr, stop), (Answer{2, 0, 0}));
}

}  // namespace
