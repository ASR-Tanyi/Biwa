// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/window/input.h"

#include <SDL.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "biwa/core/file.h"

namespace biwa::window {

static_assert(kPadButtonCount == SDL_CONTROLLER_BUTTON_MAX);
static_assert(kPadAxisCount == SDL_CONTROLLER_AXIS_MAX);

namespace {

constexpr double kStickEdge = 0x7FFF;

struct ControlInfo {
    std::string_view name;
    std::string_view label;
    std::uint64_t bit;
};
constexpr std::array<ControlInfo, kControlCount> kControlInfo = {{
    {"A", "A", button::kA},
    {"B", "B", button::kB},
    {"X", "X", button::kX},
    {"Y", "Y", button::kY},
    {"L", "L", button::kL},
    {"R", "R", button::kR},
    {"ZL", "ZL", button::kZL},
    {"ZR", "ZR", button::kZR},
    {"Plus", "+", button::kPlus},
    {"Minus", "-", button::kMinus},
    {"LeftStickPress", "Left stick press", button::kStickL},
    {"RightStickPress", "Right stick press", button::kStickR},
    {"DpadLeft", "D-pad left", button::kLeft},
    {"DpadUp", "D-pad up", button::kUp},
    {"DpadRight", "D-pad right", button::kRight},
    {"DpadDown", "D-pad down", button::kDown},
    {"LeftStickLeft", "Left stick left", 0},
    {"LeftStickUp", "Left stick up", 0},
    {"LeftStickRight", "Left stick right", 0},
    {"LeftStickDown", "Left stick down", 0},
    {"RightStickLeft", "Right stick left", 0},
    {"RightStickUp", "Right stick up", 0},
    {"RightStickRight", "Right stick right", 0},
    {"RightStickDown", "Right stick down", 0},
    {"SlowWalk", "Slow walk", 0},
}};

// By SDL's number less one.
constexpr std::array<std::string_view, 5> kMouseButtonNames = {"Left", "Middle", "Right", "X1", "X2"};
constexpr std::array<std::string_view, 5> kMouseButtonLabels = {"Left click", "Middle click", "Right click",
                                                                "Mouse back", "Mouse forward"};
// By SDL_GameControllerButton.
constexpr std::array<std::string_view, kPadButtonCount> kPadButtonNames = {
    "South",     "East",       "West",         "North",         "Back",    "Guide",    "Start",
    "LeftStick", "RightStick", "LeftShoulder", "RightShoulder", "DpadUp",  "DpadDown", "DpadLeft",
    "DpadRight", "Misc",       "Paddle1",      "Paddle2",       "Paddle3", "Paddle4",  "Touchpad"};
constexpr std::array<std::string_view, kPadButtonCount> kPadButtonLabels = {
    "Pad bottom button",  "Pad right button", "Pad left button",      "Pad top button",        "Pad Back",
    "Pad Guide",          "Pad Start",        "Pad left stick press", "Pad right stick press", "Pad left shoulder",
    "Pad right shoulder", "Pad D-pad up",     "Pad D-pad down",       "Pad D-pad left",        "Pad D-pad right",
    "Pad Misc",           "Pad paddle 1",     "Pad paddle 2",         "Pad paddle 3",          "Pad paddle 4",
    "Pad touchpad"};
// By axis times two plus one for the positive side; empty for a trigger's negative side, which it
// does not have.
constexpr std::array<std::string_view, kPadAxisCount * 2> kPadAxisNames = {"LeftStickLeft",
                                                                           "LeftStickRight",
                                                                           "LeftStickUp",
                                                                           "LeftStickDown",
                                                                           "RightStickLeft",
                                                                           "RightStickRight",
                                                                           "RightStickUp",
                                                                           "RightStickDown",
                                                                           "",
                                                                           "LeftTrigger",
                                                                           "",
                                                                           "RightTrigger"};
constexpr std::array<std::string_view, kPadAxisCount * 2> kPadAxisLabels = {"Pad left stick left",
                                                                            "Pad left stick right",
                                                                            "Pad left stick up",
                                                                            "Pad left stick down",
                                                                            "Pad right stick left",
                                                                            "Pad right stick right",
                                                                            "Pad right stick up",
                                                                            "Pad right stick down",
                                                                            "",
                                                                            "Pad left trigger",
                                                                            "",
                                                                            "Pad right trigger"};

constexpr std::string_view kKeyPrefix = "Key:";
constexpr std::string_view kMousePrefix = "Mouse:";
constexpr std::string_view kPadPrefix = "Pad:";

Input Key(SDL_Scancode key) { return {.kind = Input::Kind::kKey, .code = static_cast<std::uint16_t>(key)}; }
Input Mouse(std::uint8_t number) { return {.kind = Input::Kind::kMouseButton, .code = number}; }
Input PadButton(SDL_GameControllerButton pad_button) {
    return {.kind = Input::Kind::kPadButton, .code = static_cast<std::uint16_t>(pad_button)};
}
Input PadAxis(SDL_GameControllerAxis axis, bool positive) {
    return {.kind = Input::Kind::kPadAxis, .code = static_cast<std::uint16_t>((axis * 2) + (positive ? 1 : 0))};
}

std::int32_t Stick(double value) {
    return static_cast<std::int32_t>(std::lround(std::clamp(value, -1.0, 1.0) * kStickEdge));
}

// Keeps (x, y) within the unit circle.
void ToCircle(double& x, double& y) {
    const double length = std::hypot(x, y);
    if (length > 1.0) {
        x /= length;
        y /= length;
    }
}

std::optional<std::size_t> IndexOf(std::span<const std::string_view> names, std::string_view name) {
    const auto it = std::ranges::find(names, name);
    if (name.empty() || it == names.end()) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(it - names.begin());
}

bool IsGuid(std::string_view text) {
    constexpr std::size_t kGuidDigits = 32;
    return text.size() == kGuidDigits && std::ranges::all_of(text, [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
           });
}

std::filesystem::path PathFromUtf8(std::string_view text) { return {std::u8string(text.begin(), text.end())}; }

std::string PathText(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

// Applies one player's entry, whose fields have been checked to be there with the right types.
Status ApplyPlayer(const Json& entry, Player& player, std::string_view where) {
    for (const auto& [key, value] : entry.items()) {
        if (key == "player") {
            continue;
        }
        if (key == "pad") {
            if (!value.is_string()) {
                return Failf(Errc::kCorrupt, "{}: \"pad\" is not a string", where);
            }
            const auto& pad = value.get_ref<const std::string&>();
            if (pad != "none" && pad != "auto" && !IsGuid(pad)) {
                return Failf(Errc::kCorrupt, "{}: \"pad\" is \"{}\", not \"none\", \"auto\" or a controller's GUID",
                             where, pad);
            }
            player.pad = pad;
        } else if (key == "keyboard" || key == "mouse") {
            if (!value.is_boolean()) {
                return Failf(Errc::kCorrupt, "{}: \"{}\" is not true or false", where, key);
            }
            (key == "keyboard" ? player.keyboard : player.mouse) = value.get<bool>();
        } else if (key == "mouse_speed") {
            if (!value.is_number() || value.get<double>() <= 0.0) {
                return Failf(Errc::kCorrupt, "{}: \"mouse_speed\" is not a number of pixels a second", where);
            }
            player.mouse_speed = value.get<double>();
        } else if (key == "deadzone") {
            constexpr double kMaxDeadzone = 0.9;
            if (!value.is_number() || value.get<double>() < 0.0 || value.get<double>() > kMaxDeadzone) {
                return Failf(Errc::kCorrupt, "{}: \"deadzone\" is not a number from 0 to 0.9", where);
            }
            player.deadzone = value.get<double>();
        } else if (key == "bindings") {
            if (!value.is_object()) {
                return Failf(Errc::kCorrupt, "{}: \"bindings\" is not an object", where);
            }
            for (const auto& [name, inputs] : value.items()) {
                const std::optional<Control> control = ControlFromName(name);
                if (!control) {
                    return Failf(Errc::kCorrupt, "{}: \"{}\" is no control", where, name);
                }
                if (!inputs.is_array()) {
                    return Failf(Errc::kCorrupt, "{}: \"{}\" is not a list of inputs", where, name);
                }
                std::vector<Input> bound;
                for (const Json& input : inputs) {
                    if (!input.is_string()) {
                        return Failf(Errc::kCorrupt, "{}: \"{}\" has an input that is not a string", where, name);
                    }
                    Result<Input> parsed = InputFromName(input.get_ref<const std::string&>());
                    if (!parsed) {
                        return Failf(Errc::kCorrupt, "{}: \"{}\": {}", where, name, parsed.error().message());
                    }
                    if (std::ranges::find(bound, *parsed) == bound.end()) {
                        bound.push_back(*parsed);
                    }
                }
                player.inputs(*control) = std::move(bound);
            }
        } else {
            return Failf(Errc::kCorrupt, "{}: \"{}\" is no setting", where, key);
        }
    }
    return {};
}

}  // namespace

std::string_view ControlName(Control control) { return kControlInfo.at(static_cast<std::size_t>(control)).name; }
std::string_view ControlLabel(Control control) { return kControlInfo.at(static_cast<std::size_t>(control)).label; }
std::uint64_t ControlButton(Control control) { return kControlInfo.at(static_cast<std::size_t>(control)).bit; }

std::optional<Control> ControlFromName(std::string_view name) {
    for (std::size_t i = 0; i < kControlCount; ++i) {
        if (kControlInfo.at(i).name == name) {
            return static_cast<Control>(i);
        }
    }
    return std::nullopt;
}

std::string InputName(const Input& input) {
    switch (input.kind) {
        case Input::Kind::kKey:
            return std::format("{}{}", kKeyPrefix, SDL_GetScancodeName(static_cast<SDL_Scancode>(input.code)));
        case Input::Kind::kMouseButton:
            return std::format("{}{}", kMousePrefix, kMouseButtonNames.at(input.code - 1U));
        case Input::Kind::kPadButton:
            return std::format("{}{}", kPadPrefix, kPadButtonNames.at(input.code));
        case Input::Kind::kPadAxis:
            return std::format("{}{}", kPadPrefix, kPadAxisNames.at(input.code));
    }
    return {};
}

Result<Input> InputFromName(std::string_view name) {
    if (name.starts_with(kKeyPrefix)) {
        const std::string key(name.substr(kKeyPrefix.size()));
        const SDL_Scancode code = key.empty() ? SDL_SCANCODE_UNKNOWN : SDL_GetScancodeFromName(key.c_str());
        if (code != SDL_SCANCODE_UNKNOWN) {
            return Key(code);
        }
    } else if (name.starts_with(kMousePrefix)) {
        if (const auto index = IndexOf(kMouseButtonNames, name.substr(kMousePrefix.size()))) {
            return Mouse(static_cast<std::uint8_t>(*index + 1));
        }
    } else if (name.starts_with(kPadPrefix)) {
        const std::string_view rest = name.substr(kPadPrefix.size());
        if (const auto index = IndexOf(kPadButtonNames, rest)) {
            return Input{.kind = Input::Kind::kPadButton, .code = static_cast<std::uint16_t>(*index)};
        }
        if (const auto index = IndexOf(kPadAxisNames, rest)) {
            return Input{.kind = Input::Kind::kPadAxis, .code = static_cast<std::uint16_t>(*index)};
        }
    }
    return Failf(Errc::kInvalidArgument, "\"{}\" is no input", name);
}

std::string InputLabel(const Input& input) {
    switch (input.kind) {
        case Input::Kind::kKey:
            return SDL_GetScancodeName(static_cast<SDL_Scancode>(input.code));
        case Input::Kind::kMouseButton:
            return std::string(kMouseButtonLabels.at(input.code - 1U));
        case Input::Kind::kPadButton:
            return std::string(kPadButtonLabels.at(input.code));
        case Input::Kind::kPadAxis:
            return std::string(kPadAxisLabels.at(input.code));
    }
    return {};
}

bool FromKeyboard(const Input& input) { return input.kind == Input::Kind::kKey; }
bool FromMouse(const Input& input) { return input.kind == Input::Kind::kMouseButton; }

std::vector<std::size_t> PlayersAlsoUsing(const InputConfig& config, std::size_t player, const Input& input,
                                          const std::array<int, kPlayerCount>* pads) {
    std::vector<std::size_t> also;
    for (std::size_t other = 0; other < kPlayerCount; ++other) {
        const Player& them = config.players.at(other);
        bool reads = false;
        if (FromKeyboard(input)) {
            reads = them.keyboard;
        } else if (FromMouse(input)) {
            reads = them.mouse;
        } else {
            reads = pads != nullptr && pads->at(other) >= 0 && pads->at(other) == pads->at(player);
        }
        if (other == player || !reads) {
            continue;
        }
        const bool bound = std::ranges::any_of(kControls, [&](Control control) {
            return std::ranges::find(them.inputs(control), input) != them.inputs(control).end();
        });
        if (bound) {
            also.push_back(other);
        }
    }
    return also;
}

void BindKeyboardMouseDefaults(Player& player) {
    const auto bind = [&](Control control, Input input) {
        std::vector<Input>& inputs = player.inputs(control);
        if (std::ranges::find(inputs, input) == inputs.end()) {
            inputs.push_back(input);
        }
    };
    bind(Control::kA, Key(SDL_SCANCODE_E));
    bind(Control::kB, Key(SDL_SCANCODE_LSHIFT));
    bind(Control::kB, Key(SDL_SCANCODE_RSHIFT));
    bind(Control::kX, Key(SDL_SCANCODE_SPACE));
    bind(Control::kY, Mouse(SDL_BUTTON_LEFT));
    bind(Control::kL, Key(SDL_SCANCODE_Q));
    bind(Control::kR, Key(SDL_SCANCODE_R));
    bind(Control::kZL, Mouse(SDL_BUTTON_MIDDLE));
    bind(Control::kZR, Mouse(SDL_BUTTON_RIGHT));
    bind(Control::kPlus, Key(SDL_SCANCODE_TAB));
    bind(Control::kMinus, Key(SDL_SCANCODE_T));
    bind(Control::kStickL, Key(SDL_SCANCODE_F));
    bind(Control::kStickR, Key(SDL_SCANCODE_C));
    bind(Control::kDpadLeft, Key(SDL_SCANCODE_1));
    bind(Control::kDpadUp, Key(SDL_SCANCODE_2));
    bind(Control::kDpadRight, Key(SDL_SCANCODE_3));
    bind(Control::kDpadDown, Key(SDL_SCANCODE_X));
    bind(Control::kStickLLeft, Key(SDL_SCANCODE_A));
    bind(Control::kStickLUp, Key(SDL_SCANCODE_W));
    bind(Control::kStickLRight, Key(SDL_SCANCODE_D));
    bind(Control::kStickLDown, Key(SDL_SCANCODE_S));
    bind(Control::kSlowWalk, Key(SDL_SCANCODE_Z));
}

void BindPadDefaults(Player& player) {
    const auto bind = [&](Control control, Input input) {
        std::vector<Input>& inputs = player.inputs(control);
        if (std::ranges::find(inputs, input) == inputs.end()) {
            inputs.push_back(input);
        }
    };
    bind(Control::kA, PadButton(SDL_CONTROLLER_BUTTON_B));  // the right one, by position
    bind(Control::kB, PadButton(SDL_CONTROLLER_BUTTON_A));  // the bottom one
    bind(Control::kX, PadButton(SDL_CONTROLLER_BUTTON_Y));  // the top one
    bind(Control::kY, PadButton(SDL_CONTROLLER_BUTTON_X));  // the left one
    bind(Control::kL, PadButton(SDL_CONTROLLER_BUTTON_LEFTSHOULDER));
    bind(Control::kR, PadButton(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER));
    bind(Control::kZL, PadAxis(SDL_CONTROLLER_AXIS_TRIGGERLEFT, true));
    bind(Control::kZR, PadAxis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT, true));
    bind(Control::kPlus, PadButton(SDL_CONTROLLER_BUTTON_START));
    bind(Control::kMinus, PadButton(SDL_CONTROLLER_BUTTON_BACK));
    bind(Control::kStickL, PadButton(SDL_CONTROLLER_BUTTON_LEFTSTICK));
    bind(Control::kStickR, PadButton(SDL_CONTROLLER_BUTTON_RIGHTSTICK));
    bind(Control::kDpadLeft, PadButton(SDL_CONTROLLER_BUTTON_DPAD_LEFT));
    bind(Control::kDpadUp, PadButton(SDL_CONTROLLER_BUTTON_DPAD_UP));
    bind(Control::kDpadRight, PadButton(SDL_CONTROLLER_BUTTON_DPAD_RIGHT));
    bind(Control::kDpadDown, PadButton(SDL_CONTROLLER_BUTTON_DPAD_DOWN));
    bind(Control::kStickLLeft, PadAxis(SDL_CONTROLLER_AXIS_LEFTX, false));
    bind(Control::kStickLUp, PadAxis(SDL_CONTROLLER_AXIS_LEFTY, false));
    bind(Control::kStickLRight, PadAxis(SDL_CONTROLLER_AXIS_LEFTX, true));
    bind(Control::kStickLDown, PadAxis(SDL_CONTROLLER_AXIS_LEFTY, true));
    bind(Control::kStickRLeft, PadAxis(SDL_CONTROLLER_AXIS_RIGHTX, false));
    bind(Control::kStickRUp, PadAxis(SDL_CONTROLLER_AXIS_RIGHTY, false));
    bind(Control::kStickRRight, PadAxis(SDL_CONTROLLER_AXIS_RIGHTX, true));
    bind(Control::kStickRDown, PadAxis(SDL_CONTROLLER_AXIS_RIGHTY, true));
}

Player DefaultPlayer(std::size_t index) {
    Player player;
    if (index == 0) {
        player.keyboard = true;
        player.mouse = true;
        BindKeyboardMouseDefaults(player);
    }
    BindPadDefaults(player);
    return player;
}

InputConfig DefaultInputConfig() {
    InputConfig config;
    for (std::size_t i = 0; i < kPlayerCount; ++i) {
        config.players.at(i) = DefaultPlayer(i);
    }
    return config;
}

Status ApplyInputConfig(const Json& json, InputConfig& base) {
    if (!json.is_object()) {
        return Fail(Errc::kCorrupt, "not a JSON object");
    }
    if (const auto version = json.find("version"); version != json.end() && *version != 1) {
        return Failf(Errc::kCorrupt, "version {}, not 1", version->dump());
    }
    InputConfig config = base;
    if (const auto players = json.find("players"); players != json.end()) {
        if (!players->is_array()) {
            return Fail(Errc::kCorrupt, "\"players\" is not a list");
        }
        std::optional<std::size_t> takes_mouse;  // the player this file gives the mouse
        for (const Json& entry : *players) {
            const auto number = entry.is_object() ? entry.find("player") : entry.end();
            if (number == entry.end() || !number->is_number_integer() || number->get<std::int64_t>() < 1 ||
                number->get<std::int64_t>() > static_cast<std::int64_t>(kPlayerCount)) {
                return Fail(Errc::kCorrupt, "a player has no \"player\" number from 1 to 8");
            }
            const auto index = static_cast<std::size_t>(number->get<std::int64_t>() - 1);
            BIWA_RETURN_IF_ERROR(ApplyPlayer(entry, config.players.at(index), std::format("player {}", index + 1)));
            if (const auto mouse = entry.find("mouse"); mouse != entry.end() && *mouse == true) {
                if (takes_mouse && *takes_mouse != index) {
                    return Failf(Errc::kCorrupt, "players {} and {} both read the mouse; only one can",
                                 *takes_mouse + 1, index + 1);
                }
                takes_mouse = index;
            }
        }
        for (std::size_t i = 0; takes_mouse && i < kPlayerCount; ++i) {
            config.players.at(i).mouse = i == *takes_mouse;
        }
    }
    for (const auto& [key, value] : json.items()) {
        if (key != "version" && key != "players") {
            return Failf(Errc::kCorrupt, "\"{}\" is no setting", key);
        }
    }
    base = std::move(config);
    return {};
}

Json InputConfigJson(const InputConfig& config, std::span<const std::size_t> players) {
    Json list = Json::array();
    const auto add = [&](std::size_t index) {
        const Player& player = config.players.at(index);
        Json bindings = Json::object();
        for (const Control control : kControls) {
            Json inputs = Json::array();
            for (const Input& input : player.inputs(control)) {
                inputs.push_back(InputName(input));
            }
            bindings[std::string(ControlName(control))] = std::move(inputs);
        }
        list.push_back(Json{{"player", index + 1},
                            {"pad", player.pad},
                            {"keyboard", player.keyboard},
                            {"mouse", player.mouse},
                            {"mouse_speed", player.mouse_speed},
                            {"deadzone", player.deadzone},
                            {"bindings", std::move(bindings)}});
    };
    if (players.empty()) {
        for (std::size_t i = 0; i < kPlayerCount; ++i) {
            add(i);
        }
    } else {
        for (const std::size_t index : players) {
            add(index);
        }
    }
    return Json{{"version", 1}, {"players", std::move(list)}};
}

std::optional<std::filesystem::path> GlobalInputConfigPath() {
#ifdef _WIN32
    if (const char* appdata = SDL_getenv("APPDATA"); appdata != nullptr && *appdata != '\0') {
        return PathFromUtf8(appdata) / "Biwa" / "input.json";
    }
#else
    if (const char* config = SDL_getenv("XDG_CONFIG_HOME"); config != nullptr && *config != '\0') {
        return PathFromUtf8(config) / "biwa" / "input.json";
    }
    if (const char* home = SDL_getenv("HOME"); home != nullptr && *home != '\0') {
        return PathFromUtf8(home) / ".config" / "biwa" / "input.json";
    }
#endif
    return std::nullopt;
}

Result<InputConfig> ReadInputConfig(const std::filesystem::path& path, const InputConfig& base) {
    Result<Json> json = ReadJson(path);
    if (!json) {
        return std::unexpected(std::move(json).error());
    }
    InputConfig config = base;
    if (Status applied = ApplyInputConfig(*json, config); !applied) {
        return Failf(Errc::kCorrupt, "{}: {}", PathText(path), applied.error().message());
    }
    return config;
}

Result<InputConfig> LoadInputConfig(const std::optional<std::filesystem::path>& global,
                                    const std::optional<std::filesystem::path>& game) {
    InputConfig config = DefaultInputConfig();
    for (const auto* path : {&global, &game}) {
        std::error_code error;
        if (!path->has_value() || !std::filesystem::exists(**path, error)) {
            continue;
        }
        Result<InputConfig> read = ReadInputConfig(**path, config);
        if (!read) {
            return std::unexpected(std::move(read).error());
        }
        config = *std::move(read);
    }
    return config;
}

Status WriteInputConfig(const std::filesystem::path& path, const InputConfig& config) {
    std::error_code error;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), error);
        if (error) {
            return Failf(Errc::kIo, "cannot make {}: {}", PathText(path.parent_path()), error.message());
        }
    }
    return WriteJson(path, InputConfigJson(config));
}

