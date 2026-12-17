// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/core/json.h"

// The players' controllers as the host makes them: which of the console's controls each of the
// host's inputs (keys, mouse buttons, the mouse's movement, a game controller's buttons, sticks and
// triggers) works, for each of eight players, and the files that keep it
// (docs/design/08-audio-input-media.md, "Input"). Each player reads the keyboard or not, the mouse or
// not (one player at most), and a game controller or not. The mouse's movement is not bound: the
// player who reads the mouse always looks with it, as the right stick.

namespace biwa::window {

// A controller's state as the console's hid has it: HidNpadButton bits and the sticks' positions
// (-0x7FFF to 0x7FFF, up and right positive).
struct Pad {
    std::uint64_t buttons = 0;
    std::int32_t stick_l_x = 0;
    std::int32_t stick_l_y = 0;
    std::int32_t stick_r_x = 0;
    std::int32_t stick_r_y = 0;
    friend bool operator==(const Pad&, const Pad&) = default;
};

// HidNpadButton's bits.
namespace button {
inline constexpr std::uint64_t kA = 1U << 0;
inline constexpr std::uint64_t kB = 1U << 1;
inline constexpr std::uint64_t kX = 1U << 2;
inline constexpr std::uint64_t kY = 1U << 3;
inline constexpr std::uint64_t kStickL = 1U << 4;
inline constexpr std::uint64_t kStickR = 1U << 5;
inline constexpr std::uint64_t kL = 1U << 6;
inline constexpr std::uint64_t kR = 1U << 7;
inline constexpr std::uint64_t kZL = 1U << 8;
inline constexpr std::uint64_t kZR = 1U << 9;
inline constexpr std::uint64_t kPlus = 1U << 10;
inline constexpr std::uint64_t kMinus = 1U << 11;
inline constexpr std::uint64_t kLeft = 1U << 12;
inline constexpr std::uint64_t kUp = 1U << 13;
inline constexpr std::uint64_t kRight = 1U << 14;
inline constexpr std::uint64_t kDown = 1U << 15;
}  // namespace button

// The console's controls a player's inputs work: the Pro Controller's buttons, each stick's four
// directions, and the slow walk, which keeps the left stick to kSlowWalk of its range while held.
enum class Control : std::uint8_t {
    kA,
    kB,
    kX,
    kY,
    kL,
    kR,
    kZL,
    kZR,
    kPlus,
    kMinus,
    kStickL,  // the left stick's click
    kStickR,
    kDpadLeft,
    kDpadUp,
    kDpadRight,
    kDpadDown,
    kStickLLeft,
    kStickLUp,
    kStickLRight,
    kStickLDown,
    kStickRLeft,
    kStickRUp,
    kStickRRight,
    kStickRDown,
    kSlowWalk,
};
inline constexpr std::size_t kControlCount = 25;
inline constexpr std::array<Control, kControlCount> kControls = [] {
    std::array<Control, kControlCount> all{};
    for (std::size_t i = 0; i < kControlCount; ++i) {
        all.at(i) = static_cast<Control>(i);
    }
    return all;
}();

// Its name in the files ("A", "ZL", "DpadLeft", "LeftStickUp", "SlowWalk") and for people ("A",
// "ZL", "D-pad left", "Left stick up", "Slow walk").
std::string_view ControlName(Control control);
std::string_view ControlLabel(Control control);
std::optional<Control> ControlFromName(std::string_view name);
// The HidNpadButton bit it is, or 0 for the sticks' directions and the slow walk.
std::uint64_t ControlButton(Control control);

// A game controller's buttons and axes, as SDL's game controller mappings name them: the face
// buttons by position (South is the bottom one: B on the console's controllers, A on an Xbox
// controller, Cross on a PlayStation one).
inline constexpr std::size_t kPadButtonCount = 21;  // SDL_CONTROLLER_BUTTON_MAX
inline constexpr std::size_t kPadAxisCount = 6;     // SDL_CONTROLLER_AXIS_MAX
struct PadState {
    std::array<bool, kPadButtonCount> buttons{};
    std::array<std::int16_t, kPadAxisCount> axes{};  // sticks -0x8000 to 0x7FFF (down positive), triggers 0 to 0x7FFF
};

// One of the host's inputs a control can be bound to: a key (by its position: an SDL scancode), a
// mouse button (SDL's number: 1 left, 2 middle, 3 right, 4 and 5 the side buttons), a game
// controller's button (SDL_GameControllerButton), or one of its axes moved one way (the axis times
// two, plus one for its positive side).
struct Input {
    enum class Kind : std::uint8_t { kKey, kMouseButton, kPadButton, kPadAxis };
    Kind kind = Kind::kKey;
    std::uint16_t code = 0;
    friend bool operator==(const Input&, const Input&) = default;
};

// Its name in the files: "Key:<SDL's name for the key>" ("Key:W", "Key:Left Shift"),
// "Mouse:Left", "Mouse:Middle", "Mouse:Right", "Mouse:X1", "Mouse:X2", "Pad:South" (East, West, North, Back, Guide,
// Start, LeftStick, RightStick, LeftShoulder, RightShoulder, DpadUp, DpadDown, DpadLeft, DpadRight, Misc, Paddle1 to
// Paddle4, Touchpad), "Pad:LeftStickLeft" (Up, Right, Down; and the right stick's), "Pad:LeftTrigger",
// "Pad:RightTrigger". Errc::kInvalidArgument for anything else.
std::string InputName(const Input& input);
Result<Input> InputFromName(std::string_view name);
// For people: "W", "Left Shift", "Left click", "Pad South (B)", "Pad left stick up".
std::string InputLabel(const Input& input);
// Whether the keyboard makes it, or the mouse.
bool FromKeyboard(const Input& input);
bool FromMouse(const Input& input);

inline constexpr std::size_t kPlayerCount = 8;
// How fast the mouse must move for the right stick to reach its edge, in pixels a second, by default.
inline constexpr double kMouseFullSpeed = 800.0;
// How far a game controller's stick must move before it counts, of its range, by default.
inline constexpr double kStickDeadzone = 0.15;
// How far the left stick goes with the slow walk held, of its range.
inline constexpr double kSlowWalk = 0.4;

// A player's controller: what it reads (the keyboard, the mouse, a game controller, any of them)
// and which inputs work each control. Keys work only for a player who reads the keyboard, and mouse
// buttons and the mouse's movement only for the one who reads the mouse.
struct Player {
    // Which game controller: none; "auto", the first connected that no player before it has; or
    // one, by SDL's GUID for it (32 hexadecimal digits).
    std::string pad = "auto";
    bool keyboard = false;
    bool mouse = false;
    double mouse_speed = kMouseFullSpeed;
    double deadzone = kStickDeadzone;
    std::array<std::vector<Input>, kControlCount> bindings{};

