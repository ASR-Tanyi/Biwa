// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The key map: the default bindings, the inputs' names, the files and how they stack, which game
// controller each player reads, and the controllers the inputs make.

#include "biwa/window/input.h"

#include <SDL.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <vector>

#include "biwa/core/file.h"
#include "biwa/core/json.h"
#include "support/temp_dir.h"

namespace {

using biwa::Errc;
using biwa::Json;
using biwa::window::Control;
using biwa::window::HostInput;
using biwa::window::Input;
using biwa::window::InputConfig;
using biwa::window::MapInput;
using biwa::window::Pad;
using biwa::window::PadState;
using biwa::window::Player;
namespace button = biwa::window::button;

std::array<std::uint8_t, SDL_NUM_SCANCODES> Keys(std::initializer_list<SDL_Scancode> held) {
    std::array<std::uint8_t, SDL_NUM_SCANCODES> keys{};
    for (const SDL_Scancode key : held) {
        keys.at(static_cast<std::size_t>(key)) = 1;
    }
    return keys;
}

const Player& KeyboardPlayer() {
    static const Player player = biwa::window::DefaultPlayer(0);
    return player;
}

TEST(MapInputTest, MapsKeysAndMouseButtonsToButtons) {
    EXPECT_EQ(MapInput(KeyboardPlayer(), {}), Pad{});
    const auto keys = Keys({SDL_SCANCODE_E, SDL_SCANCODE_LSHIFT, SDL_SCANCODE_SPACE, SDL_SCANCODE_F, SDL_SCANCODE_C,
                            SDL_SCANCODE_Q, SDL_SCANCODE_R, SDL_SCANCODE_TAB, SDL_SCANCODE_T, SDL_SCANCODE_1,
                            SDL_SCANCODE_2, SDL_SCANCODE_3, SDL_SCANCODE_X});
    const Pad pad = MapInput(KeyboardPlayer(),
                             {.keys = keys, .mouse_buttons = SDL_BUTTON_LMASK | SDL_BUTTON_MMASK | SDL_BUTTON_RMASK});
    EXPECT_EQ(pad.buttons, button::kA | button::kB | button::kX | button::kY | button::kStickL | button::kStickR |
                               button::kL | button::kR | button::kZL | button::kZR | button::kPlus | button::kMinus |
                               button::kLeft | button::kUp | button::kRight | button::kDown);
    EXPECT_EQ(MapInput(KeyboardPlayer(), {.keys = Keys({SDL_SCANCODE_RSHIFT})}).buttons, button::kB);
    EXPECT_EQ(MapInput(KeyboardPlayer(), {.mouse_buttons = SDL_BUTTON_RMASK}).buttons, button::kZR);
    EXPECT_EQ(pad.stick_l_x, 0);
}

TEST(MapInputTest, WalksWithWasdAndSlowlyWithZ) {
    Pad pad = MapInput(KeyboardPlayer(), {.keys = Keys({SDL_SCANCODE_W})});
    EXPECT_EQ(pad.stick_l_x, 0);
    EXPECT_EQ(pad.stick_l_y, 0x7FFF);
    pad = MapInput(KeyboardPlayer(), {.keys = Keys({SDL_SCANCODE_A})});
    EXPECT_EQ(pad.stick_l_x, -0x7FFF);
    pad = MapInput(KeyboardPlayer(), {.keys = Keys({SDL_SCANCODE_S, SDL_SCANCODE_D})});  // on the circle
    EXPECT_EQ(pad.stick_l_x, 23170);
    EXPECT_EQ(pad.stick_l_y, -23170);
    pad = MapInput(KeyboardPlayer(), {.keys = Keys({SDL_SCANCODE_W, SDL_SCANCODE_S})});  // cancelled out
    EXPECT_EQ(pad.stick_l_y, 0);
    pad = MapInput(KeyboardPlayer(), {.keys = Keys({SDL_SCANCODE_Z, SDL_SCANCODE_W})});
    EXPECT_EQ(pad.stick_l_y, 13107);  // 0.4 of the way
    EXPECT_EQ(pad.buttons, 0U);       // the slow walk is no button
}

TEST(MapInputTest, LooksWithTheMouseOnlyForAPlayerWhoReadsIt) {
    Pad pad = MapInput(KeyboardPlayer(), {.mouse_dx = 400.0, .mouse_dy = -200.0});  // right and up
    EXPECT_EQ(pad.stick_r_x, 16384);
    EXPECT_EQ(pad.stick_r_y, 8192);
    pad = MapInput(KeyboardPlayer(), {.mouse_dx = -5000.0, .mouse_dy = 0.0});  // past the edge: at it
    EXPECT_EQ(pad.stick_r_x, -0x7FFF);
    pad = MapInput(KeyboardPlayer(), {.mouse_dx = -5000.0, .mouse_dy = 5000.0});  // within the circle
    EXPECT_EQ(pad.stick_r_x, -23170);
    EXPECT_EQ(pad.stick_r_y, -23170);
    Player slower = KeyboardPlayer();
    slower.mouse_speed = 1600.0;
    EXPECT_EQ(MapInput(slower, {.mouse_dx = 400.0}).stick_r_x, 8192);
    // Neither the mouse nor the keys for a player who does not read them; a player who reads only
    // the keyboard has its keys, and neither the mouse's buttons nor its movement.
    Player pad_only = KeyboardPlayer();
    pad_only.keyboard = false;
    pad_only.mouse = false;
    const auto keys = Keys({SDL_SCANCODE_E, SDL_SCANCODE_W});
    const HostInput everything{.keys = keys, .mouse_buttons = SDL_BUTTON_LMASK, .mouse_dx = 400.0};
    EXPECT_EQ(MapInput(pad_only, everything), Pad{});
    Player keyboard_only = KeyboardPlayer();
    keyboard_only.mouse = false;
    EXPECT_EQ(MapInput(keyboard_only, everything), (Pad{.buttons = button::kA, .stick_l_y = 0x7FFF}));
    Player mouse_only = KeyboardPlayer();
    mouse_only.keyboard = false;
    EXPECT_EQ(MapInput(mouse_only, everything), (Pad{.buttons = button::kY, .stick_r_x = 16384}));
}

TEST(MapInputTest, ReadsAGameControllerByPositionWithItsDeadzone) {
    const Player player = biwa::window::DefaultPlayer(1);
    PadState state;
    state.buttons[SDL_CONTROLLER_BUTTON_A] = true;  // the bottom one
    state.buttons[SDL_CONTROLLER_BUTTON_B] = true;  // the right one
    state.buttons[SDL_CONTROLLER_BUTTON_START] = true;
    state.axes[SDL_CONTROLLER_AXIS_TRIGGERRIGHT] = 0x7FFF;
    state.axes[SDL_CONTROLLER_AXIS_TRIGGERLEFT] = 0x1000;  // not half way
    state.axes[SDL_CONTROLLER_AXIS_LEFTY] = -0x8000;       // up
    state.axes[SDL_CONTROLLER_AXIS_LEFTX] = 0x0800;        // inside the deadzone
    state.axes[SDL_CONTROLLER_AXIS_RIGHTX] = 0x4000;
    const Pad pad = MapInput(player, {.pad = &state});
    EXPECT_EQ(pad.buttons, button::kB | button::kA | button::kPlus | button::kZR);
    EXPECT_EQ(pad.stick_l_x, 0);
    EXPECT_EQ(pad.stick_l_y, 0x7FFF);
    // Half the range is (0.5 - 0.15) / 0.85 of it past the deadzone.
    EXPECT_EQ(pad.stick_r_x, 13493);
    EXPECT_EQ(MapInput(player, {}), Pad{});  // no controller
}

TEST(MapInputTest, TakesTheFurthestOfAControlsInputs) {
    Player player = KeyboardPlayer();
    player.inputs(Control::kStickLRight).push_back(Input{.kind = Input::Kind::kPadAxis, .code = 1});
    PadState state;
    state.axes[SDL_CONTROLLER_AXIS_LEFTX] = 0x7FFF;
    const auto keys = Keys({SDL_SCANCODE_D});
    EXPECT_EQ(MapInput(player, {.keys = keys, .pad = &state}).stick_l_x, 0x7FFF);  // not twice
    player.inputs(Control::kA).clear();                                            // unbound
    EXPECT_EQ(MapInput(player, {.keys = Keys({SDL_SCANCODE_E})}).buttons, 0U);
}

TEST(InputNameTest, NamesEveryInputAndReadsTheNamesBack) {
    std::vector<Input> all;
    for (std::uint16_t key = 1; key < SDL_NUM_SCANCODES; ++key) {
        const Input input{.kind = Input::Kind::kKey, .code = key};
        if (biwa::window::InputName(input) != "Key:") {  // SDL names it
            all.push_back(input);
        }
    }
    for (std::uint16_t number = 1; number <= 5; ++number) {
        all.push_back({.kind = Input::Kind::kMouseButton, .code = number});
    }
    for (std::uint16_t i = 0; i < biwa::window::kPadButtonCount; ++i) {
        all.push_back({.kind = Input::Kind::kPadButton, .code = i});
    }
    for (const int code : {0, 1, 2, 3, 4, 5, 6, 7, 9, 11}) {
        all.push_back({.kind = Input::Kind::kPadAxis, .code = static_cast<std::uint16_t>(code)});
    }
    for (const Input& input : all) {
        const std::string name = biwa::window::InputName(input);
        const biwa::Result<Input> back = biwa::window::InputFromName(name);
        ASSERT_TRUE(back) << name;
        // Some keys share a name (SDL's two "Keypad ..." and the like): the name reads back as one
        // that has it.
        EXPECT_EQ(biwa::window::InputName(*back), name);
        EXPECT_FALSE(biwa::window::InputLabel(input).empty()) << name;
    }
    EXPECT_EQ(biwa::window::InputName({.kind = Input::Kind::kKey, .code = SDL_SCANCODE_LSHIFT}), "Key:Left Shift");
    EXPECT_EQ(biwa::window::InputName({.kind = Input::Kind::kPadButton, .code = SDL_CONTROLLER_BUTTON_A}), "Pad:South");
    EXPECT_EQ(biwa::window::InputName({.kind = Input::Kind::kPadAxis, .code = 2}), "Pad:LeftStickUp");
    EXPECT_EQ(biwa::window::InputName({.kind = Input::Kind::kPadAxis, .code = 11}), "Pad:RightTrigger");
    for (const char* bad : {"Key:", "Key:Nonsense", "Mouse:MoveLeft", "Pad:Trigger", "Pad:", "W", ""}) {
        const biwa::Result<Input> input = biwa::window::InputFromName(bad);
        ASSERT_FALSE(input) << bad;
        EXPECT_EQ(input.error().code(), Errc::kInvalidArgument);
    }
    for (const Control control : biwa::window::kControls) {
        EXPECT_EQ(biwa::window::ControlFromName(biwa::window::ControlName(control)), control);
    }
    EXPECT_FALSE(biwa::window::ControlFromName("Home"));
}

TEST(InputConfigTest, WritesEverythingAndReadsItBack) {
    InputConfig config = biwa::window::DefaultInputConfig();
    config.players[2].pad = "030000005e0400008e02000000007200";
    config.players[2].deadzone = 0.25;
    config.players[2].rumble = false;
    config.players[3].keyboard = true;
    config.players[3].mouse_speed = 1200.0;
    config.players[0].mouse = false;  // player 4 reads the mouse
    config.players[3].mouse = true;
    config.players[0].inputs(Control::kA) = {Input{.kind = Input::Kind::kMouseButton, .code = 4}};
    config.players[0].inputs(Control::kSlowWalk).clear();
    const Json json = biwa::window::InputConfigJson(config);
    EXPECT_EQ(json["version"], 1);
    EXPECT_EQ(json["players"].size(), 8U);
    EXPECT_EQ(json["players"][0]["bindings"]["A"], Json::array({"Mouse:X1"}));
    EXPECT_EQ(json["players"][0]["bindings"]["SlowWalk"], Json::array());
    EXPECT_EQ(json["players"][0]["bindings"]["B"], Json::array({"Key:Left Shift", "Key:Right Shift", "Pad:South"}));
    InputConfig back = biwa::window::DefaultInputConfig();
    ASSERT_TRUE(biwa::window::ApplyInputConfig(json, back));
    EXPECT_EQ(back, config);
}

TEST(InputConfigTest, AppliesOnlyWhatAFileHas) {
    InputConfig config = biwa::window::DefaultInputConfig();
    const Json json = Json::parse(R"({"players": [{"player": 2, "keyboard": true,
                                                    "bindings": {"ZR": ["Key:K", "Key:K"], "A": []}}]})");
    ASSERT_TRUE(biwa::window::ApplyInputConfig(json, config));
    InputConfig expected = biwa::window::DefaultInputConfig();
    expected.players[1].keyboard = true;
    expected.players[1].inputs(Control::kZR) = {Input{.kind = Input::Kind::kKey, .code = SDL_SCANCODE_K}};
    expected.players[1].inputs(Control::kA).clear();
    EXPECT_EQ(config, expected);
}

