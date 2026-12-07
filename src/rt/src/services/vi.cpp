// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// vi, the display, as far as a game sets up its window: vi:u, vi:s and vi:m give the same display
// service (each through its own GetDisplayService), with the "Default" display, layers (the one am
// makes for the application, and stray ones), each layer's native window as a parcel naming its
// binder in the relay service ("dispdrv"), and the display's vsync event, which NVN's presents
// signal. The relay service (IHOSBinderDriver) knows the binders of open layers; Biwa's NVN draws
// the window itself, so a transaction on one (the producer side of a buffer queue) stops.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/rt/kernel.h"
#include "biwa/rt/system.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

constexpr std::uint64_t kDefaultDisplay = 1;  // the only display Biwa has
constexpr std::string_view kDefaultDisplayName = "Default";
constexpr std::size_t kDisplayNameSize = 0x40;

// The display's resolution as vi reports it: the TV's when docked, the console's screen else.
constexpr std::array<std::int64_t, 2> kDockedResolution = {1920, 1080};
constexpr std::array<std::int64_t, 2> kHandheldResolution = {1280, 720};

std::string DisplayName(const IpcContext& ctx, std::size_t offset) {
    std::array<char, kDisplayNameSize> name{};
    for (std::size_t i = 0; i < name.size(); ++i) {
        name.at(i) = ctx.In<char>(offset + i);
    }
    return {name.data(), strnlen(name.data(), name.size())};
}

void CheckDisplay(const IpcContext& ctx, std::uint64_t display) {
    if (display != kDefaultDisplay) {
        StopRequest(std::format("vi: {} is no display ({})", display, ctx.command()));
    }
}

// The native window of an open layer, as vi gives it: an Android parcel (data size, data offset,
// objects size, objects offset) whose data is a flat binder object naming the layer's binder in
// "dispdrv", and whose objects list where it is (docs/notes/nvn-abi.md, "Windows").
std::vector<std::byte> NativeWindow(std::uint64_t binder) {
    constexpr std::size_t kSize = 0x3C;
    std::vector<std::byte> bytes(kSize);
    const auto put = [&](std::size_t at, const auto& value) { std::memcpy(bytes.data() + at, &value, sizeof value); };
    put(0x0, std::uint32_t{0x28});  // the data's size,
    put(0x4, std::uint32_t{0x10});  // offset,
    put(0x8, std::uint32_t{4});     // the objects' size,
    put(0xC, std::uint32_t{0x38});  // offset
    put(0x10, std::int32_t{2});     // the flat binder object: a binder handle, no flags,
    put(0x18, binder);              // the binder, no cookie,
    put(0x28, std::array<char, 8>{'d', 'i', 's', 'p', 'd', 'r', 'v', '\0'});  // its service
    // At 0x38, the one object's offset in the data: 0.
    return bytes;
}

// Writes the native window into the request's receive buffer, which must hold it, and gives its
// size; for OpenLayer and CreateStrayLayer.
void OutNativeWindow(IpcContext& ctx, std::uint64_t binder, std::size_t size_at) {
    const std::vector<std::byte> window = NativeWindow(binder);
    const GuestBuffer buffer = ctx.Receive(0);
    if (buffer.size < window.size()) {
        StopRequest(std::format("vi: a native window buffer of {:#x} bytes, under the {:#x} it takes", buffer.size,
                                window.size()));
    }
    IpcContext::Write(buffer, window);
    ctx.Out(size_at, static_cast<std::uint64_t>(window.size()));
}

DisplayState& Display(IpcContext& ctx) { return ctx.kernel().system().display; }

