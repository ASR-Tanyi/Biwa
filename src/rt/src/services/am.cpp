// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// appletOE, the applet manager as an application sees it: the application proxy and the
// interfaces it gives out. The application is in focus, in the foreground, and docked or handheld
// as the system is (the same state apm reports); its messages wait in a queue whose event is
// signaled while one is there. Its launch parameters hold what the launcher leaves for a game that
// needs a user: the account it preselected, the console's one user (biwa/rt/system.h).

#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include "biwa/rt/kernel.h"
#include "biwa/rt/system.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

constexpr std::uint32_t kModuleAm = 128;
constexpr std::uint32_t kResultNoDataInChannel = MakeResult(kModuleAm, 2);
constexpr std::uint32_t kResultNoMessage = MakeResult(kModuleAm, 3);

// Launch parameter kinds (PopLaunchParameter).
constexpr std::uint32_t kLaunchUserChannel = 1;
constexpr std::uint32_t kLaunchPreselectedUser = 2;

// The launcher's account preselection: magic, whether a user is selected, the user's ID, padding.
constexpr std::uint32_t kPreselectedUserMagic = 0xC794'97CA;
constexpr std::size_t kPreselectedUserSize = 0x88;

constexpr std::uint8_t kFocusInFocus = 1;

constexpr std::uint32_t kMessageFocusStateChanged = 15;

// What the proxy's interfaces share: the application's messages, whose event is signaled while
// one waits, and its focus. A launched application gets the focus, and the message saying so,
// which the SDK waits for before it goes on.
struct Applet {
    explicit Applet(Kernel& kernel) {
        messages.push_back(kMessageFocusStateChanged);
        kernel.Signal(*message_event);
    }
    std::mutex mutex;
    std::deque<std::uint32_t> messages;
    std::shared_ptr<Event> message_event = std::make_shared<Event>();
    std::uint8_t focus = kFocusInFocus;
    bool preselected_user = true;  // in the launch parameters until popped
};

// The launcher's account preselection of the console's one user.
std::vector<std::byte> PreselectedUser() {
    std::vector<std::byte> bytes(kPreselectedUserSize);
    const std::uint32_t selected = 1;
    std::memcpy(bytes.data(), &kPreselectedUserMagic, 4);
    std::memcpy(bytes.data() + 4, &selected, 4);
    std::memcpy(bytes.data() + 8, kDefaultUser.data(), 16);
    return bytes;
}

// A storage's bytes, read through its accessor.
class StorageAccessor final : public ServiceObject {
   public:
    explicit StorageAccessor(std::shared_ptr<const std::vector<std::byte>> bytes) : bytes_(std::move(bytes)) {}
    [[nodiscard]] std::string_view Name() const override { return "am::IStorageAccessor"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // GetSize -> s64
                ctx.Out(0, static_cast<std::int64_t>(bytes_->size()));
                return;
            case 11: {  // Read(s64 offset), out auto-select buffer
                const auto offset = ctx.In<std::int64_t>(0);
                const GuestBuffer buffer = ctx.OutAutoSelect(0);
                if (offset < 0 || static_cast<std::uint64_t>(offset) + buffer.size > bytes_->size()) {
                    StopRequest(std::format("am IStorageAccessor Read of {:#x} bytes at {:#x} from a storage of {:#x}",
                                            buffer.size, offset, bytes_->size()));
                }
                IpcContext::Write(buffer, std::span(*bytes_).subspan(static_cast<std::size_t>(offset), buffer.size));
                return;
            }
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    std::shared_ptr<const std::vector<std::byte>> bytes_;
};

class Storage final : public ServiceObject {
   public:
    explicit Storage(std::vector<std::byte> bytes)
        : bytes_(std::make_shared<const std::vector<std::byte>>(std::move(bytes))) {}
    [[nodiscard]] std::string_view Name() const override { return "am::IStorage"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // Open -> IStorageAccessor
                ctx.OutObject(std::make_shared<StorageAccessor>(bytes_));
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    std::shared_ptr<const std::vector<std::byte>> bytes_;
};

class CommonStateGetter final : public ServiceObject {
   public:
    explicit CommonStateGetter(std::shared_ptr<Applet> applet) : applet_(std::move(applet)) {}
    [[nodiscard]] std::string_view Name() const override { return "am::ICommonStateGetter"; }

