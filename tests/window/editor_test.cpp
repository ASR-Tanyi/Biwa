// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The key-map editor: the controller's picture and its controls, the inputs a capture takes, binding,
// and the editor's window on SDL's offscreen video driver, drawn and driven through what its menus do.

#include "editor.h"

#include <SDL.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "biwa/core/json.h"
#include "biwa/window/input.h"
#include "support/temp_dir.h"

namespace {

using biwa::window::Control;
using biwa::window::Editor;
using biwa::window::Input;
using biwa::window::InputConfig;
using biwa::window::Player;

std::vector<Input> Inputs(const Player& player, Control control) {
    return {player.inputs(control).begin(), player.inputs(control).end()};
}

TEST(ControllerPictureTest, HasEveryControlOnceWithoutOverlaps) {
    const std::vector<biwa::window::Hotspot> hotspots = biwa::window::ControllerHotspots();
    std::set<Control> seen;
    for (const auto& spot : hotspots) {
        EXPECT_TRUE(seen.insert(spot.control).second) << biwa::window::ControlName(spot.control);
        EXPECT_LT(spot.bounds[0], spot.bounds[2]);
        EXPECT_LT(spot.bounds[1], spot.bounds[3]);
    }
    EXPECT_EQ(seen.size(), biwa::window::kControlCount);
    // A click finds one control: no two shapes share more than a few pixels.
    for (std::size_t i = 0; i < hotspots.size(); ++i) {
        for (std::size_t j = i + 1; j < hotspots.size(); ++j) {
            const auto& a = hotspots[i].bounds;
            const auto& b = hotspots[j].bounds;
            const float w = std::min(a[2], b[2]) - std::max(a[0], b[0]);
            const float h = std::min(a[3], b[3]) - std::max(a[1], b[1]);
            EXPECT_TRUE(w <= 0.0F || h <= 0.0F || w * h <= 9.0F)
                << biwa::window::ControlName(hotspots[i].control) << " and "
                << biwa::window::ControlName(hotspots[j].control);
        }
    }
}

TEST(CaptureTest, TakesKeysButtonsAndControllersButNotEscape) {
    SDL_Event key{};
    key.type = SDL_KEYDOWN;
    key.key.keysym.scancode = SDL_SCANCODE_J;
    EXPECT_EQ(biwa::window::CapturedInput(key), (Input{.kind = Input::Kind::kKey, .code = SDL_SCANCODE_J}));
    key.key.repeat = 1;
    EXPECT_FALSE(biwa::window::CapturedInput(key));
    key.key.repeat = 0;
    key.key.keysym.scancode = SDL_SCANCODE_ESCAPE;
    EXPECT_FALSE(biwa::window::CapturedInput(key));
    SDL_Event mouse{};
    mouse.type = SDL_MOUSEBUTTONDOWN;
    mouse.button.button = SDL_BUTTON_X1;
    EXPECT_EQ(biwa::window::CapturedInput(mouse), (Input{.kind = Input::Kind::kMouseButton, .code = 4}));
    SDL_Event pad{};
    pad.type = SDL_CONTROLLERBUTTONDOWN;
    pad.cbutton.button = SDL_CONTROLLER_BUTTON_LEFTSHOULDER;
    EXPECT_EQ(biwa::window::CapturedInput(pad),
              (Input{.kind = Input::Kind::kPadButton, .code = SDL_CONTROLLER_BUTTON_LEFTSHOULDER}));
    SDL_Event axis{};
    axis.type = SDL_CONTROLLERAXISMOTION;
    axis.caxis.axis = SDL_CONTROLLER_AXIS_LEFTY;
    axis.caxis.value = -0x4000;  // half way: not yet
    EXPECT_FALSE(biwa::window::CapturedInput(axis));
    axis.caxis.value = -0x6000;  // up
    EXPECT_EQ(biwa::window::CapturedInput(axis), (Input{.kind = Input::Kind::kPadAxis, .code = 2}));
    axis.caxis.axis = SDL_CONTROLLER_AXIS_TRIGGERRIGHT;
    EXPECT_FALSE(biwa::window::CapturedInput(axis));  // a trigger has no negative side
    axis.caxis.value = 0x7FFF;
    EXPECT_EQ(biwa::window::CapturedInput(axis), (Input{.kind = Input::Kind::kPadAxis, .code = 11}));
    SDL_Event motion{};
    motion.type = SDL_MOUSEMOTION;
    EXPECT_FALSE(biwa::window::CapturedInput(motion));
}

TEST(BindTest, AddsReplacesAndNeverBindsTwice) {
    Player player = biwa::window::DefaultPlayer(0);
    const Input j{.kind = Input::Kind::kKey, .code = SDL_SCANCODE_J};
    const Input e{.kind = Input::Kind::kKey, .code = SDL_SCANCODE_E};
    biwa::window::Bind(player, Control::kA, j, std::nullopt);
    ASSERT_EQ(player.inputs(Control::kA).size(), 3U);  // E, the pad's right button, J
    EXPECT_EQ(player.inputs(Control::kA)[2], j);
    biwa::window::Bind(player, Control::kA, j, std::nullopt);  // again: once
    EXPECT_EQ(player.inputs(Control::kA).size(), 3U);
    biwa::window::Bind(player, Control::kA, j, 0);  // E becomes J, which is there already
    EXPECT_EQ(player.inputs(Control::kA).size(), 2U);
    EXPECT_EQ(player.inputs(Control::kA)[0], j);
    EXPECT_TRUE(biwa::window::AlsoBound(player, Control::kA, j).empty());
    biwa::window::Bind(player, Control::kB, e, std::nullopt);
    biwa::window::Bind(player, Control::kX, e, std::nullopt);
    EXPECT_EQ(biwa::window::AlsoBound(player, Control::kB, e), std::vector<Control>{Control::kX});
}

class EditorTest : public ::testing::Test {
   protected:
    void SetUp() override {
        SDL_SetHint(SDL_HINT_VIDEODRIVER, "offscreen");
        ASSERT_EQ(SDL_InitSubSystem(SDL_INIT_VIDEO), 0) << SDL_GetError();
        files_ = {.global = global_, .game = game_};
        std::filesystem::create_directories(dir_.path() / "work");
    }
    void TearDown() override { SDL_QuitSubSystem(SDL_INIT_VIDEO); }