// nns::hosbinder::IHOSBinderDriver: the binders of open layers, by their IDs.
class RelayService final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "vi::IHOSBinderDriver"; }

    void Invoke(IpcContext& ctx) override {
        const auto binder = ctx.In<std::int32_t>(0);
        switch (ctx.command()) {
            case 0:    // TransactParcel(s32 binder, u32 code, u32 flags; A parcel, B reply)
            case 3: {  // TransactParcelAuto, the same with auto-select buffers
                CheckBinder(ctx, binder);
                StopRequest(std::format("vi: binder {}: transaction {} (TransactParcel) is not implemented", binder,
                                        ctx.In<std::uint32_t>(4)));
            }
            case 1:  // AdjustRefcount(s32 binder, s32 add, s32 type): the binder lives while its layer is open
                CheckBinder(ctx, binder);
                return;
            case 2: {  // GetNativeHandle(s32 binder, u32 type) -> the event of a free buffer: always signaled
                CheckBinder(ctx, binder);
                std::shared_ptr<Event> event;
                {
                    DisplayState& display = Display(ctx);
                    const std::scoped_lock lock(display.mutex);
                    if (!display.buffer_free) {
                        display.buffer_free = std::make_shared<Event>();
                    }
                    event = display.buffer_free;
                }
                ctx.kernel().Signal(*event);
                ctx.OutCopyHandle(event->readable);
                return;
            }
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    static void CheckBinder(IpcContext& ctx, std::int32_t binder) {
        DisplayState& display = Display(ctx);
        const std::scoped_lock lock(display.mutex);
        if (binder <= 0 || !display.open_layers.contains(static_cast<std::uint64_t>(binder))) {
            StopRequest(std::format("vi: binder {} is no open layer's ({})", binder, ctx.command()));
        }
    }
};

// An interface vi gives out whose commands Biwa does not serve yet: any of them stops.
class Unserved final : public ServiceObject {
   public:
    explicit Unserved(std::string_view name) : name_(name) {}
    [[nodiscard]] std::string_view Name() const override { return name_; }
    void Invoke(IpcContext& ctx) override { ctx.NotImplemented(Name()); }

   private:
    std::string_view name_;
};

class DisplayService final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "vi::IApplicationDisplayService"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 100:  // GetRelayService
            case 103:  // GetIndirectDisplayTransactionService
                ctx.OutObject(std::make_shared<RelayService>());
                return;
            case 101:  // GetSystemDisplayService
                ctx.OutObject(std::make_shared<Unserved>("vi::ISystemDisplayService"));
                return;
            case 102:  // GetManagerDisplayService
                ctx.OutObject(std::make_shared<Unserved>("vi::IManagerDisplayService"));
                return;
            case 1010: {  // OpenDisplay(DisplayName) -> u64 display
                const std::string name = DisplayName(ctx, 0);
                if (name != kDefaultDisplayName) {
                    StopRequest(std::format("vi: display \"{}\" is not one Biwa has", name));
                }
                ctx.Out(0, kDefaultDisplay);
                return;
            }
            case 1011:  // OpenDefaultDisplay -> u64 display
                ctx.Out(0, kDefaultDisplay);
                return;
            case 1020:  // CloseDisplay(u64 display)
                CheckDisplay(ctx, ctx.In<std::uint64_t>(0));
                return;
            case 1102: {  // GetDisplayResolution(u64 display) -> s64 width, s64 height
                CheckDisplay(ctx, ctx.In<std::uint64_t>(0));
                const auto& resolution = ctx.kernel().system().docked ? kDockedResolution : kHandheldResolution;
                ctx.Out(0, resolution[0]);
                ctx.Out(8, resolution[1]);
                return;
            }
            case 2020: {  // OpenLayer(DisplayName, u64 layer, u64 aruid; pid; B window) -> u64 window size
                const std::string name = DisplayName(ctx, 0);
                const auto layer = ctx.In<std::uint64_t>(kDisplayNameSize);
                if (name != kDefaultDisplayName) {
                    StopRequest(std::format("vi: OpenLayer on display \"{}\", not one Biwa has", name));
                }
                {
                    DisplayState& display = Display(ctx);
                    const std::scoped_lock lock(display.mutex);
                    if (!display.layers.contains(layer) || display.open_layers.contains(layer)) {
                        StopRequest(std::format("vi: OpenLayer of layer {}, which is not a closed layer", layer));
                    }
                    display.open_layers.insert(layer);
                }
                OutNativeWindow(ctx, layer, 0);
                return;
            }
            case 2021: {  // CloseLayer(u64 layer)
                const auto layer = ctx.In<std::uint64_t>(0);
                DisplayState& display = Display(ctx);
                const std::scoped_lock lock(display.mutex);
                if (display.open_layers.erase(layer) == 0) {
                    StopRequest(std::format("vi: CloseLayer of layer {}, which is not open", layer));
                }
                return;
            }
            case 2030: {  // CreateStrayLayer(u32 flags, u64 display; B window) -> u64 layer, u64 window size
                CheckDisplay(ctx, ctx.In<std::uint64_t>(8));
                std::uint64_t layer = 0;
                {
                    DisplayState& display = Display(ctx);
                    const std::scoped_lock lock(display.mutex);
                    layer = display.next_layer++;
                    display.layers.insert(layer);
                    display.open_layers.insert(layer);
                }
                ctx.Out(0, layer);
                OutNativeWindow(ctx, layer, 8);
                return;
            }
            case 2031: {  // DestroyStrayLayer(u64 layer)
                const auto layer = ctx.In<std::uint64_t>(0);
                DisplayState& display = Display(ctx);
                const std::scoped_lock lock(display.mutex);
                if (display.layers.erase(layer) == 0) {
                    StopRequest(std::format("vi: DestroyStrayLayer of layer {}, which is none", layer));
                }
                display.open_layers.erase(layer);
                return;
            }
            case 2101: {  // SetLayerScalingMode(u32 mode, u64 layer): the window fills the display
                const auto layer = ctx.In<std::uint64_t>(8);
                DisplayState& display = Display(ctx);
                const std::scoped_lock lock(display.mutex);
                if (!display.layers.contains(layer)) {
                    StopRequest(std::format("vi: SetLayerScalingMode of layer {}, which is none", layer));
                }
                return;
            }
            case 5202: {  // GetDisplayVsyncEvent(u64 display) -> the vsync event, which presents signal
                CheckDisplay(ctx, ctx.In<std::uint64_t>(0));
                std::shared_ptr<Event> event;
                {
                    DisplayState& display = Display(ctx);
                    const std::scoped_lock lock(display.mutex);
                    if (!display.vsync) {
                        display.vsync = std::make_shared<Event>();
                    }
                    event = display.vsync;
                }
                ctx.OutCopyHandle(event->readable);
                return;
            }
            default:
                ctx.NotImplemented(Name());
        }
    }
};

