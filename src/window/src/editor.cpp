// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "editor.h"

#include <SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl2.h>
#include <imgui_impl_sdlrenderer2.h>
#include <nanosvg.h>
#include <nanosvgrast.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "biwa/window/input.h"
#include "gamepads.h"

namespace biwa::window::embedded {
extern const unsigned char kControllerSvg[];
extern const std::size_t kControllerSvgSize;
}  // namespace biwa::window::embedded

namespace biwa::window {

namespace {

constexpr int kWindowWidth = 1180;
constexpr int kWindowHeight = 720;
// A click that started a capture (its button still held) is not the input to bind.
constexpr std::chrono::milliseconds kCaptureGrace{250};

std::string PathText(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

std::filesystem::path PathFromText(std::string_view text) { return {std::u8string(text.begin(), text.end())}; }

ImTextureID TextureId(SDL_Texture* texture) {
    return static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(texture));
}

// What the label on a control's shape says, for those with room for one.
std::string_view PictureLabel(Control control) {
    switch (control) {
        case Control::kStickL:
            return "LS";
        case Control::kStickR:
            return "RS";
        case Control::kSlowWalk:
            return "Slow walk";
        case Control::kDpadLeft:
        case Control::kDpadUp:
        case Control::kDpadRight:
        case Control::kDpadDown:
        case Control::kStickLLeft:
        case Control::kStickLUp:
        case Control::kStickLRight:
        case Control::kStickLDown:
        case Control::kStickRLeft:
        case Control::kStickRUp:
        case Control::kStickRRight:
        case Control::kStickRDown:
            return {};
        default:
            return ControlLabel(control);
    }
}

// How far a control is held now.
double ControlValue(const Player& player, Control control, const HostInput& host) {
    double value = 0.0;
    for (const Input& input : player.inputs(control)) {
        value = std::max(value, InputValue(input, player, host));
    }
    return value;
}

std::string InputsText(const Player& player, Control control) {
    std::string text;
    for (const Input& input : player.inputs(control)) {
        if (!text.empty()) {
            text += ", ";
        }
        text += InputLabel(input);
    }
    if (player.mouse && (control == Control::kStickRLeft || control == Control::kStickRUp ||
                         control == Control::kStickRRight || control == Control::kStickRDown)) {
        text += text.empty() ? "(the mouse)" : ", (the mouse)";
    }
    return text.empty() ? "-" : text;
}

}  // namespace

std::string_view ControllerSvg() {
    return {reinterpret_cast<const char*>(embedded::kControllerSvg), embedded::kControllerSvgSize};
}

std::vector<Hotspot> ControllerHotspots() {
    std::string text(ControllerSvg());
    NSVGimage* const image = nsvgParse(text.data(), "px", 96.0F);
    std::vector<Hotspot> hotspots;
    if (image == nullptr) {
        return hotspots;
    }
    for (const NSVGshape* shape = image->shapes; shape != nullptr; shape = shape->next) {
        if (const std::optional<Control> control = ControlFromName(shape->id)) {
            hotspots.push_back({.control = *control,
                                .bounds = {shape->bounds[0], shape->bounds[1], shape->bounds[2], shape->bounds[3]}});
        }
    }
    nsvgDelete(image);
    return hotspots;
}

std::optional<Input> CapturedInput(const SDL_Event& event) {
    constexpr double kAxisEdge = 0x7FFF;
    switch (event.type) {
        case SDL_KEYDOWN:
            if (event.key.repeat != 0 || event.key.keysym.scancode == SDL_SCANCODE_ESCAPE ||
                event.key.keysym.scancode == SDL_SCANCODE_UNKNOWN) {
                return std::nullopt;
            }
            return Input{.kind = Input::Kind::kKey, .code = static_cast<std::uint16_t>(event.key.keysym.scancode)};
        case SDL_MOUSEBUTTONDOWN:
            if (event.button.button < 1 || event.button.button > 5) {
                return std::nullopt;
            }
            return Input{.kind = Input::Kind::kMouseButton, .code = event.button.button};
        case SDL_CONTROLLERBUTTONDOWN:
            if (event.cbutton.button >= kPadButtonCount) {
                return std::nullopt;
            }
            return Input{.kind = Input::Kind::kPadButton, .code = event.cbutton.button};
        case SDL_CONTROLLERAXISMOTION: {
            const bool trigger = event.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT ||
                                 event.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT;
            const double value = event.caxis.value / kAxisEdge;
            if (event.caxis.axis >= kPadAxisCount || std::abs(value) < kCaptureAxis || (trigger && value < 0.0)) {
                return std::nullopt;
            }
            return Input{.kind = Input::Kind::kPadAxis,
                         .code = static_cast<std::uint16_t>((event.caxis.axis * 2) + (value > 0.0 ? 1 : 0))};
        }
        default:
            return std::nullopt;
    }
}

void Bind(Player& player, Control control, const Input& input, std::optional<std::size_t> replacing) {
    std::vector<Input>& inputs = player.inputs(control);
    if (replacing && *replacing < inputs.size()) {
        inputs[*replacing] = input;
    } else {
        inputs.push_back(input);
    }
    // Once only, where it was first.
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        for (std::size_t j = i + 1; j < inputs.size();) {
            if (inputs[j] == inputs[i]) {
                inputs.erase(inputs.begin() + static_cast<std::ptrdiff_t>(j));
            } else {
                ++j;
            }
        }
    }
}