TEST(InputConfigTest, GivesTheMouseToOnePlayer) {
    InputConfig config = biwa::window::DefaultInputConfig();
    ASSERT_TRUE(config.players[0].mouse);
    // A player a file gives the mouse takes it from player 1.
    ASSERT_TRUE(biwa::window::ApplyInputConfig(Json::parse(R"({"players": [{"player": 3, "mouse": true}]})"), config));
    EXPECT_FALSE(config.players[0].mouse);
    EXPECT_TRUE(config.players[2].mouse);
    EXPECT_TRUE(config.players[0].keyboard);  // the keyboard stays
    // A file that only takes it away leaves no one with it.
    ASSERT_TRUE(biwa::window::ApplyInputConfig(Json::parse(R"({"players": [{"player": 3, "mouse": false}]})"), config));
    for (const Player& player : config.players) {
        EXPECT_FALSE(player.mouse);
    }
}

TEST(InputConfigTest, FindsThePlayersWhoWouldAlsoTakeAnInput) {
    InputConfig config = biwa::window::DefaultInputConfig();
    const Input k{.kind = Input::Kind::kKey, .code = SDL_SCANCODE_K};
    const Input right_click{.kind = Input::Kind::kMouseButton, .code = SDL_BUTTON_RIGHT};
    const Input pad_a{.kind = Input::Kind::kPadButton, .code = SDL_CONTROLLER_BUTTON_A};
    config.players[1].keyboard = true;
    config.players[1].inputs(Control::kA).push_back(k);
    config.players[2].inputs(Control::kB).push_back(k);             // player 3 does not read the keyboard
    config.players[1].inputs(Control::kZR).push_back(right_click);  // player 2 does not read the mouse
    EXPECT_EQ(biwa::window::PlayersAlsoUsing(config, 0, k), std::vector<std::size_t>{1});
    EXPECT_EQ(biwa::window::PlayersAlsoUsing(config, 1, right_click), std::vector<std::size_t>{0});  // player 1's
    EXPECT_TRUE(biwa::window::PlayersAlsoUsing(config, 0, right_click).empty());
    // A game controller's button: only players on the same controller.
    const std::array<int, 8> pads = {0, 1, 0, -1, -1, -1, -1, -1};
    EXPECT_EQ(biwa::window::PlayersAlsoUsing(config, 0, pad_a, &pads), std::vector<std::size_t>{2});
    EXPECT_TRUE(biwa::window::PlayersAlsoUsing(config, 0, pad_a).empty());
}

