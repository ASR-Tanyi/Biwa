// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The window on SDL's offscreen video driver (no display; the Vulkan surface needs a real one) with
// game controllers on SDL's virtual joystick driver, and the audio device on SDL's dummy audio
// driver.

#include "biwa/window/window.h"

#include <SDL.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string_view>
#include <thread>
#include <vector>

#include "biwa/window/audio.h"
#include "biwa/window/host.h"

namespace {

using biwa::window::AudioDevice;
using biwa::window::Pad;
namespace button = biwa::window::button;

// Waits up to a second for `done`.
template <class F>
bool WaitFor(F done) {
    for (int i = 0; i < 200; ++i) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
}

// A window on the offscreen driver: its size, player 1 at rest (the keyboard and mouse) and no
// one else, and closing.
TEST(WindowTest, OpensReportsItsSizeAndCloses) {
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "offscreen");
    // The title, read on the thread that gives it to the window (at SDL's own event of each wait).
    // Watched from before that thread starts until it has ended, as SDL reads its watches unlocked.
    std::atomic<bool> titled = false;
    const SDL_EventFilter watch = [](void* seen, SDL_Event*) {
        const std::string_view title = SDL_GetWindowTitle(SDL_GetWindowFromID(1));
        *static_cast<std::atomic<bool>*>(seen) = title == "test | 60 of 60 fps";
        return 0;
    };
    SDL_AddEventWatch(watch, &titled);
    biwa::Result<std::unique_ptr<biwa::window::Window>> window =
        biwa::window::Window::Open({.title = "test", .width = 320, .height = 180, .vulkan = false});
    ASSERT_TRUE(window) << window.error();
    EXPECT_EQ((*window)->size(), (std::pair<std::uint32_t, std::uint32_t>{320, 180}));
    ASSERT_TRUE(WaitFor([&] { return (*window)->pads()[0].has_value(); }));
    EXPECT_EQ((*window)->pads()[0], Pad{});
    EXPECT_FALSE((*window)->pads()[1].has_value());
    EXPECT_FALSE((*window)->closed());
    (*window)->SetTitle("test | 60 of 60 fps");
    EXPECT_TRUE(WaitFor([&] { return titled.load(); }));
    SDL_Event quit{.type = SDL_QUIT};
    ASSERT_EQ(SDL_PushEvent(&quit), 1);
    EXPECT_TRUE(WaitFor([&] { return (*window)->closed(); }));
    window->reset();
    SDL_DelEventWatch(watch, &titled);
}

// The key-map editor, opened and closed by the game's side, and closed by the user.
TEST(WindowTest, OpensTheEditorWhenAsked) {
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "offscreen");
    biwa::Result<std::unique_ptr<biwa::window::Window>> window =
        biwa::window::Window::Open({.title = "test", .width = 320, .height = 180, .vulkan = false});
    ASSERT_TRUE(window) << window.error();
    EXPECT_FALSE((*window)->editor_open());
    (*window)->OpenEditor("Two players.");
    EXPECT_TRUE((*window)->editor_open());
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // it lasts
    EXPECT_TRUE((*window)->editor_open());
    (*window)->CloseEditor();
    EXPECT_TRUE(WaitFor([&] { return !(*window)->editor_open(); }));
    (*window)->OpenEditor("Again.");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    // F1 in the game's window closes it.
    SDL_Event key{.type = SDL_KEYDOWN};
    key.key.keysym.scancode = SDL_SCANCODE_F1;
    ASSERT_EQ(SDL_PushEvent(&key), 1);
    EXPECT_TRUE(WaitFor([&] { return !(*window)->editor_open(); }));
}

