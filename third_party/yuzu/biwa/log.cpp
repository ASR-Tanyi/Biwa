// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The ported shader recompiler's log sink and assertion failures. A failed assertion or unreachable
// code throws Shader::LogicError, so translating one shader fails and says why; nothing aborts.
#include <atomic>
#include <string>

#include "common/assert.h"
#include "common/logging/log.h"
#include "shader_recompiler/exception.h"

namespace Common::Log {
namespace {
std::atomic<Sink> g_sink{nullptr};
}  // namespace

void SetSink(Sink sink) { g_sink.store(sink); }

void Write(Level level, const char* file, unsigned line, const char* format, const fmt::format_args& args) {
    if (const Sink sink = g_sink.load(); sink != nullptr) {
        sink(level, file, line, fmt::vformat(format, args));
    }
}

}  // namespace Common::Log

void assert_fail_impl() { throw Shader::LogicError("assertion failed in the shader recompiler"); }

void unreachable_impl() { throw Shader::LogicError("unreachable code reached in the shader recompiler"); }