    [[nodiscard]] std::span<const Input> inputs(Control control) const {
        return bindings.at(static_cast<std::size_t>(control));
    }
    std::vector<Input>& inputs(Control control) { return bindings.at(static_cast<std::size_t>(control)); }
    friend bool operator==(const Player&, const Player&) = default;
};

// Players 1 to 8.
struct InputConfig {
    std::array<Player, kPlayerCount> players{};
    friend bool operator==(const InputConfig&, const InputConfig&) = default;
};

// The defaults: player 1 the keyboard and mouse (WASD the left stick, Z the slow walk, E A, Shift B, Space X, left
// click Y, F and C the sticks' clicks, Q L, R R, middle click ZL, right click ZR, Tab +, T -, and 1, 2, 3, X the
// D-pad's left, up, right and down) and the first game controller; players 2 to 8 the next ones. A game controller's
// buttons by position: the bottom face button B, the right A, the left Y, the top X, the shoulders L and R, the
// triggers ZL and ZR, Start +, Back -.
Player DefaultPlayer(std::size_t index);  // index 0 is player 1
InputConfig DefaultInputConfig();
// A game controller's default bindings alone, and the keyboard and mouse's.
void BindPadDefaults(Player& player);
void BindKeyboardMouseDefaults(Player& player);

// The file's form: {"version": 1, "players": [{"player": 1, "pad": "auto", "keyboard": true,
// "mouse": true, "mouse_speed": 800, "deadzone": 0.15, "bindings": {"A": ["Key:E", "Pad:East"],
// ...}}, ...]}. Reading applies the players it lists on top of `base`, each field it has replacing
// the player's (and each control it binds, that control's inputs: [] unbinds it); a player it gives
// the mouse takes it from the others, and a file that gives it to two is wrong. Errc::kCorrupt
// names what it cannot read. Writing lists the players given (all of them, by default), every field
// whole.
Status ApplyInputConfig(const Json& json, InputConfig& base);
Json InputConfigJson(const InputConfig& config, std::span<const std::size_t> players = {});

// The global file: %APPDATA%\Biwa\input.json on Windows, $XDG_CONFIG_HOME/biwa/input.json (or
// ~/.config/biwa/input.json) elsewhere; none when the environment names no such folder.
std::optional<std::filesystem::path> GlobalInputConfigPath();
// The defaults, then the global file and the game's (each when it exists). Errc::kCorrupt names the
// file that is wrong.
Result<InputConfig> LoadInputConfig(const std::optional<std::filesystem::path>& global,
                                    const std::optional<std::filesystem::path>& game);
// Reads one file on top of `base`, or writes `config` whole (making its folder).
Result<InputConfig> ReadInputConfig(const std::filesystem::path& path, const InputConfig& base);
Status WriteInputConfig(const std::filesystem::path& path, const InputConfig& config);
// Writes the game's file: the players that differ from `global` (or removes the file when none do).
Status WriteGameInputConfig(const std::filesystem::path& path, const InputConfig& config, const InputConfig& global);

// Which game controller each player reads, of those connected (given by their GUIDs, in the order
// they were connected): first the players that name one take the first of that kind no one has,
// then the players on "auto" take the rest in order. -1 for none.
std::array<int, kPlayerCount> AssignPads(const InputConfig& config, std::span<const std::string> guids);

// The players (by index) other than `player` who would also take the input: it is bound in their map
// and they read where it comes from (the keyboard, the mouse, or the same game controller, given as
// AssignPads gives them; none for a game controller without them).
std::vector<std::size_t> PlayersAlsoUsing(const InputConfig& config, std::size_t player, const Input& input,
                                          const std::array<int, kPlayerCount>* pads = nullptr);

// What the host's input is for a player now: the keys held (SDL's keyboard state, indexed by
// scancode), the mouse buttons held (SDL's button mask) and the mouse's speed in pixels a second
// (right and down positive) while the window has the mouse, and the player's game controller; what
// the player does not read is left out by InputValue and MapInput.
struct HostInput {
    std::span<const std::uint8_t> keys{};
    std::uint32_t mouse_buttons = 0;
    double mouse_dx = 0.0;
    double mouse_dy = 0.0;
    const PadState* pad = nullptr;
};

// How far an input is held, from 0 to 1 (a key or button 0 or 1; a stick or trigger, how far past
// the deadzone).
double InputValue(const Input& input, const Player& player, const HostInput& host);
// The player's controller: each control held as far as the furthest of its inputs, a button
// pressed past half way; each stick from its four directions, and for the player who reads the
// mouse, the right stick also as far as the mouse's speed goes (its edge at mouse_speed), each kept
// within its circle.
Pad MapInput(const Player& player, const HostInput& host);

}  // namespace biwa::window
