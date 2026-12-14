// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The keyboard and mouse as a controller, and the window on SDL's offscreen video driver (no
// display; the Vulkan surface needs a real one).

#include "biwa/window/window.h"

#include <SDL.h>
#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <thread>

namespace {

using biwa::window::MapInput;
using biwa::window::Pad;
namespace button = biwa::window::button;

std::array<std::uint8_t, SDL_NUM_SCANCODES> Keys(std::initializer_list<SDL_Scancode> held) {
    std::array<std::uint8_t, SDL_NUM_SCANCODES> keys{};
    for (const SDL_Scancode key : held) {
        keys.at(static_cast<std::size_t>(key)) = 1;
    }
    return keys;
}

TEST(MapInputTest, MapsKeysAndMouseButtonsToButtons) {
    EXPECT_EQ(MapInput({}), Pad{});
    const auto keys = Keys({SDL_SCANCODE_E, SDL_SCANCODE_LSHIFT, SDL_SCANCODE_SPACE, SDL_SCANCODE_F, SDL_SCANCODE_C,
                            SDL_SCANCODE_Q, SDL_SCANCODE_R, SDL_SCANCODE_TAB, SDL_SCANCODE_T, SDL_SCANCODE_1,
                            SDL_SCANCODE_2, SDL_SCANCODE_3, SDL_SCANCODE_X});
    const Pad pad = MapInput({.keys = keys, .mouse_buttons = SDL_BUTTON_LMASK | SDL_BUTTON_MMASK | SDL_BUTTON_RMASK});
    EXPECT_EQ(pad.buttons, button::kA | button::kB | button::kX | button::kY | button::kStickL | button::kStickR |
                               button::kL | button::kR | button::kZL | button::kZR | button::kPlus | button::kMinus |
                               button::kLeft | button::kUp | button::kRight | button::kDown);
    EXPECT_EQ(MapInput({.keys = Keys({SDL_SCANCODE_RSHIFT})}).buttons, button::kB);
    EXPECT_EQ(MapInput({.mouse_buttons = SDL_BUTTON_RMASK}).buttons, button::kZR);
    EXPECT_EQ(pad.stick_l_x, 0);
}

TEST(MapInputTest, WalksWithWasdAndSlowlyWithZ) {
    Pad pad = MapInput({.keys = Keys({SDL_SCANCODE_W})});
    EXPECT_EQ(pad.stick_l_x, 0);
    EXPECT_EQ(pad.stick_l_y, 0x7FFF);
    pad = MapInput({.keys = Keys({SDL_SCANCODE_A})});
    EXPECT_EQ(pad.stick_l_x, -0x7FFF);
    pad = MapInput({.keys = Keys({SDL_SCANCODE_S, SDL_SCANCODE_D})});  // on the circle
    EXPECT_EQ(pad.stick_l_x, 23170);
    EXPECT_EQ(pad.stick_l_y, -23170);
    pad = MapInput({.keys = Keys({SDL_SCANCODE_W, SDL_SCANCODE_S})});  // cancelled out
    EXPECT_EQ(pad.stick_l_y, 0);
    pad = MapInput({.keys = Keys({SDL_SCANCODE_Z, SDL_SCANCODE_W})});
    EXPECT_EQ(pad.stick_l_y, 13107);  // 0.4 of the way
    EXPECT_EQ(pad.buttons, 0U);       // Z alone is no button
}

TEST(MapInputTest, LooksWithTheMouse) {
    Pad pad = MapInput({.mouse_dx = 400.0, .mouse_dy = -200.0});  // right and up
    EXPECT_EQ(pad.stick_r_x, 16384);
    EXPECT_EQ(pad.stick_r_y, 8192);
    pad = MapInput({.mouse_dx = -5000.0, .mouse_dy = 5000.0});  // past the edge: at it
    EXPECT_EQ(pad.stick_r_x, -0x7FFF);
    EXPECT_EQ(pad.stick_r_y, -0x7FFF);
}

// A window on the offscreen driver: its size, a pad at rest, and closing.
TEST(WindowTest, OpensReportsItsSizeAndCloses) {
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "offscreen");
    biwa::Result<std::unique_ptr<biwa::window::Window>> window =
        biwa::window::Window::Open({.title = "test", .width = 320, .height = 180, .vulkan = false});
    ASSERT_TRUE(window) << window.error();
    EXPECT_EQ((*window)->size(), (std::pair<std::uint32_t, std::uint32_t>{320, 180}));
    EXPECT_EQ((*window)->pad(), Pad{});
    EXPECT_FALSE((*window)->closed());
    SDL_Event quit{.type = SDL_QUIT};
    ASSERT_EQ(SDL_PushEvent(&quit), 1);
    for (int i = 0; i < 200 && !(*window)->closed(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE((*window)->closed());
}

}  // namespace