Status WriteGameInputConfig(const std::filesystem::path& path, const InputConfig& config, const InputConfig& global) {
    std::vector<std::size_t> differ;
    for (std::size_t i = 0; i < kPlayerCount; ++i) {
        if (config.players.at(i) != global.players.at(i)) {
            differ.push_back(i);
        }
    }
    std::error_code error;
    if (differ.empty()) {
        std::filesystem::remove(path, error);
        if (error) {
            return Failf(Errc::kIo, "cannot remove {}: {}", PathText(path), error.message());
        }
        return {};
    }
    return WriteJson(path, InputConfigJson(config, differ));
}

std::array<int, kPlayerCount> AssignPads(const InputConfig& config, std::span<const std::string> guids) {
    std::array<int, kPlayerCount> assigned{};
    assigned.fill(-1);
    std::vector<bool> taken(guids.size());
    const auto take = [&](std::size_t player, auto&& fits) {
        for (std::size_t pad = 0; pad < guids.size(); ++pad) {
            if (!taken[pad] && fits(guids[pad])) {
                taken[pad] = true;
                assigned.at(player) = static_cast<int>(pad);
                return;
            }
        }
    };
    for (std::size_t i = 0; i < kPlayerCount; ++i) {
        const std::string& want = config.players.at(i).pad;
        if (want != "none" && want != "auto") {
            take(i, [&](const std::string& guid) {
                return std::ranges::equal(guid, want, [](char a, char b) {
                    return SDL_tolower(static_cast<unsigned char>(a)) == SDL_tolower(static_cast<unsigned char>(b));
                });
            });
        }
    }
    for (std::size_t i = 0; i < kPlayerCount; ++i) {
        if (config.players.at(i).pad == "auto") {
            take(i, [](const std::string&) { return true; });
        }
    }
    return assigned;
}