// vi:u, vi:s and vi:m: GetDisplayService(u32 policy), command 0, 1 and 2, and
// GetDisplayServiceWithProxyNameExchange of 9.0.0 on (the SDK's choice once it has set a relay proxy
// name), command 1, 3 and 3, both giving the display service.
class RootService final : public ServiceObject {
   public:
    RootService(std::string_view name, std::uint32_t get_display_service, std::uint32_t with_proxy_name_exchange)
        : name_(name), get_display_service_(get_display_service), with_proxy_name_exchange_(with_proxy_name_exchange) {}
    [[nodiscard]] std::string_view Name() const override { return name_; }

    void Invoke(IpcContext& ctx) override {
        if (ctx.command() != get_display_service_ && ctx.command() != with_proxy_name_exchange_) {
            ctx.NotImplemented(Name());
            return;
        }
        ctx.OutObject(std::make_shared<DisplayService>());
    }

   private:
    std::string_view name_;
    std::uint32_t get_display_service_;
    std::uint32_t with_proxy_name_exchange_;
};

}  // namespace

std::shared_ptr<ServiceObject> MakeApplicationDisplayRoot() { return std::make_shared<RootService>("vi:u", 0, 1); }
std::shared_ptr<ServiceObject> MakeSystemDisplayRoot() { return std::make_shared<RootService>("vi:s", 1, 3); }
std::shared_ptr<ServiceObject> MakeManagerDisplayRoot() { return std::make_shared<RootService>("vi:m", 2, 3); }

std::uint64_t CreateManagedLayer(Kernel& kernel) {
    DisplayState& display = kernel.system().display;
    const std::scoped_lock lock(display.mutex);
    const std::uint64_t layer = display.next_layer++;
    display.layers.insert(layer);
    return layer;
}

void SignalVsync(Kernel& kernel) {
    std::shared_ptr<Event> vsync;
    {
        DisplayState& display = kernel.system().display;
        const std::scoped_lock lock(display.mutex);
        vsync = display.vsync;
    }
    if (vsync) {
        kernel.Signal(*vsync);
    }
}

}  // namespace biwa::rt::services