TEST(InputConfigTest, SaysWhatItCannotRead) {
    const InputConfig defaults = biwa::window::DefaultInputConfig();
    for (const auto& [text, says] : std::initializer_list<std::pair<const char*, const char*>>{
             {"[]", "not a JSON object"},
             {R"({"version": 2})", "version 2"},
             {R"({"players": {}})", "\"players\" is not a list"},
             {R"({"players": [{"player": 9}]})", "from 1 to 8"},
             {R"({"players": [{}]})", "from 1 to 8"},
             {R"({"players": [{"player": 1, "pad": "mine"}]})", "player 1: \"pad\" is \"mine\""},
             {R"({"players": [{"player": 1, "keyboard": 1}]})", "player 1: \"keyboard\" is not"},
             {R"({"players": [{"player": 1, "mouse": "yes"}]})", "player 1: \"mouse\" is not"},
             {R"({"players": [{"player": 1, "keyboard_mouse": true}]})", "\"keyboard_mouse\" is no setting"},
             {R"({"players": [{"player": 2, "mouse": true}, {"player": 5, "mouse": true}]})",
              "players 2 and 5 both read the mouse"},
             {R"({"players": [{"player": 1, "mouse_speed": 0}]})", "player 1: \"mouse_speed\""},
             {R"({"players": [{"player": 1, "deadzone": 0.95}]})", "player 1: \"deadzone\""},
             {R"({"players": [{"player": 3, "bindings": {"Home": []}}]})", "player 3: \"Home\" is no control"},
             {R"({"players": [{"player": 3, "bindings": {"A": "Key:E"}}]})", "player 3: \"A\" is not a list"},
             {R"({"players": [{"player": 3, "bindings": {"A": ["Key:Nope"]}}]})", "\"Key:Nope\" is no input"},
             {R"({"players": [{"player": 3, "turbo": true}]})", "player 3: \"turbo\" is no setting"},
             {R"({"keys": {}})", "\"keys\" is no setting"},
         }) {
        InputConfig config = defaults;
        const biwa::Status status = biwa::window::ApplyInputConfig(Json::parse(text), config);
        ASSERT_FALSE(status) << text;
        EXPECT_EQ(status.error().code(), Errc::kCorrupt);
        EXPECT_NE(status.error().message().find(says), std::string::npos) << status.error().message();
        EXPECT_EQ(config, defaults) << text;  // nothing applied
    }
}