std::vector<Control> AlsoBound(const Player& player, Control control, const Input& input) {
    std::vector<Control> also;
    for (const Control other : kControls) {
        if (other != control && std::ranges::find(player.inputs(other), input) != player.inputs(other).end()) {
            also.push_back(other);
        }
    }
    return also;
}

Result<std::unique_ptr<Editor>> Editor::Open(const InputFiles& files, const InputConfig& config, std::string message) {
    std::unique_ptr<Editor> editor(new Editor());
    editor->files_ = files;
    editor->config_ = config;
    editor->message_ = std::move(message);
    Result<InputConfig> global = LoadInputConfig(files.global, std::nullopt);
    editor->global_ = global ? *global : DefaultInputConfig();
    Result<InputConfig> saved = LoadInputConfig(files.global, files.game);
    editor->saved_ = saved ? *saved : DefaultInputConfig();
    if (!global && editor->message_.empty()) {
        editor->message_ = global.error().message();
    }
    const std::string start = files.game     ? PathText(*files.game)
                              : files.global ? PathText(*files.global)
                                             : "input.json";
    std::memcpy(editor->path_.data(), start.data(), std::min(start.size(), editor->path_.size() - 1));

    editor->window_ = SDL_CreateWindow("Biwa key map", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, kWindowWidth,
                                       kWindowHeight, SDL_WINDOW_RESIZABLE);
    if (editor->window_ == nullptr) {
        return Failf(Errc::kUnsupported, "no key-map window: {}", SDL_GetError());
    }
    editor->renderer_ = SDL_CreateRenderer(editor->window_, -1, 0);
    if (editor->renderer_ == nullptr) {
        return Failf(Errc::kUnsupported, "no renderer for the key-map window: {}", SDL_GetError());
    }
    editor->svg_text_ = std::string(ControllerSvg());
    editor->svg_ = nsvgParse(editor->svg_text_.data(), "px", 96.0F);
    editor->rasterizer_ = nsvgCreateRasterizer();
    if (editor->svg_ == nullptr || editor->rasterizer_ == nullptr) {
        return Fail(Errc::kInternal, "the controller's picture does not parse");
    }
    editor->hotspots_ = ControllerHotspots();

    ImGuiContext* const previous = ImGui::GetCurrentContext();
    editor->imgui_ = ImGui::CreateContext();
    ImGui::SetCurrentContext(editor->imgui_);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.Fonts->AddFontDefaultVector();
    ImGui::StyleColorsDark();
    ImGui::GetStyle().FontSizeBase = 16.0F;
    ImGui_ImplSDL2_InitForSDLRenderer(editor->window_, editor->renderer_);
    ImGui_ImplSDLRenderer2_Init(editor->renderer_);
    ImGui::SetCurrentContext(previous);
    return editor;
}

