// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// lm, the log manager: the SDK's logs (nn::diag) arrive as packets, which Biwa writes to its own
// log, one line each, rather than keeping them as the console does.

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "biwa/platform/fault.h"
#include "biwa/rt/kernel.h"
#include "services.h"

namespace biwa::rt::services {

namespace {

constexpr std::uint32_t kOpenLogger = 0;
constexpr std::uint32_t kLog = 0;
constexpr std::uint32_t kSetDestination = 1;

class Logger final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "lm::ILogger"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case kLog: {
                const std::vector<std::byte> packet = ctx.Read(ctx.InAutoSelect(0));
                platform::WriteError("biwa: lm: " + FormatLogPacket(packet) + "\n");
                return;
            }
            case kSetDestination:  // where the console sends logs: Biwa has its own
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

class LogService final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "lm"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case kOpenLogger:  // the client's process ID
                ctx.OutObject(std::make_shared<Logger>());
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

// A ULEB128 at `at`, which moves past it; nothing past the end.
std::optional<std::uint64_t> Uleb128(std::span<const std::byte> bytes, std::size_t& at) {
    std::uint64_t value = 0;
    for (int shift = 0; at < bytes.size() && shift < 64; shift += 7) {
        const auto byte = static_cast<std::uint8_t>(bytes[at++]);
        value |= std::uint64_t{byte & 0x7FU} << shift;
        if ((byte & 0x80) == 0) {
            return value;
        }
    }
    return std::nullopt;
}

}  // namespace

std::string FormatLogPacket(std::span<const std::byte> packet) {
    constexpr std::size_t kHeader = 0x18;  // process ID, thread ID, flags, padding, severity, verbosity, size
    constexpr std::array<const char*, 5> kSeverities = {"trace", "info", "warning", "error", "fatal"};
    constexpr std::uint64_t kTextLog = 2;
    constexpr std::uint64_t kLineNumber = 3;
    constexpr std::uint64_t kFileName = 4;
    constexpr std::uint64_t kFunctionName = 5;
    if (packet.size() < kHeader) {
        return std::format("a packet of {} bytes, shorter than its header", packet.size());
    }
    const auto severity = static_cast<std::uint8_t>(packet[0x12]);
    std::uint32_t size = 0;
    std::memcpy(&size, packet.data() + 0x14, sizeof size);
    const std::span<const std::byte> payload =
        packet.subspan(kHeader, std::min<std::size_t>(size, packet.size() - kHeader));
    std::string text;
    std::string file;
    std::string function;
    std::uint64_t line = 0;
    for (std::size_t at = 0; at < payload.size();) {
        const std::optional<std::uint64_t> key = Uleb128(payload, at);
        const std::optional<std::uint64_t> length = Uleb128(payload, at);
        if (!key || !length || *length > payload.size() - at) {
            break;
        }
        const std::span<const std::byte> chunk = payload.subspan(at, *length);
        const std::string value(reinterpret_cast<const char*>(chunk.data()), chunk.size());
        if (*key == kTextLog) {
            text += value;
        } else if (*key == kFileName) {
            file = value;
        } else if (*key == kFunctionName) {
            function = value;
        } else if (*key == kLineNumber && chunk.size() <= sizeof line) {
            std::memcpy(&line, chunk.data(), chunk.size());
        }
        at += *length;
    }
    while (!text.empty() && (text.back() == '\n' || text.back() == '\0')) {
        text.pop_back();
    }
    std::string line_text =
        std::format("{}: {}", severity < kSeverities.size() ? kSeverities[severity] : "severity?", text);
    if (!file.empty()) {
        line_text += std::format(" ({}:{}{}{})", file, line, function.empty() ? "" : " ", function);
    }
    return line_text;
}

std::shared_ptr<ServiceObject> MakeLogService() { return std::make_shared<LogService>(); }

}  // namespace biwa::rt::services