    biwa::test::TempDir dir_;
    std::filesystem::path global_ = dir_.path() / "config" / "input.json";
    std::filesystem::path game_ = dir_.path() / "work" / "input.json";
    biwa::window::InputFiles files_;
};

TEST_F(EditorTest, BindsWhatIsPressedAndSavesForTheGameOrEveryGame) {
    biwa::Result<std::unique_ptr<Editor>> opened = Editor::Open(files_, biwa::window::DefaultInputConfig());
    ASSERT_TRUE(opened) << opened.error();
    Editor& editor = **opened;
    editor.Draw(nullptr);
    EXPECT_FALSE(editor.TakeChange());
    // Player 2's A: a key pressed in the editor's window.
    editor.SelectPlayer(1);
    editor.StartCapture(Control::kA, std::nullopt);
    EXPECT_TRUE(editor.capturing());
    editor.Draw(nullptr);
    SDL_Event key{};
    key.type = SDL_KEYDOWN;
    key.key.windowID = editor.window_id();
    key.key.keysym.scancode = SDL_SCANCODE_J;
    editor.Handle(key);
    EXPECT_FALSE(editor.capturing());
    const Input j{.kind = Input::Kind::kKey, .code = SDL_SCANCODE_J};
    EXPECT_EQ(editor.config().players[1].inputs(Control::kA).back(), j);
    EXPECT_NE(editor.message().find("does not read the keyboard"), std::string::npos) << editor.message();
    EXPECT_EQ(editor.TakeChange(), std::optional(editor.config()));
    EXPECT_FALSE(editor.TakeChange());
    // A key in another window is not the capture's; Escape cancels it; a controller's button anywhere is.
    editor.StartCapture(Control::kB, 0);
    key.key.windowID = editor.window_id() + 100;
    editor.Handle(key);
    EXPECT_TRUE(editor.capturing());
    key.key.windowID = editor.window_id();
    key.key.keysym.scancode = SDL_SCANCODE_ESCAPE;
    editor.Handle(key);
    EXPECT_FALSE(editor.capturing());
    editor.StartCapture(Control::kB, 0);
    SDL_Event pad{};
    pad.type = SDL_CONTROLLERBUTTONDOWN;
    pad.cbutton.button = SDL_CONTROLLER_BUTTON_Y;
    editor.Handle(pad);
    EXPECT_EQ(Inputs(editor.config().players[1], Control::kB),
              (std::vector<Input>{{.kind = Input::Kind::kPadButton, .code = SDL_CONTROLLER_BUTTON_Y}}));
    editor.Remove(Control::kB, 0);
    EXPECT_TRUE(editor.config().players[1].inputs(Control::kB).empty());
    editor.Draw(nullptr);

    // For this game: only player 2, on the defaults (there is no global file).
    editor.SaveGame();
    biwa::Result<biwa::Json> game = biwa::ReadJson(game_);
    ASSERT_TRUE(game) << game.error() << editor.message();
    ASSERT_EQ((*game)["players"].size(), 1U);
    EXPECT_EQ((*game)["players"][0]["player"], 2);
    EXPECT_EQ((*game)["players"][0]["bindings"]["B"], biwa::Json::array());
    biwa::Result<InputConfig> loaded = biwa::window::LoadInputConfig(files_.global, files_.game);
    ASSERT_TRUE(loaded) << loaded.error();
    EXPECT_EQ(*loaded, editor.config());
    // For every game: the global file has it all, and the game's has nothing of its own left.
    editor.SaveGlobal();
    EXPECT_TRUE(std::filesystem::exists(global_)) << editor.message();
    EXPECT_FALSE(std::filesystem::exists(game_)) << editor.message();
    loaded = biwa::window::LoadInputConfig(files_.global, std::nullopt);
    ASSERT_TRUE(loaded) << loaded.error();
    EXPECT_EQ(*loaded, editor.config());
}

TEST_F(EditorTest, GivesTheMouseToOnePlayerAndSaysWhoElseUsesAKey) {
    biwa::Result<std::unique_ptr<Editor>> opened = Editor::Open(files_, biwa::window::DefaultInputConfig());
    ASSERT_TRUE(opened) << opened.error();
    Editor& editor = **opened;
    // Player 2 reads the keyboard only: player 1 keeps the mouse.
    editor.SelectPlayer(1);
    editor.SetDevices(true, false);
    EXPECT_TRUE(editor.config().players[1].keyboard);
    EXPECT_TRUE(editor.config().players[0].mouse);
    // A key player 1 has (E, for A): the editor says so.
    editor.StartCapture(Control::kX, std::nullopt);
    SDL_Event key{};
    key.type = SDL_KEYDOWN;
    key.key.windowID = editor.window_id();
    key.key.keysym.scancode = SDL_SCANCODE_E;
    editor.Handle(key);
    EXPECT_NE(editor.message().find("Player 1 also uses it, for A."), std::string::npos) << editor.message();
    // Player 2 takes the mouse.
    editor.SetDevices(true, true);
    EXPECT_TRUE(editor.config().players[1].mouse);
    EXPECT_FALSE(editor.config().players[0].mouse);
    EXPECT_TRUE(editor.config().players[0].keyboard);
    EXPECT_NE(editor.message().find("Player 1 no longer reads the mouse"), std::string::npos) << editor.message();
    editor.Draw(nullptr);
    // Saved and read back: still one.
    editor.SaveGame();
    biwa::Result<InputConfig> loaded = biwa::window::LoadInputConfig(global_, game_);
    ASSERT_TRUE(loaded) << loaded.error();
    EXPECT_EQ(*loaded, editor.config());
}

TEST_F(EditorTest, LoadsAndSavesAnyFileAndReverts) {
    biwa::Result<std::unique_ptr<Editor>> opened = Editor::Open(files_, biwa::window::DefaultInputConfig());
    ASSERT_TRUE(opened) << opened.error();
    Editor& editor = **opened;
    editor.Remove(Control::kA, 0);
    const std::filesystem::path other = dir_.path() / "elsewhere.json";
    editor.SaveFile(other);
    ASSERT_TRUE(std::filesystem::exists(other)) << editor.message();
    editor.Revert();
    EXPECT_EQ(editor.config(), biwa::window::DefaultInputConfig());
    editor.LoadFile(other);
    EXPECT_EQ(editor.config().players[0].inputs(Control::kA).size(), 1U);
    EXPECT_TRUE(editor.TakeChange());
    editor.LoadFile(dir_.path() / "missing.json");
    EXPECT_NE(editor.message().find("missing.json"), std::string::npos) << editor.message();
    // Closing its window closes it.
    SDL_Event close{};
    close.type = SDL_WINDOWEVENT;
    close.window.windowID = editor.window_id();
    close.window.event = SDL_WINDOWEVENT_CLOSE;
    editor.Handle(close);
    EXPECT_TRUE(editor.closed());
}

}  // namespace