Editor::~Editor() {
    if (imgui_ != nullptr) {
        ImGuiContext* const previous = ImGui::GetCurrentContext();
        ImGui::SetCurrentContext(imgui_);
        ImGui_ImplSDLRenderer2_Shutdown();
        ImGui_ImplSDL2_Shutdown();
        ImGui::DestroyContext(imgui_);
        ImGui::SetCurrentContext(previous == imgui_ ? nullptr : previous);
    }
    if (picture_ != nullptr) {
        SDL_DestroyTexture(picture_);
    }
    if (rasterizer_ != nullptr) {
        nsvgDeleteRasterizer(rasterizer_);
    }
    if (svg_ != nullptr) {
        nsvgDelete(svg_);
    }
    if (renderer_ != nullptr) {
        SDL_DestroyRenderer(renderer_);
    }
    if (window_ != nullptr) {
        SDL_DestroyWindow(window_);
    }
}

bool Editor::Owns(const SDL_Event& event) const {
    const Uint32 id = SDL_GetWindowID(window_);
    switch (event.type) {
        case SDL_WINDOWEVENT:
            return event.window.windowID == id;
        case SDL_KEYDOWN:
        case SDL_KEYUP:
            return event.key.windowID == id;
        case SDL_TEXTINPUT:
            return event.text.windowID == id;
        case SDL_TEXTEDITING:
            return event.edit.windowID == id;
        case SDL_MOUSEMOTION:
            return event.motion.windowID == id;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
            return event.button.windowID == id;
        case SDL_MOUSEWHEEL:
            return event.wheel.windowID == id;
        default:
            return false;
    }
}

void Editor::Handle(const SDL_Event& event) {
    const bool own = Owns(event);
    if (own && event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE) {
        closed_ = true;
        return;
    }
    if (capture_) {
        const bool from_pad = event.type == SDL_CONTROLLERBUTTONDOWN || event.type == SDL_CONTROLLERAXISMOTION;
        if (own && event.type == SDL_KEYDOWN && event.key.keysym.scancode == SDL_SCANCODE_ESCAPE) {
            capture_.reset();
            message_ = "Nothing bound.";
            return;
        }
        const bool too_soon =
            event.type == SDL_MOUSEBUTTONDOWN && std::chrono::steady_clock::now() - capture_->since < kCaptureGrace;
        if ((own || from_pad) && !too_soon) {
            if (const std::optional<Input> input = CapturedInput(event)) {
                Finish(*input);
                return;
            }
        }
        if (own && (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP || event.type == SDL_TEXTINPUT ||
                    event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEBUTTONUP)) {
            return;  // the capture's, not the window's
        }
    }
    if (own) {
        ImGuiContext* const previous = ImGui::GetCurrentContext();
        ImGui::SetCurrentContext(imgui_);
        ImGui_ImplSDL2_ProcessEvent(&event);
        ImGui::SetCurrentContext(previous);
    }
}

std::optional<InputConfig> Editor::TakeChange() {
    if (!changed_) {
        return std::nullopt;
    }
    changed_ = false;
    return config_;
}

void Editor::Changed() { changed_ = true; }

void Editor::StartCapture(Control control, std::optional<std::size_t> replacing) {
    capture_ = Capture{.control = control, .replacing = replacing, .since = std::chrono::steady_clock::now()};
}

void Editor::Finish(const Input& input) {
    if (!capture_) {
        return;
    }
    const Capture capture = *capture_;
    capture_.reset();
    const Control control = capture.control;
    Player& player = config_.players.at(player_);
    Bind(player, control, input, capture.replacing);
    Changed();
    message_ = std::format("Player {}: {} works {}.", player_ + 1, InputLabel(input), ControlLabel(control));
    const std::vector<Control> also = AlsoBound(player, control, input);
    if (!also.empty()) {
        message_ += " It also works";
        for (std::size_t i = 0; i < also.size(); ++i) {
            message_ += std::format("{} {}", i == 0 ? "" : ",", ControlLabel(also[i]));
        }
        message_ += '.';
    }
    for (const std::size_t other : PlayersAlsoUsing(config_, player_, input, &assigned_)) {
        const Player& them = config_.players.at(other);
        std::string controls;
        for (const Control bound : kControls) {
            if (std::ranges::find(them.inputs(bound), input) != them.inputs(bound).end()) {
                controls += std::format("{}{}", controls.empty() ? "" : ", ", ControlLabel(bound));
            }
        }
        message_ += std::format(" Player {} also uses it, for {}.", other + 1, controls);
    }
    if (FromKeyboard(input) && !player.keyboard) {
        message_ += std::format(" Player {} does not read the keyboard yet.", player_ + 1);
    }
    if (FromMouse(input) && !player.mouse) {
        message_ += std::format(" Player {} does not read the mouse yet.", player_ + 1);
    }
}