// The languages the host's user prefers, as SDL gives them.
TEST(HostTest, NamesThePreferredLanguages) {
    SDL_SetHint(SDL_HINT_PREFERRED_LOCALES, "zh_Hans_CN,en_US,ja");
    const std::vector<biwa::window::Locale> locales = biwa::window::PreferredLocales();
    ASSERT_EQ(locales.size(), 3U);
    EXPECT_EQ(locales[0].language, "zh");
    EXPECT_EQ(locales[0].country, "CN");
    EXPECT_EQ(locales[1].country, "US");
    EXPECT_EQ(locales[2].language, "ja");
    EXPECT_EQ(locales[2].country, "");
    // Without the hint, the host's own (SDL built without them gives none, on every host).
    SDL_SetHint(SDL_HINT_PREFERRED_LOCALES, nullptr);
#ifndef _WIN32
    SDL_setenv("LANG", "de_AT.UTF-8", 1);
    ASSERT_FALSE(biwa::window::PreferredLocales().empty());
    EXPECT_EQ(biwa::window::PreferredLocales()[0].language, "de");
#endif
    EXPECT_FALSE(biwa::window::PreferredLocales().empty());
}

// Game controllers on SDL's virtual joystick driver: each player on "auto" takes the next one
// connected, reads its buttons by position and its sticks, and loses it when it goes.
TEST(WindowTest, ReadsGameControllersAsTheyComeAndGo) {
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "offscreen");
    biwa::Result<std::unique_ptr<biwa::window::Window>> window =
        biwa::window::Window::Open({.title = "test", .width = 320, .height = 180, .vulkan = false});
    ASSERT_TRUE(window) << window.error();
    // Virtual controllers, on the joystick subsystem the window started (SDL's subsystems start and
    // stop on one thread; its joystick functions lock for themselves).
    const auto attach = [] {
        SDL_VirtualJoystickDesc desc{};
        desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
        desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
        desc.naxes = SDL_CONTROLLER_AXIS_MAX;
        desc.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
        return SDL_JoystickAttachVirtualEx(&desc);
    };
    const int first = attach();
    ASSERT_GE(first, 0) << SDL_GetError();
    SDL_Joystick* const one = SDL_JoystickOpen(first);
    ASSERT_NE(one, nullptr) << SDL_GetError();
    ASSERT_TRUE(WaitFor([&] { return (*window)->connected_pads().size() == 1; }));
    EXPECT_EQ((*window)->connected_pads()[0].guid.size(), 32U);
    // Player 1 has it with the keyboard and mouse: the bottom face button is B, the right stick
    // down (SDL's positive) is down.
    SDL_JoystickSetVirtualButton(one, SDL_CONTROLLER_BUTTON_A, 1);
    SDL_JoystickSetVirtualAxis(one, SDL_CONTROLLER_AXIS_RIGHTY, 0x7FFF);
    ASSERT_TRUE(WaitFor([&] { return (*window)->pads()[0].value_or(Pad{}).buttons == button::kB; }));
    EXPECT_EQ((*window)->pads()[0].value_or(Pad{}).stick_r_y, -0x7FFF);
    EXPECT_FALSE((*window)->pads()[1].has_value());
    // A second one is player 2's.
    const int second = attach();
    ASSERT_GE(second, 0) << SDL_GetError();
    SDL_Joystick* const two = SDL_JoystickOpen(second);
    ASSERT_NE(two, nullptr) << SDL_GetError();
    SDL_JoystickSetVirtualButton(two, SDL_CONTROLLER_BUTTON_B, 1);
    ASSERT_TRUE(WaitFor([&] {
        const auto pads = (*window)->pads();
        return pads[1].has_value() && pads[1].value_or(Pad{}).buttons == button::kA;
    }));
    // Player 2 set to none: gone, though its controller is still there.
    biwa::window::InputConfig config = (*window)->input_config();
    config.players[1].pad = "none";
    (*window)->SetInputConfig(config);
    EXPECT_TRUE(WaitFor([&] { return !(*window)->pads()[1].has_value(); }));
    config.players[1].pad = "auto";
    (*window)->SetInputConfig(config);
    EXPECT_TRUE(WaitFor([&] { return (*window)->pads()[1].has_value(); }));
    // The first one goes: the second is player 1's now, and player 2 has none.
    SDL_JoystickClose(one);
    ASSERT_EQ(SDL_JoystickDetachVirtual(first), 0) << SDL_GetError();
    ASSERT_TRUE(WaitFor([&] { return (*window)->connected_pads().size() == 1; }));
    EXPECT_TRUE(WaitFor([&] {
        const auto pads = (*window)->pads();
        return pads[0].value_or(Pad{}).buttons == button::kA && !pads[1].has_value();
    }));
    SDL_JoystickClose(two);
    SDL_JoystickDetachVirtual(0);
}

