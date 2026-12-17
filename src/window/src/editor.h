// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <SDL.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/window/editor.h"
#include "biwa/window/input.h"
#include "gamepads.h"

struct ImGuiContext;
struct NSVGimage;
struct NSVGrasterizer;

namespace biwa::window {

// Where a control is on the controller's picture, in its units: left, top, right, bottom.
struct Hotspot {
    Control control;
    std::array<float, 4> bounds;
};

// The controller's picture (assets/controller.svg) and its controls' shapes, by their ids. Every
// control has one.
std::string_view ControllerSvg();
std::vector<Hotspot> ControllerHotspots();

// The input an event gives a capture: a key pressed (not repeated), a mouse button pressed, a game
// controller's button pressed, or one of its sticks or triggers moved past kCaptureAxis of its range;
// none for any other event, and for Escape, which cancels.
inline constexpr double kCaptureAxis = 0.6;
std::optional<Input> CapturedInput(const SDL_Event& event);

// Binds `input` to the control: added, or in place of the input at `replacing`; an input already
// bound to it is not bound twice.
void Bind(Player& player, Control control, const Input& input, std::optional<std::size_t> replacing);
// The other controls the input also works.
std::vector<Control> AlsoBound(const Player& player, Control control, const Input& input);

// The editor's window, on the thread that handles SDL's events: the game's window's (F1 opens it
// while the game runs, and what it changes applies at once) or `biwa input`'s.
class Editor {
   public:
    // `config` is the key map to edit as it is now; `message` is shown first (a file that could not
    // be read, say).
    static Result<std::unique_ptr<Editor>> Open(const InputFiles& files, const InputConfig& config,
                                                std::string message = {});
    ~Editor();
    Editor(const Editor&) = delete;
    Editor& operator=(const Editor&) = delete;
    Editor(Editor&&) = delete;
    Editor& operator=(Editor&&) = delete;

    [[nodiscard]] Uint32 window_id() const { return SDL_GetWindowID(window_); }
    // Whether the event is its window's (rather than another window's or the application's).
    [[nodiscard]] bool Owns(const SDL_Event& event) const;
    // Takes its window's events and the game controllers'.
    void Handle(const SDL_Event& event);
    // Draws its window, with the connected game controllers (none without).
    void Draw(const Gamepads* pads);
    [[nodiscard]] bool closed() const { return closed_; }
    // Whether it waits for an input to bind (the game then reads no controller).
    [[nodiscard]] bool capturing() const { return capture_.has_value(); }
    // The key map as edited, once each time it changed.
    std::optional<InputConfig> TakeChange();
    [[nodiscard]] const InputConfig& config() const { return config_; }
    [[nodiscard]] const std::string& message() const { return message_; }

    // What its menus do, for its tests too.
    void SelectPlayer(std::size_t player) {
        player_ = player;
        select_tab_ = true;
    }
    void StartCapture(Control control, std::optional<std::size_t> replacing);
    void Remove(Control control, std::size_t index);
    // What the selected player reads: the keyboard, the mouse (which it then takes from the others).
    void SetDevices(bool keyboard, bool mouse);
    void SaveGlobal();
    void SaveGame();
    void LoadFile(const std::filesystem::path& path);
    void SaveFile(const std::filesystem::path& path);
    void Revert();

   private:
    struct Capture {
        Control control;
        std::optional<std::size_t> replacing;
        std::chrono::steady_clock::time_point since;
    };
    Editor() = default;
    void Finish(const Input& input);
    void TakeMouse();
    void Changed();
    void Rasterize(int width, int height);
    void DrawPlayer(const Gamepads* pads);
    void DrawPicture(const HostInput& host, float width, float height);
    void DrawList(const HostInput& host);
    void DrawControlMenu();
    void DrawFiles();

    InputFiles files_;
    InputConfig config_;
    InputConfig global_;  // the defaults and the global file, under the game's
    InputConfig saved_;   // as the files have it
    std::size_t player_ = 0;
    bool select_tab_ = false;
    std::array<int, kPlayerCount> assigned_ = {-1, -1, -1, -1, -1, -1, -1, -1};  // as last drawn
    std::optional<Capture> capture_;
    std::optional<Control> menu_;  // the control whose menu is open
    bool open_menu_ = false;       // a click asked for its menu
    bool changed_ = false;
    bool closed_ = false;
    std::string message_;
    std::array<char, 1024> path_{};

    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    ImGuiContext* imgui_ = nullptr;
    std::string svg_text_;
    NSVGimage* svg_ = nullptr;
    NSVGrasterizer* rasterizer_ = nullptr;
    std::vector<Hotspot> hotspots_;
    SDL_Texture* picture_ = nullptr;
    int picture_width_ = 0;
    int picture_height_ = 0;
};

}  // namespace biwa::window
