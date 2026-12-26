// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// time:u, the time services as an application sees them (glue's nn::timesrv). The clocks are in
// the service's shared memory, which the SDK reads without asking: the steady clock runs with the
// 19.2 MHz system counter, and the user and network system clocks read the host's UTC.

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>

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
constexpr std::size_t kAdjustmentOffset = 0xD0;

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
// How far the steady clock is ahead of the system counter's time (ns), moving from `from` to `to` at a
// rate since `start`. Newer SDKs read the steady clock from it, not from its context: a system
// clock counted on another source than this one's reads POSIX second 0.
struct SteadyClockAdjustment {
    std::int64_t start;
    std::int64_t rate;  // over 2^shift; 0: not moving
    std::int64_t shift;
    std::int64_t from;
    std::int64_t to;
    ClockSourceId source;
};
static_assert(sizeof(SteadyClockContext) == 0x18 && sizeof(SystemClockContext) == 0x20 &&
              sizeof(SteadyClockAdjustment) == 0x38);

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
    WriteObject(memory->bytes, kAdjustmentOffset, 4,
                SteadyClockAdjustment{.start = 0, .rate = 0, .shift = 0, .from = 0, .to = 0, .source = source});
    return memory;
}

constexpr std::uint32_t kResultTimeOverflow = MakeResult(116, 201);

// A moment on the calendar of the host's time zone (nn::time::CalendarTime, then
// CalendarAdditionalInfo): the time zone named by its offset ("+09", "-0330"; "UTC" for none), as the
// zone database names those with no abbreviation of their own.
struct Calendar {
    std::int16_t year = 0;
    std::int8_t month = 0;  // from 1
    std::int8_t day = 0;
    std::int8_t hour = 0;
    std::int8_t minute = 0;
    std::int8_t second = 0;
    std::int8_t padding = 0;
    std::int32_t weekday = 0;   // from Sunday, 0
    std::int32_t year_day = 0;  // from 0
    std::array<char, 8> zone{};
    std::int32_t daylight_saving = 0;
    std::int32_t offset = 0;  // seconds ahead of UTC
};
static_assert(sizeof(Calendar) == 0x20);

std::optional<Calendar> CalendarOf(std::int64_t posix) {
    const auto time = static_cast<std::time_t>(posix);
    std::tm local{};
#ifdef _WIN32
    if (localtime_s(&local, &time) != 0) {
        return std::nullopt;
    }
#else
    if (localtime_r(&time, &local) == nullptr) {
        return std::nullopt;
    }
#endif
    const std::int64_t year = std::int64_t{local.tm_year} + 1900;
    if (year < 1 || year > std::numeric_limits<std::int16_t>::max()) {
        return std::nullopt;
    }
    // The offset: the same fields as if they were UTC's, less the time itself.
    const std::chrono::sys_days day = std::chrono::year(static_cast<int>(year)) /
                                      std::chrono::month(static_cast<unsigned>(local.tm_mon + 1)) /
                                      std::chrono::day(static_cast<unsigned>(local.tm_mday));
    const std::int64_t as_utc = (std::int64_t{day.time_since_epoch().count()} * 86400) +
                                (std::int64_t{local.tm_hour} * 3600) + (std::int64_t{local.tm_min} * 60) + local.tm_sec;
    Calendar out{.year = static_cast<std::int16_t>(year),
                 .month = static_cast<std::int8_t>(local.tm_mon + 1),
                 .day = static_cast<std::int8_t>(local.tm_mday),
                 .hour = static_cast<std::int8_t>(local.tm_hour),
                 .minute = static_cast<std::int8_t>(local.tm_min),
                 .second = static_cast<std::int8_t>(local.tm_sec),
                 .weekday = local.tm_wday,
                 .year_day = local.tm_yday,
                 .daylight_saving = local.tm_isdst > 0 ? 1 : 0,
                 .offset = static_cast<std::int32_t>(as_utc - posix)};
    const std::int32_t minutes = std::abs(out.offset) / 60;
    std::string name = "UTC";
    if (minutes != 0) {
        name = std::format("{}{:02}", out.offset < 0 ? '-' : '+', minutes / 60);
        if (minutes % 60 != 0) {
            name += std::format("{:02}", minutes % 60);
        }
    }
    std::memcpy(out.zone.data(), name.data(), std::min(name.size(), out.zone.size() - 1));
    return out;
}

class TimeZoneService final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "time::ITimeZoneService"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 101: {  // ToCalendarTimeWithMyRule(PosixTime) -> CalendarTime, CalendarAdditionalInfo
                const std::optional<Calendar> calendar = CalendarOf(ctx.In<std::int64_t>(0));
                if (!calendar) {
                    return ctx.SetResult(kResultTimeOverflow);
                }
                ctx.Out(0, *calendar);
                return;
            }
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
