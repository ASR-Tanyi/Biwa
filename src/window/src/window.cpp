// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/window/window.h"

#include <SDL.h>
#include <SDL_vulkan.h>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <format>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "editor.h"
#include "gamepads.h"

namespace biwa::window {

namespace {

// How often the players' controllers are worked out from the keyboard, mouse and game controllers.
constexpr std::chrono::microseconds kPadPeriod{8'333};  // 120 a second
// How often the key-map editor is drawn while it is open.
constexpr std::chrono::milliseconds kEditorFrame{16};

std::string SdlError(std::string_view what) { return std::format("{}: {}", what, SDL_GetError()); }

}  // namespace

struct Window::Impl {
    Options options;
    SDL_Window* window = nullptr;  // the thread's, from Open to the destructor
    std::thread thread;
    std::atomic<bool> stop = false;
    std::atomic<bool> closed = false;
    std::atomic<std::uint64_t> size = 0;  // width in the high half, height in the low (0: minimized)

    mutable std::mutex mutex;  // guards what follows
    InputConfig config;
    std::array<std::optional<Pad>, kPlayerCount> pads{};
    std::vector<PadInfo> connected;
    std::optional<std::string> title;  // to give the window
    std::array<Rumble, kPlayerCount> rumble{};
    std::optional<std::string> open_editor;  // the message to open it with
    bool close_editor = false;
    bool editor_open = false;

    // The thread's: whether the window has the mouse, and how far it moved since the pad was last
    // worked out.
    bool captured = false;
    double moved_x = 0.0;
    double moved_y = 0.0;
    bool gamepads_started = false;
    std::optional<Gamepads> gamepads;  // while the subsystem is started
    std::unique_ptr<Editor> editor;    // while it is open
    std::chrono::steady_clock::time_point last_draw;
    std::chrono::steady_clock::time_point last_pad = std::chrono::steady_clock::now();