// A player's controller shakes as strongly as told, weak shakes raised, until told otherwise, unless the
// player has that off.
TEST(WindowTest, ShakesThePlayersGameControllers) {
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "offscreen");
    biwa::Result<std::unique_ptr<biwa::window::Window>> window =
        biwa::window::Window::Open({.title = "test", .width = 320, .height = 180, .vulkan = false});
    ASSERT_TRUE(window) << window.error();
    std::atomic<std::uint32_t> told = 0;  // the low motor's strength above the high one's
    std::atomic<int> times = 0;
    SDL_VirtualJoystickDesc desc{};
    desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    desc.naxes = SDL_CONTROLLER_AXIS_MAX;
    desc.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
    std::pair to{&told, &times};
    desc.userdata = &to;
    desc.Rumble = [](void* user, Uint16 low, Uint16 high) {
        const auto [strength, calls] = *static_cast<decltype(to)*>(user);
        *strength = (std::uint32_t{low} << 16) | high;
        ++*calls;
        return 0;
    };
    const int pad = SDL_JoystickAttachVirtualEx(&desc);
    ASSERT_GE(pad, 0) << SDL_GetError();
    ASSERT_TRUE(WaitFor([&] { return (*window)->connected_pads().size() == 1; }));
    (*window)->SetRumble({{{.low = 1.0F, .high = 0.0F}}});
    EXPECT_TRUE(WaitFor([&] { return told == 0xFFFF'0000; }));
    (*window)->SetRumble({{{.low = 0.0F, .high = 0.01F}}});
    EXPECT_TRUE(WaitFor([&] { return (told >> 16) == 0 && told > 0x1800 && told < 0x2000; })) << told;
    // Another player's, which has no controller.
    (*window)->SetRumble({{{}, {.low = 1.0F}}});
    EXPECT_TRUE(WaitFor([&] { return told == 0; }));
    biwa::window::InputConfig config = (*window)->input_config();
    config.players[0].rumble = false;
    (*window)->SetInputConfig(config);
    const int before = times;
    (*window)->SetRumble({{{.low = 1.0F}}});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(times, before);
    config.players[0].rumble = true;
    (*window)->SetInputConfig(config);
    EXPECT_TRUE(WaitFor([&] { return told == 0xFFFF'0000; }));
    window->reset();
}

// The audio device on SDL's dummy driver, which plays nothing but takes what is queued at the
// device's pace.
TEST(AudioDeviceTest, QueuesWhatItIsGivenAndDropsWhatWouldWaitTooLong) {
    SDL_SetHint(SDL_HINT_AUDIODRIVER, "dummy");
    auto device = AudioDevice::Open();
    ASSERT_TRUE(device.has_value()) << device.error().message();
    const std::vector<std::int16_t> frame(std::size_t{240} * AudioDevice::kChannels, 1000);  // an audio frame
    (*device)->Queue(frame);
    EXPECT_LE((*device)->queued(), 240U);
    EXPECT_EQ((*device)->dropped(), 0U);
    // Five seconds' worth at once: the queue keeps at most kMaxQueued, the rest is dropped.
    for (int i = 0; i < 1000; ++i) {
        (*device)->Queue(frame);
        EXPECT_LE((*device)->queued(), AudioDevice::kMaxQueued);
    }
    EXPECT_GT((*device)->dropped(), 0U);
    EXPECT_EQ((*device)->dropped() % 240, 0U);  // whole frames
    device->reset();
    SDL_SetHint(SDL_HINT_AUDIODRIVER, nullptr);
}

TEST(AudioDeviceTest, SaysSoWhenThereIsNoOutput) {
    SDL_SetHint(SDL_HINT_AUDIODRIVER, "no such driver");
    const auto device = AudioDevice::Open();
    ASSERT_FALSE(device.has_value());
    EXPECT_EQ(device.error().code(), biwa::Errc::kUnsupported);
    SDL_SetHint(SDL_HINT_AUDIODRIVER, nullptr);
}

}  // namespace
