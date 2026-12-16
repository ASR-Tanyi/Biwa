// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/game.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "biwa/rt/address_space.h"
#include "biwa/rt/audio.h"
#include "biwa/rt/coverage.h"
#include "biwa/rt/kernel.h"
#include "biwa/rt/loader.h"
#include "biwa/rt/nvn.h"
#include "biwa/rt/report.h"
#include "biwa/window/audio.h"
#include "biwa/window/window.h"
#include "nvn/state.h"
#include "services/services.h"

namespace biwa::rt {
namespace {

constexpr int kExitStart = 2;
constexpr int kExitStopped = 3;
constexpr std::uint64_t kReturn = 0xFFFF'FFFF'FFFF'F000;  // where the first module's entry returns to
constexpr std::string_view kUsage =
    "usage: <game> [--interp] [--headless] [--present-mode fifo|mailbox|immediate] [--audio-dump <file.wav>]\n"
    "              <work>\n";

std::optional<gpu::PresentMode> PresentModeNamed(std::string_view name) {
    if (name == "fifo") {
        return gpu::PresentMode::kFifo;
    }
    if (name == "mailbox") {
        return gpu::PresentMode::kMailbox;
    }
    if (name == "immediate") {
        return gpu::PresentMode::kImmediate;
    }
    return std::nullopt;
}

// Player 1's controller from the window's keyboard and mouse, pushed into hid at the window's rate
// while the game runs; closing the window ends the process.
class WindowInput {
   public:
    WindowInput(Kernel& kernel, const window::Window& shown, std::ostream& err)
        : thread_([this, &kernel, &shown, &err] {
              constexpr std::chrono::microseconds kPeriod{8'333};
              auto next = std::chrono::steady_clock::now();
              while (!stop_.load()) {
                  if (shown.closed()) {
                      err << "biwa: the window was closed\n";
                      err.flush();
                      std::fflush(nullptr);
                      std::_Exit(0);
                  }
                  const window::Pad pad = shown.pad();
                  services::PushNpadInput(kernel, {.buttons = pad.buttons,
                                                   .stick_l_x = pad.stick_l_x,
                                                   .stick_l_y = pad.stick_l_y,
                                                   .stick_r_x = pad.stick_r_x,
                                                   .stick_r_y = pad.stick_r_y});
                  next += kPeriod;
                  std::this_thread::sleep_until(next);
              }
          }) {}
    ~WindowInput() {
        stop_ = true;
        thread_.join();
    }
    WindowInput(const WindowInput&) = delete;
    WindowInput& operator=(const WindowInput&) = delete;
    WindowInput(WindowInput&&) = delete;
    WindowInput& operator=(WindowInput&&) = delete;

   private:
    std::atomic<bool> stop_ = false;
    std::thread thread_;
};

// The audio outputs of a run, installed as one while it lasts.
class AudioOutputs final : public AudioOutput {
   public:
    AudioOutputs() = default;
    ~AudioOutputs() override { InstallAudioOutput(nullptr); }
    AudioOutputs(const AudioOutputs&) = delete;
    AudioOutputs& operator=(const AudioOutputs&) = delete;
    AudioOutputs(AudioOutputs&&) = delete;
    AudioOutputs& operator=(AudioOutputs&&) = delete;

    void Add(std::unique_ptr<AudioOutput> output) {
        InstallAudioOutput(nullptr);
        outputs_.push_back(std::move(output));
        InstallAudioOutput(this);
    }
    void Write(std::span<const std::int16_t> frames) override {
        for (const std::unique_ptr<AudioOutput>& output : outputs_) {
            output->Write(frames);
        }
    }

   private:
    std::vector<std::unique_ptr<AudioOutput>> outputs_;
};

// The host's audio device as an audio output: what the game outputs is played.
class DeviceOutput final : public AudioOutput {
   public:
    explicit DeviceOutput(std::unique_ptr<window::AudioDevice> device) : device_(std::move(device)) {}
    void Write(std::span<const std::int16_t> frames) override { device_->Queue(frames); }

   private:
    std::unique_ptr<window::AudioDevice> device_;
};

}  // namespace

int RunGame(const GameTables& tables, std::span<const std::string_view> args, std::ostream& err) {
    bool interpret = false;
    bool headless = false;
    gpu::PresentMode present_mode = gpu::PresentMode::kFifo;
    std::filesystem::path audio_dump;
    std::filesystem::path work;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--interp") {
            interpret = true;
        } else if (arg == "--headless") {
            headless = true;
        } else if (const std::optional<gpu::PresentMode> mode =
                       arg == "--present-mode" && i + 1 < args.size() ? PresentModeNamed(args[i + 1]) : std::nullopt;
                   mode) {
            present_mode = *mode;
            ++i;
        } else if (arg == "--audio-dump" && i + 1 < args.size()) {
            audio_dump = std::filesystem::path(std::u8string(args[i + 1].begin(), args[i + 1].end()));
            ++i;
        } else if (work.empty() && !arg.starts_with('-')) {
            work = std::filesystem::path(std::u8string(arg.begin(), arg.end()));
        } else {
            err << std::format("biwa: unexpected argument '{}'\n{}", arg, kUsage);
            return kExitStart;
        }
    }
    if (work.empty() || tables.modules.empty()) {
        err << kUsage;
        return kExitStart;
    }
    const auto fail = [&](const Error& error) {
        err << "biwa: " << error.message() << '\n';
        return kExitStart;
    };