    void Invoke(IpcContext& ctx) override {
        SystemState& system = ctx.kernel().system();
        switch (ctx.command()) {
            case 0:  // GetEventHandle -> the message event's readable end
                ctx.OutCopyHandle(applet_->message_event->readable);
                return;
            case 1: {  // ReceiveMessage -> u32 the oldest message, or NoMessage
                const std::scoped_lock lock(applet_->mutex);
                if (applet_->messages.empty()) {
                    ctx.SetResult(kResultNoMessage);
                    return;
                }
                ctx.Out(0, applet_->messages.front());
                applet_->messages.pop_front();
                if (applet_->messages.empty()) {
                    ctx.kernel().Clear(*applet_->message_event);
                }
                return;
            }
            case 5:  // GetOperationMode -> u8: 0 handheld, 1 docked
                ctx.Out(0, static_cast<std::uint8_t>(system.docked ? 1 : 0));
                return;
            case 6:  // GetPerformanceMode -> u32, as apm's
                ctx.Out(0, system.PerformanceMode());
                return;
            case 9: {  // GetCurrentFocusState -> u8
                const std::scoped_lock lock(applet_->mutex);
                ctx.Out(0, applet_->focus);
                return;
            }
            case 66: {  // SetCpuBoostMode(u32): 0 normal, 1 fast load (the CPU boosted while loading),
                // accepted: the host's CPU runs as it runs
                const auto mode = ctx.In<std::uint32_t>(0);
                if (mode > 1) {
                    StopRequest(std::format("am SetCpuBoostMode({})", mode));
                }
                return;
            }
            case 900:  // SetRequestExitToLibraryAppletAtExecuteNextProgramEnabled: Biwa runs no other program
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    std::shared_ptr<Applet> applet_;
};

class SelfController final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "am::ISelfController"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 1:   // LockExit and
            case 2:   // UnlockExit: nothing closes the application from outside yet
            case 11:  // SetOperationModeChangedNotification(b8) and
            case 12:  // SetPerformanceModeChangedNotification(b8): neither mode changes while it runs
            case 13:  // SetFocusHandlingMode(u8, u8, u8): the application stays in focus
            case 14:  // SetRestartMessageEnabled(b8): nothing restarts it
            case 16:  // SetOutOfFocusSuspendingEnabled(u8): nor suspends it
                return;
            case 40:  // CreateManagedDisplayLayer -> u64 the application's layer of the display (vi)
                ctx.Out(0, CreateManagedLayer(ctx.kernel()));
                return;
            case 44:  // CreateManagedDisplaySeparableLayer -> u64 that layer, u64 its recording layer
                ctx.Out(0, CreateManagedLayer(ctx.kernel()));
                ctx.Out(8, CreateManagedLayer(ctx.kernel()));
                return;
            case 62:  // SetIdleTimeDetectionExtension(u32): 0 none, 1 extended, 2 extended (unsafe), as a
                      // game asks while a movie plays; kept, as Biwa neither dims nor sleeps
                idle_time_extension_ = ctx.In<std::uint32_t>(0);
                return;
            case 63:  // GetIdleTimeDetectionExtension -> u32
                ctx.Out(0, idle_time_extension_);
                return;
            case 91:  // GetAccumulatedSuspendedTickChangedEvent: never signaled, as nothing suspends it
                ctx.OutCopyHandle(suspended_tick_changed_->readable);
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    std::shared_ptr<Event> suspended_tick_changed_ = std::make_shared<Event>();
    std::uint32_t idle_time_extension_ = 0;
};

class WindowController final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "am::IWindowController"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 1:  // GetAppletResourceUserId -> u64: an application's is its process ID
                ctx.Out(0, ctx.kernel().process().process_id);
                return;
            case 10:  // AcquireForegroundRights: the application has them
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

class AudioController final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "am::IAudioController"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            default:
                ctx.NotImplemented(Name());
        }
    }
};

class DisplayController final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "am::IDisplayController"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            default:
                ctx.NotImplemented(Name());
        }
    }
};

