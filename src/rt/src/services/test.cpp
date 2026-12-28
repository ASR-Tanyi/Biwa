// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// biwatest: Biwa's own service, for its IPC test (tests/guest/ipc_main.c), with a command for each
// kind of thing a request can carry: parameters, every buffer kind, handles copied and moved both
// ways, the client's process ID, and objects (sessions or a domain's); and, for the services test
// (tests/guest/services_main.c), the host's time to check time:u's clocks against and an object
// that keeps a transfer memory; out pointers sized by the client's table, and in-objects; and, for
// the input test (tests/guest/hid_main.c), samples of hid's players; and, for the GPU test
// (tests/guest/gfx_main.c), the last frame NVN presented.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "biwa/gpu/device.h"
#include "biwa/rt/kernel.h"
#include "biwa/rt/nvn.h"
#include "nvn/state.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

class Counter final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "biwatest::ICounter"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // Increment -> u32 the new count
                ctx.Out(0, ++count_);
                return;
            case 1:  // Get -> u32
                ctx.Out(0, count_);
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

    [[nodiscard]] std::uint32_t count() const { return count_; }

   private:
    std::uint32_t count_ = 0;
};

// Keeps the object a request copied to it until it closes, as a service keeps a transfer memory.
class Holder final : public ServiceObject {
   public:
    explicit Holder(std::shared_ptr<KernelObject> held) : held_(std::move(held)) {}
    [[nodiscard]] std::string_view Name() const override { return "biwatest::IHolder"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0: {  // -> u64 address, u64 size, u32 the process's permission: the transfer memory's, or 0s
                const auto* memory = dynamic_cast<const TransferMemory*>(held_.get());
                ctx.Out(0, memory != nullptr ? memory->address() : 0);
                ctx.Out(8, memory != nullptr ? memory->size() : 0);
                ctx.Out(16, memory != nullptr ? memory->permission() : 0);
                return;
            }
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    std::shared_ptr<KernelObject> held_;
};

std::uint32_t Kind(const KernelObject* object) {
    if (object == nullptr) {
        return 0;
    }
    if (dynamic_cast<const Thread*>(object) != nullptr) {
        return 1;
    }
    return dynamic_cast<const Process*>(object) != nullptr ? 2 : 3;
}

class TestService final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "biwatest"; }
    [[nodiscard]] std::uint16_t PointerBufferSize() const override { return 0x400; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // Add(u32, u32) -> u32
                ctx.Out(0, ctx.In<std::uint32_t>(0) + ctx.In<std::uint32_t>(4));
                return;
            case 1: {  // the send buffer, reversed, into the receive buffer -> u64 its size
                std::vector<std::byte> bytes = ctx.Read(ctx.Send(0));
                std::ranges::reverse(bytes);
                IpcContext::Write(ctx.Receive(0), bytes);
                ctx.Out(0, std::uint64_t{bytes.size()});
                return;
            }
            case 2: {  // the pointer buffer into the receive list's first entry -> u64 its size
                const std::vector<std::byte> bytes = ctx.Read(ctx.Pointer(0));
                ctx.WritePointer(0, bytes);
                ctx.Out(0, std::uint64_t{bytes.size()});
                return;
            }
            case 3: {  // the in auto-select buffer into the out one -> u64 its size
                const std::vector<std::byte> bytes = ctx.Read(ctx.InAutoSelect(0));
                if (ctx.Receive(0).size != 0) {
                    IpcContext::Write(ctx.Receive(0), bytes);
                } else {
                    ctx.WritePointer(0, bytes);
                }
                ctx.Out(0, std::uint64_t{bytes.size()});
                return;
            }
            case 4: {  // each byte of the exchange buffer, plus one
                std::vector<std::byte> bytes = ctx.Read(ctx.Exchange(0));
                for (std::byte& b : bytes) {
                    b = static_cast<std::byte>(static_cast<std::uint8_t>(b) + 1);
                }
                IpcContext::Write(ctx.Exchange(0), bytes);
                return;
            }
            case 5:  // OpenCounter -> an object
                ctx.OutObject(std::make_shared<Counter>());
                return;
            case 6: {  // signals the event of the copied (writable) handle -> u32 1, or 0 for no event
                const auto event = std::dynamic_pointer_cast<Event>(ctx.CopyHandle(0));
                if (event != nullptr) {
                    ctx.kernel().Signal(*event);
                }
                ctx.Out(0, std::uint32_t{event != nullptr ? 1U : 0U});
                return;
            }
            case 7:  // takes the moved handle -> u32 1 for an event, else 0
                ctx.Out(0, std::uint32_t{std::dynamic_pointer_cast<Event>(ctx.MoveHandle(0)) != nullptr ? 1U : 0U});
                return;
            case 8: {  // a copied handle of a signaled event's readable end
                auto event = std::make_shared<Event>();
                ctx.kernel().Signal(*event);
                ctx.OutCopyHandle(event->readable);
                return;
            }
            case 9:  // -> u64 the client's process ID, u32 1 if it sent one
                ctx.Out(0, ctx.pid());
                ctx.Out(8, std::uint32_t{ctx.sent_pid() ? 1U : 0U});
                return;
            case 10:  // -> u32 what the copied handle names: 0 nothing, 1 a thread, 2 the process, 3 else
                ctx.Out(0, Kind(ctx.CopyHandle(0).get()));
                return;
            case 11: {  // OpenCounter, with a copied handle of a signaled event's readable end
                auto event = std::make_shared<Event>();
                ctx.kernel().Signal(*event);
                ctx.OutCopyHandle(event->readable);
                ctx.OutObject(std::make_shared<Counter>());
                return;
            }
            case 12: {  // -> s64 the host's UTC, POSIX seconds
                const auto now = std::chrono::system_clock::now().time_since_epoch();
                ctx.Out(0, static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::seconds>(now).count()));
                return;
            }
            case 13:  // OpenHolder: an object keeping the copied handle's object until it closes
                ctx.OutObject(std::make_shared<Holder>(ctx.CopyHandle(0)));
                return;
            case 14: {  // (u8 add) the pointer buffer into out pointers 0 and 1, the second with `add`
                        // added to each byte, each cut to the size the client gives -> u16, u16 those
                std::vector<std::byte> bytes = ctx.Read(ctx.Pointer(0));
                const std::uint16_t first = ctx.OutPointerSize(0, 1);
                const std::uint16_t second = ctx.OutPointerSize(1, 1);
                ctx.WritePointer(0, std::span(bytes).first(std::min<std::size_t>(first, bytes.size())));
                for (std::byte& b : bytes) {
                    b = static_cast<std::byte>(static_cast<std::uint8_t>(b) + ctx.In<std::uint8_t>(0));
                }
                ctx.WritePointer(1, std::span(bytes).first(std::min<std::size_t>(second, bytes.size())));
                ctx.Out(0, first);
                ctx.Out(2, second);
                return;
            }
            case 16:  // (u64 buttons, s32 left stick x, y, right stick x, y) a sample of hid's player 1
                PushNpadInput(ctx.kernel(), 0,
                              NpadInput{.buttons = ctx.In<std::uint64_t>(0),
                                        .stick_l_x = ctx.In<std::int32_t>(8),
                                        .stick_l_y = ctx.In<std::int32_t>(12),
                                        .stick_r_x = ctx.In<std::int32_t>(16),
                                        .stick_r_y = ctx.In<std::int32_t>(20)});
                return;
            case 18: {  // (u32 player 0-7, u32 whether it has a controller, u64 buttons, s32 left stick
                // x, y, right stick x, y) a sample of one of hid's players, or that it has none
                const auto player = ctx.In<std::uint32_t>(0);
                std::optional<NpadInput> input;
                if (ctx.In<std::uint32_t>(4) != 0) {
                    input = NpadInput{.buttons = ctx.In<std::uint64_t>(8),
                                      .stick_l_x = ctx.In<std::int32_t>(16),
                                      .stick_l_y = ctx.In<std::int32_t>(20),
                                      .stick_r_x = ctx.In<std::int32_t>(24),
                                      .stick_r_y = ctx.In<std::int32_t>(28)};
                }
                PushNpadInput(ctx.kernel(), player, input);
                return;
            }
            case 19: {  // (u32 player 0-7) -> f32 the low and f32 the high band its controller vibrates with
                const Vibration vibration = PlayersVibration(ctx.kernel()).at(ctx.In<std::uint32_t>(0));
                ctx.Out(0, vibration.low);
                ctx.Out(4, vibration.high);
                return;
            }
            case 17: {  // (B texels) -> u32 width, u32 height, u64 presents: the GPU's last frame presented
                gpu::Device* device = nullptr;
                nvn::Submissions* submissions = nullptr;
                if (nvn::Nvn* const graphics = nvn::InstalledNvn(); graphics != nullptr) {
                    const std::scoped_lock lock(graphics->state().mutex);
                    device = graphics->state().gpu.get();
                    submissions = graphics->state().submissions.get();
                }
                gpu::Device::Frame frame;
                if (device != nullptr) {
                    const Status all = submissions->Finish();
                    Result<gpu::Device::Frame> last = all ? device->LastFrame() : std::unexpected(all.error());
                    if (!last) {
                        StopRequest(std::format("biwatest: the last frame: {}", last.error().message()));
                    }
                    frame = std::move(*last);
                }
                IpcContext::Write(ctx.Receive(0), frame.texels);
                ctx.Out(0, frame.width);
                ctx.Out(4, frame.height);
                ctx.Out(8, frame.presents);
                return;
            }
            case 15: {  // (in-objects: counters of the domain) -> u32 the sum of their counts
                std::uint32_t total = 0;
                for (std::size_t i = 0; ctx.InObject(i) != nullptr; ++i) {
                    if (const auto* counter = dynamic_cast<const Counter*>(ctx.InObject(i).get())) {
                        total += counter->count();
                    }
                }
                ctx.Out(0, total);
                return;
            }
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeTestService() { return std::make_shared<TestService>(); }

}  // namespace biwa::rt::services
