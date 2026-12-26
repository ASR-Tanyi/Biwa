// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/platform/process.h"

#include <cerrno>
#include <filesystem>
#include <format>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <spawn.h>
#include <sys/wait.h>

extern char** environ;  // NOLINT(readability-redundant-declaration): POSIX declares it nowhere
#endif

namespace biwa::platform {

std::string WindowsCommandLine(std::span<const std::string> args) {
    std::string line;
    for (const std::string& arg : args) {
        if (!line.empty()) {
            line += ' ';
        }
        if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
            line += arg;
            continue;
        }
        // Quoted: backslashes are literal except before a quote, where each one doubles.
        line += '"';
        std::size_t backslashes = 0;
        for (const char ch : arg) {
            if (ch == '\\') {
                ++backslashes;
                continue;
            }
            line.append(ch == '"' ? (2 * backslashes) + 1 : backslashes, '\\');
            backslashes = 0;
            line += ch;
        }
        line.append(2 * backslashes, '\\');
        line += '"';
    }
    return line;
}

Result<std::filesystem::path> ExecutablePath() {
#ifdef _WIN32
    std::wstring name(MAX_PATH, L'\0');
    while (true) {
        const DWORD size = GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size()));
        if (size == 0) {
            return Failf(Errc::kIo, "GetModuleFileName: error {}", GetLastError());
        }
        if (size < name.size()) {
            name.resize(size);
            return std::filesystem::path(name);
        }
        name.resize(name.size() * 2);  // cut short
    }
#else
    std::error_code ec;
    std::filesystem::path path = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) {
        return Failf(Errc::kIo, "/proc/self/exe: {}", ec.message());
    }
    return path;
#endif
}

Result<int> RunProgram(std::span<const std::string> args) {
    if (args.empty()) {
        return Fail(Errc::kInvalidArgument, "no program to run");
    }
#ifdef _WIN32
    const std::string line = WindowsCommandLine(args);
    const int wide_size = MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(wide_size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), wide.data(), wide_size);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (CreateProcessW(nullptr, wide.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &process) == 0) {
        return Failf(Errc::kIo, "cannot run {}: Windows error {}", args[0], GetLastError());
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(code);
#else
    std::vector<std::string> copies(args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(copies.size() + 1);
    for (std::string& arg : copies) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    pid_t pid = 0;
    if (const int error = posix_spawnp(&pid, argv[0], nullptr, nullptr, argv.data(), environ); error != 0) {
        return Failf(Errc::kIo, "cannot run {}: {}", args[0], std::generic_category().message(error));
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            const int error = errno;
            return Failf(Errc::kIo, "waiting for {}: {}", args[0], std::generic_category().message(error));
        }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}

}  // namespace biwa::platform
