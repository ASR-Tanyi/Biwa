// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// biwatest: Biwa's own service, for its IPC test (tests/guest/ipc_main.c), with a command for each
// kind of thing a request can carry: parameters, every buffer kind, handles copied and moved both
// ways, the client's process ID, and objects (sessions or a domain's).

#include <algorithm>
#include <vector>

#include "biwa/rt/kernel.h"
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

   private:
    std::uint32_t count_ = 0;
};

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
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeTestService() { return std::make_shared<TestService>(); }

}  // namespace biwa::rt::services
