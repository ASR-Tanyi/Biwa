// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// sm:, the service manager: it hands out sessions to services by name (Horizon's sm; Atmosphère's
// reimplementation is the reference), each only if the process's NPDM allows it. It speaks CMIF,
// and TIPC, which the SDK uses from system 12.0.0 on, with the same commands.

#include <algorithm>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "biwa/rt/kernel.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

constexpr std::uint32_t kModule = 21;
constexpr std::uint32_t kResultInvalidClient = MakeResult(kModule, 2);
constexpr std::uint32_t kResultInvalidServiceName = MakeResult(kModule, 6);
constexpr std::uint32_t kResultNotAllowed = MakeResult(kModule, 8);

constexpr std::uint32_t kRegisterClient = 0;
constexpr std::uint32_t kGetServiceHandle = 1;
constexpr std::uint32_t kDetachClient = 4;

// A service's name from its 8 bytes: up to the first zero, after which every byte must be zero;
// nothing for an empty name or one with bytes after its end (InvalidServiceName).
std::optional<std::string> ServiceName(std::uint64_t bytes) {
    std::string name;
    for (int i = 0; i < 8; ++i) {
        const auto c = static_cast<char>((bytes >> (8 * i)) & 0xFF);
        if (c == '\0') {
            return name.empty() || (bytes >> (8 * i)) != 0 ? std::nullopt : std::optional(name);
        }
        name += c;
    }
    return name;
}

// Whether the process's service access control (`services`, its NPDM's) lets it use `name`: an
// entry ending in '*' allows every name with that start.
bool Allowed(std::span<const std::string> services, std::string_view name) {
    return std::ranges::any_of(services, [&](std::string_view entry) {
        return entry.ends_with('*') ? name.starts_with(entry.substr(0, entry.size() - 1)) : entry == name;
    });
}

class ServiceManager final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "sm:"; }
    [[nodiscard]] bool SpeaksTipc() const override { return true; }

    void Invoke(IpcContext& ctx) override {
        // The SDK reads a TIPC reply at the offsets its command's shape gives, so a refused
        // GetServiceHandle still carries its move handle, 0 (its result would be read past it).
        const auto refuse = [&](std::uint32_t result) {
            ctx.SetResult(result);
            if (ctx.protocol == "TIPC") {
                ctx.OutMoveHandle(nullptr);
            }
        };
        switch (ctx.command()) {
            case kRegisterClient:  // the client's process ID, and a u64 the kernel's PID replaces
                registered_ = true;
                return;
            case kGetServiceHandle: {
                if (!registered_) {
                    refuse(kResultInvalidClient);
                    return;
                }
                const std::optional<std::string> name = ServiceName(ctx.In<std::uint64_t>(0));
                if (!name) {
                    refuse(kResultInvalidServiceName);
                    return;
                }
                if (!Allowed(ctx.kernel().process().services, *name)) {
                    refuse(kResultNotAllowed);
                    return;
                }
                std::shared_ptr<ServiceObject> service = OpenService(*name);
                if (service == nullptr) {
                    // Horizon's sm makes the client wait until the service registers; Biwa has none
                    // that registers later, so it stops.
                    StopRequest(std::format("service \"{}\" ({} sm: GetServiceHandle) is not implemented", *name,
                                            ctx.protocol));
                }
                ctx.OutMoveHandle(std::make_shared<Session>(std::move(service)));
                return;
            }
            case kDetachClient:
                registered_ = false;
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    bool registered_ = false;
};

}  // namespace

std::shared_ptr<ServiceObject> MakeServiceManager() { return std::make_shared<ServiceManager>(); }

}  // namespace biwa::rt::services
