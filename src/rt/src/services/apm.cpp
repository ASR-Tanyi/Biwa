// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// apm, performance management: the performance mode follows the console's docked state (Boost
// docked, Normal handheld), and the performance configuration the game sets for each mode is kept
// for the whole system, as the console keeps it. Biwa runs at the host's speed whatever it is.

#include <algorithm>
#include <array>
#include <atomic>
#include <format>

#include "biwa/rt/kernel.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

// IManager
constexpr std::uint32_t kOpenSession = 0;
constexpr std::uint32_t kGetPerformanceMode = 1;
constexpr std::uint32_t kIsCpuOverclockEnabled = 6;
// ISession
constexpr std::uint32_t kSetPerformanceConfiguration = 0;
constexpr std::uint32_t kGetPerformanceConfiguration = 1;
constexpr std::uint32_t kSetCpuOverclockEnabled = 2;

// The configurations the console has (switchbrew, "PerformanceConfiguration").
constexpr std::array<std::uint32_t, 16> kConfigurations = {
    0x0001'0000, 0x0001'0001, 0x0001'0002, 0x0002'0000, 0x0002'0001, 0x0002'0002, 0x0002'0003, 0x0002'0004,
    0x0002'0005, 0x0002'0006, 0x9222'0007, 0x9222'0008, 0x9222'0009, 0x9222'000A, 0x9222'000B, 0x9222'000C,
};

// The system's configuration of performance mode `mode`; a mode the console does not have stops.
std::atomic<std::uint32_t>& Configuration(SystemState& system, std::uint32_t mode) {
    if (mode == kPerformanceModeNormal) {
        return system.normal_configuration;
    }
    if (mode != kPerformanceModeBoost) {
        StopRequest(std::format("apm: performance mode {} is not one the console has", mode));
    }
    return system.boost_configuration;
}

class Session final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "apm::ISession"; }

    void Invoke(IpcContext& ctx) override {
        SystemState& system = ctx.kernel().system();
        switch (ctx.command()) {
            case kSetPerformanceConfiguration: {  // u32 mode, u32 configuration
                const auto configuration = ctx.In<std::uint32_t>(4);
                if (std::ranges::find(kConfigurations, configuration) == kConfigurations.end()) {
                    StopRequest(
                        std::format("apm: performance configuration {:#x} is not one the console has", configuration));
                }
                Configuration(system, ctx.In<std::uint32_t>(0)) = configuration;
                return;
            }
            case kGetPerformanceConfiguration:  // u32 mode -> u32 configuration
                ctx.Out(0, Configuration(system, ctx.In<std::uint32_t>(0)).load());
                return;
            case kSetCpuOverclockEnabled:  // u8 bool
                system.cpu_overclock = ctx.In<std::uint8_t>(0) != 0;
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

class Manager final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "apm"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case kOpenSession:
                ctx.OutObject(std::make_shared<Session>());
                return;
            case kGetPerformanceMode:  // -> s32 mode
                ctx.Out(0, ctx.kernel().system().PerformanceMode());
                return;
            case kIsCpuOverclockEnabled:  // -> u8 bool
                ctx.Out(0, static_cast<std::uint8_t>(ctx.kernel().system().cpu_overclock ? 1 : 0));
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakePerformanceManager() { return std::make_shared<Manager>(); }

}  // namespace biwa::rt::services
