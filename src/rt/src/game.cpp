// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/game.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <thread>
#include <vector>

#include "before_exit.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/audio.h"
#include "biwa/rt/coverage.h"
#include "biwa/rt/kernel.h"
#include "biwa/rt/loader.h"
#include "biwa/rt/nvn.h"
#include "biwa/rt/report.h"
#include "biwa/shader/cache.h"
#include "biwa/window/audio.h"
#include "biwa/window/host.h"
#include "biwa/window/window.h"
#include "call_times.h"
#include "nvn/gpu_passes.h"
#include "nvn/live_text.h"
#include "nvn/state.h"
#include "services/fonts.h"
#include "services/services.h"
#include "settings.h"

namespace biwa::rt {
namespace {

constexpr int kExitStart = 2;
constexpr int kExitStopped = 3;
constexpr std::uint64_t kReturn = 0xFFFF'FFFF'FFFF'F000;  // where the first module's entry returns to
constexpr std::string_view kUsage =
    "usage: <game> [--interp] [--headless] [--present-mode fifo|mailbox|immediate] [--audio-dump <file.wav>]\n"
    "              [--stats] [--language auto|<code>] [--docked|--handheld] [--fonts <folder>] <work>\n"
    "       <code>: ja en-US en-GB fr fr-CA es es-419 de it nl pt pt-BR ru ko zh-Hans zh-Hant\n";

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

// The players' controllers from the window's keyboard, mouse and game controllers, pushed into hid
// at the window's rate while the game runs, and the vibrations it asks for back; closing the window ends the process.
class WindowInput {
   public:
    WindowInput(Kernel& kernel, window::Window& shown, std::ostream& err)
        : thread_([this, &kernel, &shown, &err] {
              constexpr std::chrono::microseconds kPeriod{8'333};
              auto next = std::chrono::steady_clock::now();
              while (!stop_.load()) {
                  if (shown.closed()) {
                      err << "biwa: the window was closed\n";
                      err.flush();
                      BeforeExit();
                      std::fflush(nullptr);
                      std::_Exit(0);
                  }
                  const std::array<std::optional<window::Pad>, window::kPlayerCount> pads = shown.pads();
                  std::array<std::optional<services::NpadInput>, window::kPlayerCount> inputs;
                  for (std::size_t i = 0; i < pads.size(); ++i) {
                      if (const std::optional<window::Pad>& pad = pads.at(i)) {
                          inputs.at(i) = services::NpadInput{.buttons = pad->buttons,
                                                             .stick_l_x = pad->stick_l_x,
                                                             .stick_l_y = pad->stick_l_y,
                                                             .stick_r_x = pad->stick_r_x,
                                                             .stick_r_y = pad->stick_r_y};
                      }
                  }
                  services::PushNpadInputs(kernel, 0, inputs);
                  std::array<window::Rumble, window::kPlayerCount> rumble;
                  std::ranges::transform(services::PlayersVibration(kernel), rumble.begin(), [](const auto& asked) {
                      return window::Rumble{.low = asked.low, .high = asked.high};
                  });
                  shown.SetRumble(rumble);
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

// The key-map editor as the screen the controller applet opens.
class WindowControllerScreen final : public ControllerScreen {
   public:
    explicit WindowControllerScreen(window::Window& shown) : shown_(shown) {}
    void Open(const std::string& message) override { shown_.OpenEditor(message); }
    void Close() override { shown_.CloseEditor(); }
    [[nodiscard]] bool IsOpen() const override { return shown_.editor_open(); }

   private:
    window::Window& shown_;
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

// The window's title beside the game's name: how many of the last runs' pipelines are made while the
// workers make them, and with --stats, each second, how the game runs where the player is and the
// run's time, by which the log's lines are found. The window's own thread sets it (SetTitle).
class TitleReporter {
   public:
    TitleReporter(nvn::Nvn& graphics, window::Window& shown, std::string name, bool stats)
        : graphics_(graphics), window_(shown), name_(std::move(name)), stats_(stats), thread_([this] { Report(); }) {}
    ~TitleReporter() {
        {
            const std::scoped_lock lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        thread_.join();
    }
    TitleReporter(const TitleReporter&) = delete;
    TitleReporter& operator=(const TitleReporter&) = delete;
    TitleReporter(TitleReporter&&) = delete;
    TitleReporter& operator=(TitleReporter&&) = delete;

   private:
    static constexpr std::chrono::milliseconds kEvery{250};
    static constexpr std::chrono::seconds kLiveEvery{1};

    struct Live {
        std::chrono::steady_clock::time_point at;
        std::array<std::uint64_t, 4> by_interval{};
        std::uint64_t gpu_ns = 0;
    };
    // How the game ran since `last`, which becomes now.
    [[nodiscard]] std::string Running(Live& last) const {
        Live now{.at = std::chrono::steady_clock::now()};
        {
            nvn::State& state = graphics_.state();
            const std::scoped_lock lock(state.mutex);
            now.by_interval = state.presents_by_interval;
        }
        // Not under NVN's lock: the device's own may be held while a submission is recorded.
        const gpu::Device* const device = graphics_.state().gpu_made.load();
        now.gpu_ns = device != nullptr ? device->stats().gpu_ns : 0;
        std::array<std::uint64_t, 4> shown{};
        std::ranges::transform(now.by_interval, last.by_interval, shown.begin(), std::minus{});
        std::string text = std::format(
            "{} | {}",
            nvn::LiveText(shown, std::chrono::duration<double>(now.at - last.at).count(), now.gpu_ns - last.gpu_ns),
            nvn::RunTime(now.at - start_));
        last = now;
        return text;
    }

    void Report() {
        Live live{.at = start_};
        std::string running;
        std::string shown = name_;
        std::unique_lock lock(mutex_);
        while (!wake_.wait_for(lock, kEvery, [this] { return stopping_; })) {
            const gpu::Device* const device = graphics_.state().gpu_made.load();
            const gpu::Device::Ahead ahead = device != nullptr ? device->pipelines_ahead() : gpu::Device::Ahead{};
            if (stats_ && std::chrono::steady_clock::now() - live.at >= kLiveEvery) {
                running = Running(live);
            }
            std::string title = name_;
            for (const std::string& part : {nvn::PreparingText(ahead.made, ahead.recorded), running}) {
                title += part.empty() ? "" : " | " + part;
            }
            if (title != shown) {
                window_.SetTitle(title);
                shown = std::move(title);
            }
            if (!stats_ && device != nullptr && ahead.made >= ahead.recorded) {
                return;  // the name alone from now on
            }
        }
    }

    nvn::Nvn& graphics_;
    window::Window& window_;
    const std::string name_;
    const bool stats_;
    const std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;  // guarded by mutex_
    std::thread thread_;     // last: it reads the members above
};

// --stats: every 5 seconds, what the run did in them, on the error output: the frames presented
// (the game's speed against the console's 60 a second), what the GPU device did (submissions, the
// host time waiting for the last submission before the next, the pools' bytes copied in before
// submissions and the time it took, the bytes copied back), and the audio clock's frames (200 a
// second in real time) with the audio device's queue and the samples it dropped.
class StatsReporter {
   public:
    StatsReporter(nvn::Nvn& graphics, const window::AudioDevice* device, std::ostream& err)
        : graphics_(graphics), device_(device), err_(err), thread_([this] { Report(); }) {
        CallTimes::Get().Start();
    }
    ~StatsReporter() {
        {
            const std::scoped_lock lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        thread_.join();
    }
    StatsReporter(const StatsReporter&) = delete;
    StatsReporter& operator=(const StatsReporter&) = delete;
    StatsReporter(StatsReporter&&) = delete;
    StatsReporter& operator=(StatsReporter&&) = delete;

   private:
    static constexpr std::chrono::seconds kEvery{5};

    [[nodiscard]] gpu::Device::Stats GpuStats() const {
        const gpu::Device* const device = graphics_.state().gpu_made.load();
        return device != nullptr ? device->stats() : gpu::Device::Stats{};
    }
    // The passes since the last look: none the first time, from when they are timed.
    [[nodiscard]] std::vector<gpu::Device::Pass> GpuPasses() const {
        gpu::Device* const device = graphics_.state().gpu_made.load();
        if (device == nullptr) {
            return {};
        }
        if (const Status timed = device->TimePasses(); !timed) {
            err_ << "biwa: " << timed.error().message() << '\n';
        }
        return device->TakePasses();
    }
    struct Presents {
        std::array<std::uint64_t, 4> by_interval{};
        std::uint64_t sleep_ns = 0;
        std::uint64_t behind_ns = 0;        // Submissions::waited_ns
        std::uint64_t display_wait_ns = 0;  // Device::HostTimes'
        std::uint64_t show_ns = 0;
        std::uint64_t display_filled = 0;      // State's
        nvn::FrameTimes::Summary frame_times;  // since the last look
        nvn::FrameParts frame_parts;
    };
    [[nodiscard]] Presents PresentStats() const {
        nvn::State& state = graphics_.state();
        const std::scoped_lock lock(state.mutex);
        const gpu::Device::HostTimes times =
            state.submissions ? state.submissions->host_times() : gpu::Device::HostTimes{};
        return {.by_interval = state.presents_by_interval,
                .sleep_ns = state.vsync_sleep_ns.load(),
                .behind_ns = state.submissions ? state.submissions->waited_ns() : 0,
                .display_wait_ns = times.display_wait_ns,
                .show_ns = times.show_ns,
                .display_filled = state.display_filled,
                .frame_times = state.frame_times.Take(),
                .frame_parts = std::exchange(state.frame_parts, {})};
    }

    void Report() {
        gpu::Device::Stats gpu_before = GpuStats();
        Presents presents_before = PresentStats();
        std::uint64_t audio_before = AudioFramesRendered();
        std::uint64_t dropped_before = device_ != nullptr ? device_->dropped() : 0;
        auto before = std::chrono::steady_clock::now();
        std::unique_lock lock(mutex_);
        while (!wake_.wait_for(lock, kEvery, [this] { return stopping_; })) {
            const auto now = std::chrono::steady_clock::now();
            const double seconds = std::chrono::duration<double>(now - before).count();
            const gpu::Device::Stats gpu_now = GpuStats();
            const Presents presents_now = PresentStats();
            const std::uint64_t audio_now = AudioFramesRendered();
            const std::uint64_t dropped_now = device_ != nullptr ? device_->dropped() : 0;
            const auto per_second = [&](std::uint64_t after, std::uint64_t earlier) {
                return static_cast<double>(after - earlier) / seconds;
            };
            const double presents = per_second(gpu_now.presents, gpu_before.presents);
            std::string line = std::format(
                "biwa: stats: at {}, {:.1f} frames/s ({:.0f}% of 60); GPU: {:.1f} submissions/s, waiting {:.0f} ms/s "
                "for the last, copying {:.0f} MB/s of pools in {:.0f} ms/s, {:.1f} MB/s back; audio: {:.1f} frames/s",
                nvn::RunTime(now - start_), presents, presents * 100 / 60,
                per_second(gpu_now.submissions, gpu_before.submissions),
                per_second(gpu_now.wait_ns, gpu_before.wait_ns) / 1e6,
                per_second(gpu_now.pool_bytes_in, gpu_before.pool_bytes_in) / 1e6,
                per_second(gpu_now.pool_copy_ns, gpu_before.pool_copy_ns) / 1e6,
                per_second(gpu_now.bytes_back, gpu_before.bytes_back) / 1e6, per_second(audio_now, audio_before));
            if (device_ != nullptr) {
                line += std::format(", {} samples queued, {} dropped", device_->queued(), dropped_now - dropped_before);
            }
            // A frame a vsync late now and then, or frames that stall?
            const auto milliseconds = [](nvn::FrameTimes::Time time) {
                return std::chrono::duration<double, std::milli>(time).count();
            };
            line +=
                std::format("; frame time: 99% within {:.1f} ms, worst {:.1f} ms",
                            milliseconds(presents_now.frame_times.p99), milliseconds(presents_now.frame_times.worst));
            // How the game paces itself: the present intervals it asked for (vsyncs a frame), and the
            // time the game slept for vsync, the frame's spare time.
            line += std::format("; presents at interval 0/1/2/more: {}/{}/{}/{}, sleeping {:.0f} ms/s for vsync",
                                presents_now.by_interval[0] - presents_before.by_interval[0],
                                presents_now.by_interval[1] - presents_before.by_interval[1],
                                presents_now.by_interval[2] - presents_before.by_interval[2],
                                presents_now.by_interval[3] - presents_before.by_interval[3],
                                per_second(presents_now.sleep_ns, presents_before.sleep_ns) / 1e6);
            // The host's display: what its queue holds up, and the frames begun later to shorten it.
            line += std::format(
                "; waiting for the display {:.1f} ms/s, and handing it frames {:.1f} ms/s; {} frames begun a vsync "
                "later as its queue was full",
                per_second(presents_now.display_wait_ns, presents_before.display_wait_ns) / 1e6,
                per_second(presents_now.show_ns, presents_before.show_ns) / 1e6,
                presents_now.display_filled - presents_before.display_filled);
            // Where a frame's time goes: the GPU's running and the host's recording and hashing, in
            // ms/s, and what a frame asks of the GPU.
            const double frames = std::max(presents * seconds, 1.0);
            const auto per_frame = [&](std::uint64_t after, std::uint64_t earlier) {
                return static_cast<double>(after - earlier) / frames;
            };
            line += presents_now.frame_parts.Text(frames);
            line += presents_now.frame_parts.WaitText(frames);
            line += std::format(
                "; GPU busy {:.0f} ms/s (and {:.0f} waiting for the window's image), recording {:.0f} ms/s on its "
                "own thread (which the game waited for {:.0f} ms/s), hashing "
                "textures {:.0f} ms/s ({:.0f} MB/s, and {:.0f} MB/s in constant pools not hashed), {} of them changed; "
                "a frame: "
                "{:.0f} draws, {:.0f} dispatches, {:.0f} renderings, {:.0f} barriers, {:.1f} copies of render targets "
                "({:.1f} of depth, {:.1f} MB), {:.1f} depth targets sampled in place, {:.1f} uploads ({:.1f} MB, "
                "{:.1f} "
                "of it decoded, {:.1f} decoded before; {:.1f} MB decoded by the GPU), {:.1f} uniform buffers read with "
                "none bound",
                per_second(gpu_now.gpu_ns, gpu_before.gpu_ns) / 1e6,
                per_second(gpu_now.image_wait_ns, gpu_before.image_wait_ns) / 1e6,
                per_second(gpu_now.record_ns, gpu_before.record_ns) / 1e6,
                per_second(presents_now.behind_ns, presents_before.behind_ns) / 1e6,
                per_second(gpu_now.hash_ns, gpu_before.hash_ns) / 1e6,
                per_second(gpu_now.hashed_bytes, gpu_before.hashed_bytes) / 1e6,
                per_second(gpu_now.constant_bytes, gpu_before.constant_bytes) / 1e6,
                gpu_now.textures_changed - gpu_before.textures_changed, per_frame(gpu_now.draws, gpu_before.draws),
                per_frame(gpu_now.dispatches, gpu_before.dispatches),
                per_frame(gpu_now.renderings, gpu_before.renderings), per_frame(gpu_now.barriers, gpu_before.barriers),
                per_frame(gpu_now.target_copies, gpu_before.target_copies),
                per_frame(gpu_now.depth_target_copies, gpu_before.depth_target_copies),
                per_frame(gpu_now.target_copy_bytes, gpu_before.target_copy_bytes) / 1e6,
                per_frame(gpu_now.targets_in_place, gpu_before.targets_in_place),
                per_frame(gpu_now.uploads, gpu_before.uploads),
                per_frame(gpu_now.upload_bytes, gpu_before.upload_bytes) / 1e6,
                per_frame(gpu_now.decoded_bytes, gpu_before.decoded_bytes) / 1e6,
                per_frame(gpu_now.kept_bytes, gpu_before.kept_bytes) / 1e6,
                per_frame(gpu_now.device_decoded_bytes, gpu_before.device_decoded_bytes) / 1e6,
                per_frame(gpu_now.uniforms_unbound, gpu_before.uniforms_unbound));
            // Renderings that only go on with the last one's targets, by what ended it.
            const auto restarts = [&](gpu::Device::Stats::Restart why) {
                const auto i = static_cast<std::size_t>(why);
                return per_frame(gpu_now.restarts.at(i), gpu_before.restarts.at(i));
            };
            using Restart = gpu::Device::Stats::Restart;
            line += std::format(
                "; renderings begun again on the same targets, a frame, after: buffer updates {:.1f}, barriers {:.1f}, "
                "dispatches {:.1f}, transfers {:.1f}, layouts {:.1f}, target copies {:.1f}, depth layouts {:.1f}, "
                "other targets {:.1f}",
                restarts(Restart::kUpdate), restarts(Restart::kBarrier), restarts(Restart::kDispatch),
                restarts(Restart::kTransfer), restarts(Restart::kLayout), restarts(Restart::kTargetCopy),
                restarts(Restart::kDepthLayout), restarts(Restart::kTargets));
            // What the device holds now: growing from line to line in one place is a leak.
            const auto megabytes = [](std::uint64_t bytes) { return static_cast<double>(bytes) / 1e6; };
            line += std::format(
                "; GPU memory: {} textures ({:.0f} MB) with {} views, {} copies of render targets held ({:.0f} MB), "
                "{} buffers ({:.0f} MB, and {:.0f} MB of the game's)",
                gpu_now.textures, megabytes(gpu_now.texture_bytes), gpu_now.texture_views, gpu_now.held_target_copies,
                megabytes(gpu_now.held_target_copy_bytes), gpu_now.buffers, megabytes(gpu_now.buffer_bytes),
                megabytes(gpu_now.imported_bytes));
            line += std::format(", {} allocations of {} the device allows", gpu_now.memory_allocations,
                                gpu_now.most_memory_allocations);
            if (gpu_now.device_memory_budget != 0) {
                line += std::format(", {:.0f} of {:.0f} MB used", megabytes(gpu_now.device_memory_used),
                                    megabytes(gpu_now.device_memory_budget));
            }
            line += std::format("; {:.0f} MB of decoded textures kept", megabytes(gpu_now.decoded_held_bytes));
            if (const std::shared_ptr<shader::TranslationCache> cache = graphics_.state().shader_cache) {
                const shader::TranslationCache::Stats shaders = cache->stats();
                line += std::format("; shaders (so far): {} translated in {:.0f} ms, {} from the cache", shaders.misses,
                                    static_cast<double>(shaders.translate_ns) / 1e6, shaders.hits);
            }
            line += std::format(
                "; pipelines (so far): {} of {} recorded made ahead ({} failed), {} made for draws ({} linked) in "
                "{:.0f} ms of "
                "threads' time, draws waited {:.0f} ms for pipelines; shader stages compiled ahead: {} in {:.0f} ms of "
                "threads' time, {} to come",
                gpu_now.pipelines_ahead, gpu_now.pipelines_recorded, gpu_now.pipelines_ahead_failed,
                gpu_now.pipelines_at_draws, gpu_now.pipelines_linked,
                static_cast<double>(gpu_now.pipeline_compile_ns) / 1e6,
                static_cast<double>(gpu_now.pipeline_wait_ns) / 1e6, gpu_now.stages_ahead,
                static_cast<double>(gpu_now.stages_ahead_ns) / 1e6, gpu_now.stages_left);
            line += '\n';
            // By pass where the GPU takes half of a frame at the console's 60 a second or more.
            const std::vector<gpu::Device::Pass> passes = GpuPasses();
            if (!passes.empty() && per_frame(gpu_now.gpu_ns, gpu_before.gpu_ns) >= 8e6) {
                line += nvn::GpuPasses(passes, frames) + '\n';
            }
            err_ << line << std::flush;
            gpu_before = gpu_now;
            presents_before = presents_now;
            audio_before = audio_now;
            dropped_before = dropped_now;
            before = now;
        }
    }

    nvn::Nvn& graphics_;
    const window::AudioDevice* const device_;
    std::ostream& err_;
    const std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;  // guarded by mutex_
    std::thread thread_;     // last: it reads the members above
};

}  // namespace

namespace {

// The console as the user set it, for the services: said in a line where it is not the default.
Status SetConsole(const Settings& settings, std::uint32_t supported, SystemState& system, std::ostream& err) {
    system.docked = settings.docked;
    system.language = kDefaultLanguage;
    if (settings.language == kAutoLanguage) {
        system.language = LanguageFor(window::PreferredLocales());
    } else {
        system.language = *std::ranges::find(kLanguageCodes, settings.language);
    }
    system.game_language = GameLanguage(system.language, supported);
    if (settings.fonts) {
        Result<SharedFonts> fonts = services::LoadFonts(*settings.fonts);
        if (!fonts) {
            return std::unexpected(std::move(fonts).error());
        }
        system.fonts = *std::move(fonts);
    }
    err << std::format("biwa: language {}{}, {}, {} of the console's {} fonts the user's\n", system.game_language,
                       system.game_language == system.language ? "" : std::format(" (for {})", system.language),
                       settings.docked ? "docked" : "handheld",
                       std::ranges::count_if(system.fonts, [](const auto& font) { return font != nullptr; }),
                       kFontTypes);
    if (services::LacksFont(system.game_language, system.fonts)) {
        err << "biwa: no font of the user's for that language: text a game writes in the console's fonts may show "
               "as empty squares (\"Fonts\" in the README)\n";
    }
    return {};
}

}  // namespace

int RunGame(const GameTables& tables, std::span<const std::string_view> args, std::ostream& err) {
    bool interpret = false;
    bool headless = false;
    gpu::PresentMode present_mode = gpu::PresentMode::kFifo;
    std::filesystem::path audio_dump;
    bool stats = false;
    std::optional<std::string> language;
    std::optional<bool> docked;
    std::optional<std::filesystem::path> fonts;
    std::filesystem::path work;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--interp") {
            interpret = true;
        } else if (arg == "--headless") {
            headless = true;
        } else if (arg == "--stats") {
            stats = true;
        } else if (const std::optional<gpu::PresentMode> mode =
                       arg == "--present-mode" && i + 1 < args.size() ? PresentModeNamed(args[i + 1]) : std::nullopt;
                   mode) {
            present_mode = *mode;
            ++i;
        } else if (arg == "--language" && i + 1 < args.size()) {
            language = args[++i];
            if (!IsLanguage(*language)) {
                err << std::format("biwa: '{}' is no language of the console's\n{}", *language, kUsage);
                return kExitStart;
            }
        } else if (arg == "--docked" || arg == "--handheld") {
            docked = arg == "--docked";
        } else if (arg == "--fonts" && i + 1 < args.size()) {
            fonts = std::filesystem::path(std::u8string(args[i + 1].begin(), args[i + 1].end()));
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
    // What the user sets of the console, the command line last.
    Result<Settings> settings = LoadSettings(window::GlobalConfigFolder(), work);
    if (!settings) {
        return fail(settings.error());
    }
    settings->language = language.value_or(settings->language);
    settings->docked = docked.value_or(settings->docked);
    if (fonts) {
        settings->fonts = *std::move(fonts);
    }
    Kernel kernel(*process);
    if (Status set = SetConsole(*settings, SupportedLanguages(work), kernel.system(), err); !set) {
        return fail(set.error());
    }
    if (Status loaded = LoadModules(kernel, tables.modules, files, tables.patches); !loaded) {
        return fail(loaded.error());
    }
    // The game's audio output: the host's audio device unless the run is headless (opened before
    // the window: SDL's subsystems start one at a time), and a WAV file if one is given.
    AudioOutputs audio;
    const window::AudioDevice* audio_device = nullptr;
    if (!headless) {
        Result<std::unique_ptr<window::AudioDevice>> device = window::AudioDevice::Open();
        if (device) {
            audio_device = device->get();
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
    const std::string game_name(tables.name.empty() ? "Biwa" : tables.name);
    // The window, unless the run is headless or the host has no display (frames are then kept as
    // the GPU's last frame, as tests read them).
    std::unique_ptr<window::Window> shown;
    if (!headless) {
        // The key map: the defaults, the global file's and the game's (work/input.json) on top.
        Result<window::InputConfig> config =
            window::LoadInputConfig(window::GlobalInputConfigPath(), work / "input.json");
        if (!config) {
            err << std::format("biwa: {}; the default key map is used\n", config.error().message());
            config = window::DefaultInputConfig();
        }
        Result<std::unique_ptr<window::Window>> opened = window::Window::Open(
            {.title = game_name,
             .input = *config,
             .input_files = {.global = window::GlobalInputConfigPath(), .game = work / "input.json"}});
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
    // The game's shaders, translated, kept in the work folder for the next run.
    (*graphics)->state().shader_cache = std::make_shared<shader::TranslationCache>(work / "cache" / "shaders.bin");
    if (const std::string problem = (*graphics)->state().shader_cache->problem(); !problem.empty()) {
        err << std::format("biwa: shader cache: {}\n", problem);
    }
    if (shown) {
        window::Window* const surface_of = shown.get();
        (*graphics)->state().gpu_options.surface =
            gpu::Surface{.instance_extensions = shown->vulkan_instance_extensions(),
                         .create = [surface_of](void* instance) { return surface_of->CreateSurface(instance); },
                         .size = [surface_of] { return surface_of->size(); }};
        (*graphics)->state().gpu_options.present_mode = present_mode;
    }
    // The device's caches, kept in the work folder for the next run and written before it ends.
    (*graphics)->state().gpu_options.cache_dir = work / "cache";
    SetBeforeExit([&state = (*graphics)->state()] {
        if (gpu::Device* const made = state.gpu_made.load(); made != nullptr) {
            made->SaveCaches();
        }
    });
    std::optional<WindowInput> input;
    if (shown) {
        input.emplace(kernel, *shown, err);
        kernel.system().controller_screen = std::make_shared<WindowControllerScreen>(*shown);
    }
    std::optional<StatsReporter> reporter;
    if (stats) {
        reporter.emplace(**graphics, audio_device, err);
    }
    std::optional<TitleReporter> title;
    if (shown) {
        title.emplace(**graphics, *shown, game_name, stats);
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
    // What the device could not do of the last submissions, which no later call was there to tell.
    if (code_out != kExitStopped) {
        nvn::Submissions* submissions = nullptr;
        {
            const std::scoped_lock lock((*graphics)->state().mutex);
            submissions = (*graphics)->state().submissions.get();
        }
        if (const Status all = submissions != nullptr ? submissions->Finish() : Status{}; !all) {
            ReportText text;
            WriteStopReport(text, GuestStop(GuestStop::Kind::kNvn, 0, c.pc, "[nvn] " + all.error().message()), c,
                            CurrentThreadId());
            err << text.view();
            code_out = kExitStopped;
        }
    }
    if (kernel.RunningThreads() != 0) {  // svcExitProcess ends every thread; so does a stop
        err.flush();
        BeforeExit();
        std::fflush(nullptr);
        std::_Exit(code_out);
    }
    SetBeforeExit({});  // the device writes its caches as it ends
    StopWritingCoverage();
    InstallKernel(nullptr);
    nvn::InstallNvn(nullptr);
    return code_out;
}

}  // namespace biwa::rt

extern "C" int biwa_run_game(int argc, char** argv, const BiwaGame* game, const char* name) {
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
                                      .takeovers = std::span(game->takeovers, game->takeovers_count),
                                      .name = name};
    return biwa::rt::RunGame(tables, args, std::cerr);
}