double InputValue(const Input& input, const Player& player, const HostInput& host) {
    switch (input.kind) {
        case Input::Kind::kKey:
            return player.keyboard && input.code < host.keys.size() && host.keys[input.code] != 0 ? 1.0 : 0.0;
        case Input::Kind::kMouseButton:
            return player.mouse && input.code >= 1 && input.code <= 32 &&
                           (host.mouse_buttons & (1U << (input.code - 1U))) != 0
                       ? 1.0
                       : 0.0;
        case Input::Kind::kPadButton:
            return host.pad != nullptr && input.code < kPadButtonCount && host.pad->buttons.at(input.code) ? 1.0 : 0.0;
        case Input::Kind::kPadAxis: {
            const std::size_t axis = input.code / 2U;
            if (host.pad == nullptr || axis >= kPadAxisCount) {
                return 0.0;
            }
            const double raw = host.pad->axes.at(axis) / kStickEdge;
            const double along = (input.code % 2 != 0) ? raw : -raw;
            if (along <= player.deadzone) {
                return 0.0;
            }
            return std::min(1.0, (along - player.deadzone) / (1.0 - player.deadzone));
        }
    }
    return 0.0;
}

Pad MapInput(const Player& player, const HostInput& host) {
    std::array<double, kControlCount> held{};
    for (std::size_t i = 0; i < kControlCount; ++i) {
        for (const Input& input : player.bindings.at(i)) {
            held.at(i) = std::max(held.at(i), InputValue(input, player, host));
        }
    }
    const auto value = [&](Control control) { return held.at(static_cast<std::size_t>(control)); };
    constexpr double kPressed = 0.5;
    Pad pad;
    for (const Control control : kControls) {
        if (ControlButton(control) != 0 && value(control) >= kPressed) {
            pad.buttons |= ControlButton(control);
        }
    }
    double lx = value(Control::kStickLRight) - value(Control::kStickLLeft);
    double ly = value(Control::kStickLUp) - value(Control::kStickLDown);
    ToCircle(lx, ly);
    const double reach = value(Control::kSlowWalk) >= kPressed ? kSlowWalk : 1.0;
    pad.stick_l_x = Stick(lx * reach);
    pad.stick_l_y = Stick(ly * reach);
    double rx = value(Control::kStickRRight) - value(Control::kStickRLeft);
    double ry = value(Control::kStickRUp) - value(Control::kStickRDown);
    if (player.mouse) {  // the mouse looks: up when it moves up
        rx += host.mouse_dx / player.mouse_speed;
        ry -= host.mouse_dy / player.mouse_speed;
    }
    ToCircle(rx, ry);
    pad.stick_r_x = Stick(rx);
    pad.stick_r_y = Stick(ry);
    return pad;
}

}  // namespace biwa::window
