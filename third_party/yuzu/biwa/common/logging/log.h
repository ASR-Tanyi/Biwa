// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Biwa's stand-in for yuzu's common/logging/log.h: the same LOG_* macros, written to the sink
// Biwa sets (third_party/yuzu/UPSTREAM.md, "Changes"). The log class is not kept.
#pragma once

#include <fmt/format.h>

#include "common/logging/formatter.h"

namespace Common::Log {

enum class Level { Trace, Debug, Info, Warning, Error, Critical };

// Receives each message; none is set at first, and then messages are dropped.
using Sink = void (*)(Level level, const char* file, unsigned line, const std::string& message);
void SetSink(Sink sink);

void Write(Level level, const char* file, unsigned line, const char* format, const fmt::format_args& args);

template <typename... Args>
void FmtLogMessage(Level level, const char* file, unsigned line, const char* format, const Args&... args) {
    Write(level, file, line, format, fmt::make_format_args(args...));
}

}  // namespace Common::Log

#define LOG_TRACE(log_class, ...) (void(0))
#define LOG_DEBUG(log_class, ...)                                                                  \
    ::Common::Log::FmtLogMessage(::Common::Log::Level::Debug, __FILE__, __LINE__, __VA_ARGS__)
#define LOG_INFO(log_class, ...)                                                                   \
    ::Common::Log::FmtLogMessage(::Common::Log::Level::Info, __FILE__, __LINE__, __VA_ARGS__)
#define LOG_WARNING(log_class, ...)                                                                \
    ::Common::Log::FmtLogMessage(::Common::Log::Level::Warning, __FILE__, __LINE__, __VA_ARGS__)
#define LOG_ERROR(log_class, ...)                                                                  \
    ::Common::Log::FmtLogMessage(::Common::Log::Level::Error, __FILE__, __LINE__, __VA_ARGS__)
#define LOG_CRITICAL(log_class, ...)                                                               \
    ::Common::Log::FmtLogMessage(::Common::Log::Level::Critical, __FILE__, __LINE__, __VA_ARGS__)