void Editor::SetDevices(bool keyboard, bool mouse) {
    Player& player = config_.players.at(player_);
    player.keyboard = keyboard;
    player.mouse = mouse;
    Changed();
    message_ = std::format("Player {} reads {}.", player_ + 1,
                           keyboard && mouse ? "the keyboard and mouse"
                           : keyboard        ? "the keyboard"
                           : mouse           ? "the mouse"
                                             : "neither the keyboard nor the mouse");
    if (mouse) {
        TakeMouse();
    }
}

void Editor::TakeMouse() {
    for (std::size_t other = 0; other < kPlayerCount; ++other) {
        if (other != player_ && config_.players.at(other).mouse) {
            config_.players.at(other).mouse = false;
            message_ += std::format(" Player {} no longer reads the mouse: only one player can.", other + 1);
        }
    }
}

void Editor::Remove(Control control, std::size_t index) {
    std::vector<Input>& inputs = config_.players.at(player_).inputs(control);
    if (index < inputs.size()) {
        message_ = std::format("Player {}: {} no longer works {}.", player_ + 1, InputLabel(inputs[index]),
                               ControlLabel(control));
        inputs.erase(inputs.begin() + static_cast<std::ptrdiff_t>(index));
        Changed();
    }
}

void Editor::SaveGlobal() {
    if (!files_.global) {
        message_ = "There is no folder for the global key map (APPDATA, XDG_CONFIG_HOME and HOME are not set).";
        return;
    }
    if (Status written = WriteInputConfig(*files_.global, config_); !written) {
        message_ = written.error().message();
        return;
    }
    global_ = config_;
    message_ = std::format("Saved for every game: {}.", PathText(*files_.global));
    if (files_.game) {  // the game's file has nothing of its own now
        if (Status written = WriteGameInputConfig(*files_.game, config_, global_); !written) {
            message_ = written.error().message();
            return;
        }
    }
    saved_ = config_;
}

void Editor::SaveGame() {
    if (!files_.game) {
        message_ = "There is no game: open the editor with a work folder (biwa input <work>) to save for one.";
        return;
    }
    if (Status written = WriteGameInputConfig(*files_.game, config_, global_); !written) {
        message_ = written.error().message();
        return;
    }
    saved_ = config_;
    message_ = config_ == global_
                   ? std::format("This game uses the global key map ({} removed).", PathText(*files_.game))
                   : std::format("Saved for this game: {}.", PathText(*files_.game));
}

void Editor::LoadFile(const std::filesystem::path& path) {
    Result<InputConfig> read = ReadInputConfig(path, config_);
    if (!read) {
        message_ = read.error().message();
        return;
    }
    config_ = *std::move(read);
    Changed();
    message_ = std::format("Loaded {} (not saved yet).", PathText(path));
}

void Editor::SaveFile(const std::filesystem::path& path) {
    if (Status written = WriteInputConfig(path, config_); !written) {
        message_ = written.error().message();
        return;
    }
    message_ = std::format("Saved {}.", PathText(path));
}

void Editor::Revert() {
    Result<InputConfig> global = LoadInputConfig(files_.global, std::nullopt);
    Result<InputConfig> both = LoadInputConfig(files_.global, files_.game);
    if (!global || !both) {
        message_ = (!global ? global.error() : both.error()).message();
        return;
    }
    global_ = *global;
    config_ = *both;
    saved_ = config_;
    Changed();
    message_ = "Back to the saved key map.";
}

void Editor::Rasterize(int width, int height) {
    if (picture_ != nullptr && width == picture_width_ && height == picture_height_) {
        return;
    }
    if (picture_ != nullptr) {
        SDL_DestroyTexture(picture_);
        picture_ = nullptr;
    }
    picture_width_ = width;
    picture_height_ = height;
    if (width <= 0 || height <= 0) {
        return;
    }
    std::vector<unsigned char> pixels(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    const float scale = static_cast<float>(width) / svg_->width;
    nsvgRasterize(rasterizer_, svg_, 0.0F, 0.0F, scale, pixels.data(), width, height, width * 4);
    picture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, width, height);
    if (picture_ != nullptr) {
        SDL_SetTextureBlendMode(picture_, SDL_BLENDMODE_BLEND);
        SDL_UpdateTexture(picture_, nullptr, pixels.data(), width * 4);
    }
}