class LibraryAppletCreator final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "am::ILibraryAppletCreator"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            default:
                ctx.NotImplemented(Name());
        }
    }
};

class DebugFunctions final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "am::IDebugFunctions"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            default:
                ctx.NotImplemented(Name());
        }
    }
};

class ApplicationFunctions final : public ServiceObject {
   public:
    explicit ApplicationFunctions(std::shared_ptr<Applet> applet) : applet_(std::move(applet)) {}
    [[nodiscard]] std::string_view Name() const override { return "am::IApplicationFunctions"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 1: {  // PopLaunchParameter(u32 kind) -> IStorage, or NoDataInChannel
                const auto kind = ctx.In<std::uint32_t>(0);
                if (kind != kLaunchUserChannel && kind != kLaunchPreselectedUser) {
                    StopRequest(std::format("am PopLaunchParameter of kind {}", kind));
                }
                bool popped = false;
                if (kind == kLaunchPreselectedUser) {
                    const std::scoped_lock lock(applet_->mutex);
                    popped = std::exchange(applet_->preselected_user, false);
                }
                if (!popped) {  // the launcher left nothing in the user channel
                    ctx.SetResult(kResultNoDataInChannel);
                    return;
                }
                ctx.OutObject(std::make_shared<Storage>(PreselectedUser()));
                return;
            }
            case 21:  // GetDesiredLanguage -> LanguageCode: of those the game has, the nearest to the system's
                ctx.Out(0, LanguageCode(ctx.kernel().system().game_language));
                return;
            case 40:  // NotifyRunning -> bool: the startup logo is finished, and the application became running
                ctx.Out(0, std::uint8_t{1});
                return;
            case 130:  // GetGpuErrorDetectedSystemEvent: never signaled (the SDK aborts when it is)
                ctx.OutCopyHandle(gpu_error_detected_->readable);
                return;
            case 210:  // (20.0.0+, unnamed) -> an event, which the SDK's operation mode code attaches: the
                       // mode never changes, so it is never signaled
                ctx.OutCopyHandle(event_210_->readable);
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    std::shared_ptr<Applet> applet_;
    std::shared_ptr<Event> gpu_error_detected_ = std::make_shared<Event>();
    std::shared_ptr<Event> event_210_ = std::make_shared<Event>();
};

class ApplicationProxy final : public ServiceObject {
   public:
    explicit ApplicationProxy(std::shared_ptr<Applet> applet) : applet_(std::move(applet)) {}
    [[nodiscard]] std::string_view Name() const override { return "am::IApplicationProxy"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // GetCommonStateGetter
                ctx.OutObject(std::make_shared<CommonStateGetter>(applet_));
                return;
            case 1:  // GetSelfController
                ctx.OutObject(std::make_shared<SelfController>());
                return;
            case 2:  // GetWindowController
                ctx.OutObject(std::make_shared<WindowController>());
                return;
            case 3:  // GetAudioController
                ctx.OutObject(std::make_shared<AudioController>());
                return;
            case 4:  // GetDisplayController
                ctx.OutObject(std::make_shared<DisplayController>());
                return;
            case 11:  // GetLibraryAppletCreator
                ctx.OutObject(std::make_shared<LibraryAppletCreator>());
                return;
            case 20:  // GetApplicationFunctions
                ctx.OutObject(std::make_shared<ApplicationFunctions>(applet_));
                return;
            case 1000:  // GetDebugFunctions
                ctx.OutObject(std::make_shared<DebugFunctions>());
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    std::shared_ptr<Applet> applet_;
};

class ApplicationProxyService final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "appletOE"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // OpenApplicationProxy(u64 reserved, the client's process ID, its process handle)
                if (!ctx.sent_pid() || std::dynamic_pointer_cast<Process>(ctx.CopyHandle(0)) == nullptr) {
                    StopRequest("appletOE OpenApplicationProxy without the process ID and the process's handle");
                }
                ctx.OutObject(std::make_shared<ApplicationProxy>(std::make_shared<Applet>(ctx.kernel())));
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeApplicationProxyService() { return std::make_shared<ApplicationProxyService>(); }

}  // namespace biwa::rt::services