TEST(InputConfigTest, StacksTheGameFileOnTheGlobalOne) {
    biwa::test::TempDir dir;
    const std::filesystem::path global = dir.path() / "config" / "input.json";
    const std::filesystem::path game = dir.path() / "work" / "input.json";
    // Neither file: the defaults.
    biwa::Result<InputConfig> loaded = biwa::window::LoadInputConfig(global, game);
    ASSERT_TRUE(loaded) << loaded.error();
    EXPECT_EQ(*loaded, biwa::window::DefaultInputConfig());
    // The global file, written whole (its folder made).
    InputConfig everywhere = biwa::window::DefaultInputConfig();
    everywhere.players[0].inputs(Control::kA) = {Input{.kind = Input::Kind::kKey, .code = SDL_SCANCODE_J}};
    everywhere.players[1].keyboard = true;
    ASSERT_TRUE(biwa::window::WriteInputConfig(global, everywhere));
    // The game's: only the player that differs from the global one.
    InputConfig here = everywhere;
    here.players[0].inputs(Control::kB) = {Input{.kind = Input::Kind::kKey, .code = SDL_SCANCODE_K}};
    std::filesystem::create_directories(game.parent_path());
    ASSERT_TRUE(biwa::window::WriteGameInputConfig(game, here, everywhere));
    biwa::Result<Json> written = biwa::ReadJson(game);
    ASSERT_TRUE(written) << written.error();
    ASSERT_EQ((*written)["players"].size(), 1U);
    EXPECT_EQ((*written)["players"][0]["player"], 1);
    loaded = biwa::window::LoadInputConfig(global, game);
    ASSERT_TRUE(loaded) << loaded.error();
    EXPECT_EQ(*loaded, here);
    // A later change to the global file shows through for the players the game's file does not have.
    everywhere.players[1].mouse_speed = 500.0;
    ASSERT_TRUE(biwa::window::WriteInputConfig(global, everywhere));
    loaded = biwa::window::LoadInputConfig(global, game);
    ASSERT_TRUE(loaded) << loaded.error();
    EXPECT_EQ(loaded->players[1].mouse_speed, 500.0);
    // Nothing different: the game's file goes.
    ASSERT_TRUE(biwa::window::WriteGameInputConfig(game, everywhere, everywhere));
    EXPECT_FALSE(std::filesystem::exists(game));
    // A broken file is named.
    ASSERT_TRUE(biwa::WriteFileAtomic(game, std::as_bytes(std::span(std::string_view("{\"players\": 1}")))));
    loaded = biwa::window::LoadInputConfig(global, game);
    ASSERT_FALSE(loaded);
    EXPECT_EQ(loaded.error().code(), Errc::kCorrupt);
    EXPECT_NE(loaded.error().message().find("input.json"), std::string::npos);
}

TEST(AssignPadsTest, GivesNamedControllersFirstThenTheRestInOrder) {
    InputConfig config = biwa::window::DefaultInputConfig();  // everyone on "auto"
    const std::vector<std::string> guids = {"aa", "bb", "cc"};
    EXPECT_EQ(biwa::window::AssignPads(config, guids), (std::array<int, 8>{0, 1, 2, -1, -1, -1, -1, -1}));
    EXPECT_EQ(biwa::window::AssignPads(config, {}), (std::array<int, 8>{-1, -1, -1, -1, -1, -1, -1, -1}));
    config.players[0].pad = "none";
    config.players[3].pad = "BB";  // GUIDs in either case
    EXPECT_EQ(biwa::window::AssignPads(config, guids), (std::array<int, 8>{-1, 0, 2, 1, -1, -1, -1, -1}));
    config.players[4].pad = "dd";  // not connected: none
    EXPECT_EQ(biwa::window::AssignPads(config, guids)[4], -1);
}

}  // namespace