void Editor::Draw(const Gamepads* pads) {
    ImGuiContext* const previous = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(imgui_);
    ImGui_ImplSDLRenderer2_NewFrame();
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();

    // What the selected player's controls are held as now: the keyboard (whichever window has it)
    // and the player's game controller.
    const Player& player = config_.players.at(player_);
    int count = 0;
    const std::uint8_t* const keys = SDL_GetKeyboardState(&count);
    HostInput host{.keys = std::span(keys, static_cast<std::size_t>(count))};
    PadState pad_state;
    if (pads != nullptr) {
        const std::array<int, kPlayerCount> assigned = AssignPads(config_, pads->guids());
        if (assigned.at(player_) >= 0) {
            pad_state = pads->state(static_cast<std::size_t>(assigned.at(player_)));
            host.pad = &pad_state;
        }
    }

    const ImGuiViewport* const viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    ImGui::Begin("Key map", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    if (ImGui::BeginTabBar("players")) {
        const bool chosen = select_tab_;  // the player was chosen otherwise: its tab follows
        for (std::size_t i = 0; i < kPlayerCount; ++i) {
            const ImGuiTabItemFlags flags = chosen && i == player_ ? ImGuiTabItemFlags_SetSelected : 0;
            if (ImGui::BeginTabItem(std::format("Player {}", i + 1).c_str(), nullptr, flags)) {
                if (!chosen) {
                    player_ = i;
                }
                ImGui::EndTabItem();
            }
        }
        select_tab_ = false;
        ImGui::EndTabBar();
    }
    DrawPlayer(pads);
    ImGui::Separator();
    const float files_height = (ImGui::GetFrameHeightWithSpacing() * 3.0F) + ImGui::GetStyle().ItemSpacing.y;
    const ImVec2 area = ImGui::GetContentRegionAvail();
    const float list_width = std::max(360.0F, area.x * 0.36F);
    const float picture_width = std::max(200.0F, area.x - list_width - ImGui::GetStyle().ItemSpacing.x);
    const float body_height = std::max(120.0F, area.y - files_height);
    ImGui::BeginChild("picture", ImVec2(picture_width, body_height));
    DrawPicture(host, picture_width, body_height);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("list", ImVec2(0.0F, body_height));
    DrawList(host);
    ImGui::EndChild();
    if (open_menu_) {  // the children asked; the menu is the window's
        ImGui::OpenPopup("control");
        open_menu_ = false;
    }
    DrawControlMenu();
    ImGui::Separator();
    DrawFiles();

    if (capture_) {
        ImGui::OpenPopup("Press an input");
    }
    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Always, ImVec2(0.5F, 0.5F));
    if (ImGui::BeginPopupModal("Press an input", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        if (!capture_) {
            ImGui::CloseCurrentPopup();
        } else {
            ImGui::Text("Player %zu: %s", player_ + 1, std::string(ControlLabel(capture_->control)).c_str());
            if (capture_->replacing && *capture_->replacing < player.inputs(capture_->control).size()) {
                ImGui::Text("in place of %s",
                            InputLabel(player.inputs(capture_->control)[*capture_->replacing]).c_str());
            }
            ImGui::Spacing();
            ImGui::TextUnformatted("Press a key or a mouse button, or a game controller's button,");
            ImGui::TextUnformatted("or move one of its sticks or triggers.");
            ImGui::TextDisabled("Escape cancels.");
        }
        ImGui::EndPopup();
    }
    ImGui::End();

    ImGui::Render();
    SDL_SetRenderDrawColor(renderer_, 0x18, 0x1A, 0x1F, 0xFF);
    SDL_RenderClear(renderer_);
    ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), renderer_);
    SDL_RenderPresent(renderer_);
    ImGui::SetCurrentContext(previous);
}

