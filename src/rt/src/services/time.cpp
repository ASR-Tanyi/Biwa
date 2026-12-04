// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// time:u, the time services as an application sees them (glue's nn::timesrv). The clocks are in
// the service's shared memory, which the SDK reads without asking: the steady clock runs with the
// 19.2 MHz system counter, and the user and network system clocks read the host's UTC.

#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <random>
#include <span>

#include "biwa/a64/lowering.h"
#include "biwa/rt/kernel.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

constexpr std::uint32_t kGetTimeZoneService = 3;
constexpr std::uint32_t kGetSharedMemoryNativeHandle = 20;

// The shared memory's layout (Horizon's time service): each object twice, behind a u32 counter
// whose parity says which copy is current, so that readers never see half a write.
constexpr std::size_t kTimeMemorySize = 0x1000;
constexpr std::size_t kSteadyClockOffset = 0x00;
constexpr std::size_t kUserClockOffset = 0x38;
constexpr std::size_t kNetworkClockOffset = 0x80;
constexpr std::size_t kAutomaticCorrectionOffset = 0xC8;

struct ClockSourceId {  // which steady clock a time point counts on: random, never all zeros
    std::array<std::uint8_t, 16> bytes{};
};
struct SteadyClockContext {
    std::uint64_t internal_offset;  // ns: the steady clock is this plus the system counter's time
    ClockSourceId source;
};
struct SteadyClockTimePoint {
    std::int64_t seconds;
    ClockSourceId source;
};
struct SystemClockContext {
    std::int64_t offset;  // POSIX seconds at the steady clock's second 0
    SteadyClockTimePoint timestamp;
};
static_assert(sizeof(SteadyClockContext) == 0x18 && sizeof(SystemClockContext) == 0x20);

// Writes `value` as the time service does: into the copy the incremented counter selects, then
// the counter. `padding` lies between the counter and the copies.
template <class T>
void WriteObject(std::span<std::byte> memory, std::size_t offset, std::size_t padding, const T& value) {
    std::uint32_t counter = 0;
    std::memcpy(&counter, memory.data() + offset, sizeof counter);
    ++counter;
    std::memcpy(memory.data() + offset + sizeof counter + padding + ((counter & 1) * sizeof(T)), &value, sizeof(T));
    std::memcpy(memory.data() + offset, &counter, sizeof counter);
}

std::shared_ptr<SharedMemory> MakeTimeMemory() {
    auto memory = std::make_shared<SharedMemory>(kTimeMemorySize, kPermissionRead);
    ClockSourceId source;
    std::random_device random;
    while (source.bytes == ClockSourceId{}.bytes) {
        for (std::uint8_t& b : source.bytes) {
            b = static_cast<std::uint8_t>(random());
        }
    }
    // The guest turns counter ticks into time as the SDK does: 625 ns every 12 ticks.
    const auto steady_ns = static_cast<std::int64_t>(static_cast<unsigned __int128>(a64::HostCounter()) * 625 / 12);
    const std::int64_t steady_seconds = steady_ns / 1'000'000'000;
    const std::int64_t utc =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const SystemClockContext clock{.offset = utc - steady_seconds,
                                   .timestamp = {.seconds = steady_seconds, .source = source}};
    WriteObject(memory->bytes, kSteadyClockOffset, 4, SteadyClockContext{.internal_offset = 0, .source = source});
    WriteObject(memory->bytes, kUserClockOffset, 4, clock);
    WriteObject(memory->bytes, kNetworkClockOffset, 4, clock);  // as if synchronized: the host keeps time
    WriteObject(memory->bytes, kAutomaticCorrectionOffset, 0, std::uint8_t{0});
    return memory;
}

class TimeZoneService final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "time::ITimeZoneService"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            default:
                ctx.NotImplemented(Name());
        }
    }
};

class StaticService final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "time:u"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case kGetTimeZoneService:
                ctx.OutObject(std::make_shared<TimeZoneService>());
                return;
            case kGetSharedMemoryNativeHandle: {  // -> a copied handle of the clocks' shared memory
                SystemState& system = ctx.kernel().system();
                const std::scoped_lock lock(system.time_mutex);
                if (system.time_memory == nullptr) {
                    system.time_memory = MakeTimeMemory();
                }
                ctx.OutCopyHandle(system.time_memory);
                return;
            }
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeTimeService() { return std::make_shared<StaticService>(); }

}  // namespace biwa::rt::services