    Result<std::byte*> window = GuestWindow();
    if (!window) {
        return fail(window.error());
    }
#if defined(_WIN32) && !defined(BIWA_GUEST_OFFSET)
    if (!WindowReservedBeforeMain()) {
        return fail(
            Error(Errc::kInternal, "the executable's TLS callback did not reserve the guest window before main"));
    }
#endif
    Result<ProcessInfo> process = ReadProcessInfo(work);
    if (!process) {
        return fail(process.error());
    }
    std::vector<ModuleFile> files;
    for (const BiwaModule& module : tables.modules) {
        Result<ModuleFile> file = ReadModuleFile(work, module.name);
        if (!file) {
            return fail(file.error());
        }
        files.push_back(std::move(*file));
    }
    Kernel kernel(*process);
    if (Status loaded = LoadModules(kernel, tables.modules, files, tables.patches); !loaded) {
        return fail(loaded.error());
    }
    // The game's audio output: the host's audio device unless the run is headless (opened before
    // the window: SDL's subsystems start one at a time), and a WAV file if one is given.
    AudioOutputs audio;
    if (!headless) {
        Result<std::unique_ptr<window::AudioDevice>> device = window::AudioDevice::Open();
        if (device) {
            audio.Add(std::make_unique<DeviceOutput>(std::move(*device)));
        } else {
            err << std::format("biwa: {}; running without sound\n", device.error().message());
        }
    }
    if (!audio_dump.empty()) {
        Result<std::unique_ptr<WavFile>> created = WavFile::Create(audio_dump);
        if (!created) {
            return fail(created.error());
        }
        audio.Add(std::move(*created));
    }
    // The window, unless the run is headless or the host has no display (frames are then kept as
    // the GPU's last frame, as tests read them).
    std::unique_ptr<window::Window> shown;
    if (!headless) {
        Result<std::unique_ptr<window::Window>> opened = window::Window::Open({.title = "Biwa"});
        if (opened) {
            shown = std::move(*opened);
        } else {
            err << std::format("biwa: {}; running without one\n", opened.error().message());
        }
    }
    Result<std::unique_ptr<nvn::Nvn>> graphics = nvn::Nvn::Create(kernel);
    if (!graphics) {
        return fail(graphics.error());
    }
    nvn::InstallNvn(graphics->get());
    if (shown) {
        window::Window* const surface_of = shown.get();
        (*graphics)->state().gpu_options = {
            .surface =
                gpu::Surface{.instance_extensions = shown->vulkan_instance_extensions(),
                             .create = [surface_of](void* instance) { return surface_of->CreateSurface(instance); },
                             .size = [surface_of] { return surface_of->size(); }},
            .present_mode = present_mode};
    }
    std::optional<WindowInput> input;
    if (shown) {
        input.emplace(kernel, *shown, err);
    }
    Code code = tables.code;
    if (interpret) {
        code.functions = tables.takeovers;
        code.resume_sites = {};
    }
    SetCode(code);
    // Where the lifted code's run starts the interpreter, for the next biwa build (on the
    // interpreter alone every function would be such a start).
    if (!interpret) {
        WriteCoverageAsFound(work / "coverage", tables.modules, &err);
    }
    SetReportGame(tables.modules, tables.code.functions, tables.symbols);
    InstallFaultReports();
    BiwaCpu c{};
    if (Result<std::shared_ptr<Thread>> thread = kernel.StartMainThread(tables.modules.front().base, c); !thread) {
        return fail(thread.error());
    }
    c.x[30] = kReturn;
    InstallKernel(&kernel);
    int code_out = 0;
    try {
        Run(c, kReturn);
        code_out = static_cast<int>(c.x[0] & 0xFF);
    } catch (const GuestStop& stop) {
        if (stop.kind == GuestStop::Kind::kExitThread) {
            kernel.ExitMainThread();  // the process ends with its last thread
        } else if (stop.kind != GuestStop::Kind::kExit) {
            ReportText text;
            WriteStopReport(text, stop, c, CurrentThreadId());
            err << text.view();
            code_out = kExitStopped;
        }
    }
    if (kernel.RunningThreads() != 0) {  // svcExitProcess ends every thread; so does a stop
        err.flush();
        std::fflush(nullptr);
        std::_Exit(code_out);
    }
    StopWritingCoverage();
    InstallKernel(nullptr);
    nvn::InstallNvn(nullptr);
    return code_out;
}

}  // namespace biwa::rt

extern "C" int biwa_run_game(int argc, char** argv, const BiwaGame* game) {
    const std::span<char*> given(argv, static_cast<std::size_t>(argc));
    std::vector<std::string_view> args;
    for (std::size_t i = 1; i < given.size(); ++i) {
        args.emplace_back(given[i]);
    }
    const biwa::rt::GameTables tables{.modules = std::span(game->modules, game->modules_count),
                                      .code = {.functions = std::span(game->functions, game->functions_count),
                                               .hooks = std::span(game->hooks, game->hooks_count),
                                               .strict_fp = game->strict_fp != 0,
                                               .resume_sites = std::span(game->resume_sites, game->resume_sites_count)},
                                      .patches = std::span(game->patches, game->patches_count),
                                      .symbols = std::span(game->symbols, game->symbols_count),
                                      .takeovers = std::span(game->takeovers, game->takeovers_count)};
    return biwa::rt::RunGame(tables, args, std::cerr);
}