void Editor::DrawPlayer(const Gamepads* pads) {
    Player& player = config_.players.at(player_);
    const std::vector<PadInfo> connected = pads != nullptr ? pads->info() : std::vector<PadInfo>{};
    std::vector<std::string> guids;
    guids.reserve(connected.size());
    for (const PadInfo& info : connected) {
        guids.push_back(info.guid);
    }
    assigned_ = AssignPads(config_, guids);
    const int assigned = assigned_.at(player_);

    ImGui::TextUnformatted("Keyboard and mouse");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(200.0F);
    const char* const devices = player.keyboard && player.mouse ? "Keyboard + mouse"
                                : player.keyboard               ? "Keyboard"
                                : player.mouse                  ? "Mouse"
                                                                : "None";
    if (ImGui::BeginCombo("##devices", devices)) {
        if (ImGui::Selectable("None", !player.keyboard && !player.mouse)) {
            SetDevices(false, false);
        }
        if (ImGui::Selectable("Keyboard", player.keyboard && !player.mouse)) {
            SetDevices(true, false);
        }
        if (ImGui::Selectable("Keyboard + mouse", player.keyboard && player.mouse)) {
            SetDevices(true, true);
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("Several players may read the keyboard, each with its own keys; one reads the mouse.");
    ImGui::SameLine(0.0F, 24.0F);
    ImGui::TextUnformatted("Game controller");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(320.0F);
    std::string shown = player.pad == "none" ? "None" : player.pad == "auto" ? "Any (the next one free)" : player.pad;
    for (const PadInfo& info : connected) {
        if (SDL_strcasecmp(info.guid.c_str(), player.pad.c_str()) == 0) {
            shown = info.name;
        }
    }
    if (ImGui::BeginCombo("##pad", shown.c_str())) {
        if (ImGui::Selectable("None", player.pad == "none")) {
            player.pad = "none";
            Changed();
        }
        if (ImGui::Selectable("Any (the next one free)", player.pad == "auto")) {
            player.pad = "auto";
            Changed();
        }
        for (std::size_t i = 0; i < connected.size(); ++i) {
            const std::string label = std::format("{}##{}", connected[i].name, i);
            if (ImGui::Selectable(label.c_str(), SDL_strcasecmp(connected[i].guid.c_str(), player.pad.c_str()) == 0)) {
                player.pad = connected[i].guid;
                Changed();
            }
            ImGui::SetItemTooltip("%s", connected[i].guid.c_str());
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine(0.0F, 24.0F);
    if (ImGui::Button("Defaults for this player")) {
        player = DefaultPlayer(player_);
        Changed();
        message_ = std::format("Player {}: the default key map.", player_ + 1);
        if (player.mouse) {
            TakeMouse();
        }
    }
    float speed = static_cast<float>(player.mouse_speed);
    ImGui::BeginDisabled(!player.mouse);
    ImGui::SetNextItemWidth(240.0F);
    if (ImGui::SliderFloat("Mouse speed for the stick's edge", &speed, 100.0F, 4000.0F, "%.0f px/s",
                           ImGuiSliderFlags_Logarithmic)) {
        player.mouse_speed = speed;
        Changed();
    }
    ImGui::EndDisabled();
    ImGui::SameLine(0.0F, 24.0F);
    float deadzone = static_cast<float>(player.deadzone);
    ImGui::SetNextItemWidth(200.0F);
    if (ImGui::SliderFloat("Stick deadzone", &deadzone, 0.0F, 0.9F, "%.2f")) {
        player.deadzone = std::round(deadzone * 100.0F) / 100.0;
        Changed();
    }
    ImGui::SameLine(0.0F, 24.0F);
    if (ImGui::Checkbox("Rumble", &player.rumble)) {
        Changed();
    }
    // What the player reads now.
    std::vector<std::string> sources;
    if (player.keyboard) {
        sources.emplace_back("the keyboard");
    }
    if (player.mouse) {
        sources.emplace_back("the mouse");
    }
    if (assigned >= 0) {
        sources.push_back(connected.at(static_cast<std::size_t>(assigned)).name);
    }
    std::string reads;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        reads += std::format("{}{}", i == 0 ? "" : i + 1 == sources.size() ? " and " : ", ", sources[i]);
    }
    if (reads.empty()) {
        ImGui::TextDisabled("Player %zu has no controller now: nothing to read.", player_ + 1);
    } else {
        ImGui::Text("Player %zu reads %s.", player_ + 1, reads.c_str());
    }
}

void Editor::DrawPicture(const HostInput& host, float width, float height) {
    const Player& player = config_.players.at(player_);
    const float scale = std::min(width / svg_->width, height / svg_->height);
    const int picture_w = static_cast<int>(svg_->width * scale);
    const int picture_h = static_cast<int>(svg_->height * scale);
    Rasterize(picture_w, picture_h);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    if (picture_ != nullptr) {
        ImGui::Image(ImTextureRef(TextureId(picture_)),
                     ImVec2(static_cast<float>(picture_w), static_cast<float>(picture_h)));
    }
    ImDrawList* const draw = ImGui::GetWindowDrawList();
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool hovering_window = ImGui::IsWindowHovered();
    std::optional<Control> hovered;
    for (const Hotspot& spot : hotspots_) {
        const ImVec2 lo(origin.x + (spot.bounds[0] * scale), origin.y + (spot.bounds[1] * scale));
        const ImVec2 hi(origin.x + (spot.bounds[2] * scale), origin.y + (spot.bounds[3] * scale));
        const ImVec2 center((lo.x + hi.x) * 0.5F, (lo.y + hi.y) * 0.5F);
        const bool over =
            hovering_window && !capture_ && mouse.x >= lo.x && mouse.x < hi.x && mouse.y >= lo.y && mouse.y < hi.y;
        if (over) {
            hovered = spot.control;
        }
        const double held = ControlValue(player, spot.control, host);
        if (held > 0.0) {
            const auto alpha = static_cast<int>(60 + (140 * std::min(held, 1.0)));
            draw->AddRectFilled(lo, hi, IM_COL32(80, 170, 255, alpha), 6.0F);
        }
        if (over || (menu_ && *menu_ == spot.control)) {
            draw->AddRect(lo, hi, IM_COL32(255, 200, 80, 255), 6.0F, 2.0F);
        }
        if (player.inputs(spot.control).empty() &&
            !(player.mouse && (spot.control == Control::kStickRLeft || spot.control == Control::kStickRUp ||
                               spot.control == Control::kStickRRight || spot.control == Control::kStickRDown))) {
            draw->AddCircleFilled(ImVec2(hi.x - 3.0F, lo.y + 3.0F), 4.0F, IM_COL32(230, 90, 80, 255));  // unbound
        }
        if (const std::string_view label = PictureLabel(spot.control); !label.empty()) {
            const std::string text(label);
            const ImVec2 size = ImGui::CalcTextSize(text.c_str());
            draw->AddText(ImVec2(center.x - (size.x * 0.5F), center.y - (size.y * 0.5F)), IM_COL32(230, 232, 236, 255),
                          text.c_str());
        }
    }
    if (hovered) {
        ImGui::SetTooltip("%s: %s", std::string(ControlLabel(*hovered)).c_str(), InputsText(player, *hovered).c_str());
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            menu_ = hovered;
            open_menu_ = true;
        }
    }
    ImGui::TextDisabled("Click a control to bind, change or remove its inputs. A red dot: nothing works it.");
}

void Editor::DrawList(const HostInput& host) {
    const Player& player = config_.players.at(player_);
    if (ImGui::BeginTable("controls", 2,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Control", ImGuiTableColumnFlags_WidthFixed, 150.0F);
        // A weight of its own: one taken from the wrapped text's width is 0 / 0 on the first frame.
        ImGui::TableSetupColumn("Inputs", ImGuiTableColumnFlags_WidthStretch, 1.0F);
        ImGui::TableHeadersRow();
        for (const Control control : kControls) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const bool held = ControlValue(player, control, host) >= 0.5;
            const std::string label = std::format("{}##row{}", ControlLabel(control), static_cast<int>(control));
            if (ImGui::Selectable(label.c_str(), held || (menu_ && *menu_ == control),
                                  ImGuiSelectableFlags_SpanAllColumns)) {
                menu_ = control;
                open_menu_ = true;
            }
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", InputsText(player, control).c_str());
        }
        ImGui::EndTable();
    }
}

void Editor::DrawControlMenu() {
    if (!ImGui::BeginPopup("control")) {
        if (!ImGui::IsPopupOpen("control")) {
            menu_.reset();
        }
        return;
    }
    if (!menu_) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    const Control control = *menu_;
    Player& player = config_.players.at(player_);
    ImGui::TextDisabled("Player %zu: %s", player_ + 1, std::string(ControlLabel(control)).c_str());
    ImGui::Separator();
    if (ImGui::MenuItem("Bind a new input...")) {
        StartCapture(control, std::nullopt);
    }
    const std::vector<Input> inputs(player.inputs(control).begin(), player.inputs(control).end());
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        if (ImGui::BeginMenu(std::format("{}##input{}", InputLabel(inputs[i]), i).c_str())) {
            if (ImGui::MenuItem("Change...")) {
                StartCapture(control, i);
            }
            if (ImGui::MenuItem("Remove")) {
                Remove(control, i);
            }
            ImGui::EndMenu();
        }
    }
    if (control == Control::kStickRLeft || control == Control::kStickRUp || control == Control::kStickRRight ||
        control == Control::kStickRDown) {
        ImGui::TextDisabled("The mouse also moves the right stick for a player who reads it.");
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Default inputs")) {
        const Player defaults = DefaultPlayer(player_);
        player.inputs(control).assign(defaults.inputs(control).begin(), defaults.inputs(control).end());
        Changed();
    }
    if (ImGui::MenuItem("Remove every input", nullptr, false, !inputs.empty())) {
        player.inputs(control).clear();
        Changed();
    }
    ImGui::EndPopup();
}

void Editor::DrawFiles() {
    ImGui::BeginDisabled(!files_.global.has_value());
    if (ImGui::Button("Save for every game")) {
        SaveGlobal();
    }
    ImGui::EndDisabled();
    if (files_.global) {
        ImGui::SetItemTooltip("%s", PathText(*files_.global).c_str());
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!files_.game.has_value());
    if (ImGui::Button("Save for this game")) {
        SaveGame();
    }
    ImGui::EndDisabled();
    if (files_.game) {
        ImGui::SetItemTooltip("%s: only the players that differ from the global key map",
                              PathText(*files_.game).c_str());
    }
    ImGui::SameLine();
    if (ImGui::Button("Revert")) {
        Revert();
    }
    ImGui::SameLine();
    if (config_ != saved_) {
        ImGui::TextColored(ImVec4(1.0F, 0.78F, 0.3F, 1.0F), "Not saved");
    } else {
        ImGui::TextDisabled("Saved");
    }
    ImGui::SetNextItemWidth(-220.0F);
    ImGui::InputText("##path", path_.data(), path_.size());
    ImGui::SameLine();
    if (ImGui::Button("Load file")) {
        LoadFile(PathFromText(path_.data()));
    }
    ImGui::SameLine();
    if (ImGui::Button("Save to file")) {
        SaveFile(PathFromText(path_.data()));
    }
    ImGui::TextWrapped("%s", message_.c_str());
}

Status RunInputEditor(const InputFiles& files) {
    SDL_SetMainReady();
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        return Failf(Errc::kUnsupported, "no display: {}", SDL_GetError());
    }
    std::optional<Gamepads> pads;
    const bool gamepads = StartGamepads();
    if (gamepads) {
        pads.emplace();
    }
    std::string message;
    Result<InputConfig> config = LoadInputConfig(files.global, files.game);
    if (!config) {
        message = std::format("{}; showing the defaults", config.error().message());
        config = DefaultInputConfig();
    }
    Status status;
    {
        Result<std::unique_ptr<Editor>> editor = Editor::Open(files, *config, std::move(message));
        if (!editor) {
            status = std::unexpected(editor.error());
        } else {
            constexpr std::chrono::milliseconds kFrame{16};
            auto next = std::chrono::steady_clock::now();
            bool quit = false;
            while (!quit && !(*editor)->closed()) {
                SDL_Event event;
                const auto wait =
                    std::chrono::duration_cast<std::chrono::milliseconds>(next - std::chrono::steady_clock::now());
                if (SDL_WaitEventTimeout(&event, static_cast<int>(std::max<std::int64_t>(wait.count(), 1))) != 0) {
                    do {
                        quit = quit || event.type == SDL_QUIT;
                        if (pads) {
                            pads->Handle(event);
                        }
                        (*editor)->Handle(event);
                    } while (SDL_PollEvent(&event) != 0);
                }
                if (std::chrono::steady_clock::now() >= next) {
                    (*editor)->Draw(pads ? &*pads : nullptr);
                    next = std::chrono::steady_clock::now() + kFrame;
                }
            }
        }
    }
    pads.reset();
    if (gamepads) {
        StopGamepads();
    }
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    return status;
}

}  // namespace biwa::window