    void Run(std::promise<std::string>& opened);
    void Handle(const SDL_Event& event);
    void Capture(bool on);
    void UpdateSize();
    void UpdatePad();
    void OpenEditor(std::string message);
    void UpdateEditor();
    void UpdateTitle();
};

void Window::Impl::Run(std::promise<std::string>& opened) {
    // SDL keeps per-thread data (its error text) for threads it did not make until they say so.
    struct Cleanup {
        Cleanup() = default;
        ~Cleanup() { SDL_TLSCleanup(); }
        Cleanup(const Cleanup&) = delete;
        Cleanup& operator=(const Cleanup&) = delete;
        Cleanup(Cleanup&&) = delete;
        Cleanup& operator=(Cleanup&&) = delete;
    } cleanup;
    SDL_SetMainReady();  // Biwa's executables have their own main
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        opened.set_value(SdlError("SDL_InitSubSystem"));
        return;
    }
    const std::uint32_t flags =
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | (options.vulkan ? SDL_WINDOW_VULKAN : 0U);
    window = SDL_CreateWindow(options.title.c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                              static_cast<int>(options.width), static_cast<int>(options.height), flags);
    if (window == nullptr) {
        opened.set_value(SdlError("SDL_CreateWindow"));
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return;
    }
    UpdateSize();
    gamepads_started = StartGamepads();  // without them, the keyboard and mouse still work
    if (gamepads_started) {
        gamepads.emplace();
    }
    opened.set_value({});
    while (!stop.load()) {
        SDL_Event event;
        // Events as they come, and the pad at its rate whether or not any do.
        if (SDL_WaitEventTimeout(&event, 1) != 0) {
            Handle(event);
            while (SDL_PollEvent(&event) != 0) {
                Handle(event);
            }
        }
        if (std::chrono::steady_clock::now() - last_pad >= kPadPeriod) {
            UpdatePad();
        }
        UpdateEditor();
        UpdateTitle();
    }
    Capture(false);
    editor.reset();
    gamepads.reset();
    if (gamepads_started) {
        StopGamepads();
    }
    SDL_DestroyWindow(window);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

void Window::Impl::Handle(const SDL_Event& event) {
    if (editor && editor->Owns(event)) {
        editor->Handle(event);
        return;
    }
    if (gamepads && gamepads->Handle(event)) {
        std::vector<PadInfo> info = gamepads->info();
        const std::scoped_lock lock(mutex);
        connected = std::move(info);
        return;
    }
    if (editor && (event.type == SDL_CONTROLLERBUTTONDOWN || event.type == SDL_CONTROLLERAXISMOTION)) {
        editor->Handle(event);  // an input to bind, perhaps
        return;
    }
    switch (event.type) {
        case SDL_QUIT:
            closed = true;
            break;
        case SDL_WINDOWEVENT:
            switch (event.window.event) {
                case SDL_WINDOWEVENT_CLOSE:
                    closed = true;
                    break;
                case SDL_WINDOWEVENT_FOCUS_LOST:
                    Capture(false);
                    break;
                case SDL_WINDOWEVENT_SIZE_CHANGED:
                case SDL_WINDOWEVENT_MINIMIZED:
                case SDL_WINDOWEVENT_MAXIMIZED:
                case SDL_WINDOWEVENT_RESTORED:
                    UpdateSize();
                    break;
                default:
                    break;
            }
            break;
        case SDL_KEYDOWN: {
            const SDL_Keysym& key = event.key.keysym;
            const bool alt_enter = key.scancode == SDL_SCANCODE_RETURN && (key.mod & KMOD_ALT) != 0;
            if (key.scancode == SDL_SCANCODE_F1 && event.key.repeat == 0) {
                if (editor) {
                    editor.reset();
                } else {
                    OpenEditor({});
                }
            } else if ((key.scancode == SDL_SCANCODE_F11 || alt_enter) && event.key.repeat == 0) {
                const bool full = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
                SDL_SetWindowFullscreen(window, full ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                UpdateSize();
            } else if (key.scancode == SDL_SCANCODE_ESCAPE) {
                Capture(false);
            }
            break;
        }
        case SDL_MOUSEBUTTONDOWN:
            if (!captured) {
                Capture(true);  // the click only gives the window the mouse
            }
            break;
        case SDL_MOUSEMOTION:
            if (captured) {
                moved_x += event.motion.xrel;
                moved_y += event.motion.yrel;
            }
            break;
        default:
            break;
    }
}

void Window::Impl::Capture(bool on) {
    if (captured == on) {
        return;
    }
    captured = on;
    SDL_SetRelativeMouseMode(on ? SDL_TRUE : SDL_FALSE);
    moved_x = 0.0;
    moved_y = 0.0;
}

void Window::Impl::UpdateSize() {
    int width = 0;
    int height = 0;
    if ((SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) == 0) {
        if (options.vulkan) {
            SDL_Vulkan_GetDrawableSize(window, &width, &height);
        } else {
            SDL_GetWindowSize(window, &width, &height);
        }
    }
    size = (std::uint64_t{static_cast<std::uint32_t>(width)} << 32) | static_cast<std::uint32_t>(height);
}

void Window::Impl::OpenEditor(std::string message) {
    Capture(false);
    InputConfig config_now;
    {
        const std::scoped_lock lock(mutex);
        config_now = config;
    }
    Result<std::unique_ptr<Editor>> opened = Editor::Open(options.input_files, config_now, std::move(message));
    if (opened) {
        editor = *std::move(opened);
        last_draw = {};
    }
}

void Window::Impl::UpdateEditor() {
    {
        std::unique_lock lock(mutex);
        if (std::exchange(close_editor, false) || (editor && editor->closed())) {
            editor.reset();
        }
        std::optional<std::string> message = std::exchange(open_editor, std::nullopt);
        if (message && !editor) {
            lock.unlock();
            OpenEditor(*std::move(message));
            lock.lock();
        }
        editor_open = editor != nullptr || open_editor;
    }
    if (!editor) {
        return;
    }
    if (std::optional<InputConfig> changed = editor->TakeChange()) {
        const std::scoped_lock lock(mutex);
        config = *std::move(changed);
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - last_draw >= kEditorFrame) {
        last_draw = now;
        editor->Draw(gamepads ? &*gamepads : nullptr);
    }
}

void Window::Impl::UpdateTitle() {
    std::optional<std::string> now;
    {
        const std::scoped_lock lock(mutex);
        now.swap(title);
    }
    if (now) {
        SDL_SetWindowTitle(window, now->c_str());
    }
}

void Window::Impl::UpdatePad() {
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last_pad).count();
    last_pad = now;
    int count = 0;
    const std::uint8_t* const keys = SDL_GetKeyboardState(&count);
    const bool has_keyboard = SDL_GetKeyboardFocus() == window || SDL_GetKeyboardFocus() == nullptr;
    HostInput input{
        .keys = has_keyboard ? std::span(keys, static_cast<std::size_t>(count)) : std::span<const std::uint8_t>{},
        .mouse_buttons = captured ? SDL_GetMouseState(nullptr, nullptr) : 0U,
        .mouse_dx = seconds > 0.0 ? moved_x / seconds : 0.0,
        .mouse_dy = seconds > 0.0 ? moved_y / seconds : 0.0};
    moved_x = 0.0;
    moved_y = 0.0;
    std::vector<PadState> states;
    std::vector<std::string> guids;
    if (gamepads) {
        const bool binding = editor && editor->capturing();  // the input is the editor's
        for (std::size_t i = 0; i < gamepads->size(); ++i) {
            states.push_back(binding ? PadState{} : gamepads->state(i));
        }
        guids = gamepads->guids();
    }
    std::vector<Rumble> shakes(states.size());  // none for a controller no player has
    std::unique_lock lock(mutex);
    const std::array<int, kPlayerCount> assigned = AssignPads(config, guids);
    for (std::size_t i = 0; i < kPlayerCount; ++i) {
        const Player& player = config.players.at(i);
        const int pad_index = assigned.at(i);
        input.pad = pad_index >= 0 ? &states.at(static_cast<std::size_t>(pad_index)) : nullptr;
        pads.at(i) = player.keyboard || player.mouse || input.pad != nullptr ? std::optional(MapInput(player, input))
                                                                             : std::nullopt;
        if (pad_index >= 0) {
            shakes.at(static_cast<std::size_t>(pad_index)) = player.rumble ? rumble.at(i) : Rumble{};
        }
    }
    lock.unlock();
    for (std::size_t i = 0; gamepads && i < shakes.size(); ++i) {
        gamepads->Shake(i, shakes[i]);
    }
}

Result<std::unique_ptr<Window>> Window::Open(Options options) {
    auto impl = std::make_unique<Impl>();
    impl->config = options.input;
    impl->options = std::move(options);
    std::promise<std::string> opened;
    std::future<std::string> result = opened.get_future();
    impl->thread = std::thread([raw = impl.get(), &opened] { raw->Run(opened); });
    if (std::string error = result.get(); !error.empty()) {
        impl->thread.join();
        return Fail(Errc::kUnsupported, std::format("no window: {}", error));
    }
    return std::unique_ptr<Window>(new Window(std::move(impl)));
}

Window::Window(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Window::~Window() {
    impl_->stop = true;
    impl_->thread.join();
}

std::vector<std::string> Window::vulkan_instance_extensions() const {
    unsigned int count = 0;
    SDL_Vulkan_GetInstanceExtensions(impl_->window, &count, nullptr);
    std::vector<const char*> names(count);
    SDL_Vulkan_GetInstanceExtensions(impl_->window, &count, names.data());
    return {names.begin(), names.begin() + count};
}

Result<std::uint64_t> Window::CreateSurface(void* instance) const {
    VkSurfaceKHR surface{};
    if (SDL_Vulkan_CreateSurface(impl_->window, static_cast<VkInstance>(instance), &surface) != SDL_TRUE) {
        return Fail(Errc::kUnsupported, SdlError("SDL_Vulkan_CreateSurface"));
    }
    return std::bit_cast<std::uint64_t>(surface);
}

std::pair<std::uint32_t, std::uint32_t> Window::size() const {
    const std::uint64_t packed = impl_->size.load();
    return {static_cast<std::uint32_t>(packed >> 32), static_cast<std::uint32_t>(packed)};
}

std::array<std::optional<Pad>, kPlayerCount> Window::pads() const {
    const std::scoped_lock lock(impl_->mutex);
    return impl_->pads;
}

std::vector<PadInfo> Window::connected_pads() const {
    const std::scoped_lock lock(impl_->mutex);
    return impl_->connected;
}

void Window::SetInputConfig(const InputConfig& config) {
    const std::scoped_lock lock(impl_->mutex);
    impl_->config = config;
}

InputConfig Window::input_config() const {
    const std::scoped_lock lock(impl_->mutex);
    return impl_->config;
}

void Window::OpenEditor(std::string message) {
    const std::scoped_lock lock(impl_->mutex);
    impl_->open_editor = std::move(message);
    impl_->close_editor = false;
    impl_->editor_open = true;
}

void Window::CloseEditor() {
    const std::scoped_lock lock(impl_->mutex);
    impl_->open_editor.reset();
    impl_->close_editor = true;
}

bool Window::editor_open() const {
    const std::scoped_lock lock(impl_->mutex);
    return impl_->editor_open;
}

void Window::SetRumble(const std::array<Rumble, kPlayerCount>& rumble) {
    const std::scoped_lock lock(impl_->mutex);
    impl_->rumble = rumble;
}

void Window::SetTitle(std::string title) {
    const std::scoped_lock lock(impl_->mutex);
    impl_->title = std::move(title);
}

bool Window::closed() const { return impl_->closed.load(); }

}  // namespace biwa::window
