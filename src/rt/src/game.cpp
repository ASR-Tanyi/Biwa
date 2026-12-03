// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/game.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <iostream>
#include <string>
#include <vector>

#include "biwa/rt/address_space.h"
#include "biwa/rt/kernel.h"
#include "biwa/rt/loader.h"

namespace biwa::rt {
namespace {

constexpr int kExitStart = 2;
constexpr int kExitStopped = 3;
constexpr std::uint64_t kReturn = 0xFFFF'FFFF'FFFF'F000;  // where the first module's entry returns to

// "main+0x1234" for an address in a module, else the address.
std::string Where(std::span<const BiwaModule> modules, std::uint64_t address) {
    for (const BiwaModule& module : modules) {
        if (address >= module.base && address - module.base < module.size) {
            return std::format("{}+{:#x}", module.name, address - module.base);
        }
    }
    return std::format("{:#x}", address);
}

}  // namespace

int RunGame(const GameTables& tables, std::span<const std::string_view> args, std::ostream& err) {
    bool interpret = false;
    std::filesystem::path work;
    for (const std::string_view arg : args) {
        if (arg == "--interp") {
            interpret = true;
        } else if (work.empty() && !arg.starts_with('-')) {
            work = std::filesystem::path(std::u8string(arg.begin(), arg.end()));
        } else {
            err << std::format("biwa: unexpected argument '{}'\nusage: <game> [--interp] <work>\n", arg);
            return kExitStart;
        }
    }
    if (work.empty() || tables.modules.empty()) {
        err << "usage: <game> [--interp] <work>\n";
        return kExitStart;
    }
    const auto fail = [&](const Error& error) {
        err << "biwa: " << error.message() << '\n';
        return kExitStart;
    };

    Result<std::byte*> window = GuestWindow();
    if (!window) {
        return fail(window.error());
    }
#if defined(_WIN32) && !defined(BIWA_GUEST_OFFSET)
    if (!WindowReservedBeforeMain()) {
        return fail(
            Error(Errc::kInternal, "the executable's TLS callback did not reserve the guest window before main"));
    }
#endif
    Result<ProcessInfo> process = ReadProcessInfo(work);
    if (!process) {
        return fail(process.error());
    }
    std::vector<ModuleFile> files;
    for (const BiwaModule& module : tables.modules) {
        Result<ModuleFile> file = ReadModuleFile(work, module.name);
        if (!file) {
            return fail(file.error());
        }
        files.push_back(std::move(*file));
    }
    Kernel kernel(*process);
    if (Status loaded = LoadModules(kernel, tables.modules, files, tables.patches); !loaded) {
        return fail(loaded.error());
    }
    Code code = tables.code;
    if (interpret) {
        code.functions = {};
        code.resume_sites = {};
    }
    SetCode(code);
    BiwaCpu c{};
    if (Result<std::shared_ptr<Thread>> thread = kernel.StartMainThread(tables.modules.front().base, c); !thread) {
        return fail(thread.error());
    }
    c.x[30] = kReturn;
    InstallKernel(&kernel);
    int code_out = 0;
    try {
        Run(c, kReturn);
        code_out = static_cast<int>(c.x[0] & 0xFF);
    } catch (const GuestStop& stop) {
        if (stop.kind == GuestStop::Kind::kExitThread) {
            kernel.ExitMainThread();  // the process ends with its last thread
        } else if (stop.kind != GuestStop::Kind::kExit) {
            err << std::format("biwa: {} ({:#x}) at {}\n", stop.what(), stop.detail, Where(tables.modules, stop.pc));
            code_out = kExitStopped;
        }
    }
    if (kernel.RunningThreads() != 0) {  // svcExitProcess ends every thread; so does a stop
        err.flush();
        std::fflush(nullptr);
        std::_Exit(code_out);
    }
    InstallKernel(nullptr);
    return code_out;
}

}  // namespace biwa::rt

extern "C" int biwa_run_game(int argc, char** argv, const BiwaGame* game) {
    const std::span<char*> given(argv, static_cast<std::size_t>(argc));
    std::vector<std::string_view> args;
    for (std::size_t i = 1; i < given.size(); ++i) {
        args.emplace_back(given[i]);
    }
    const biwa::rt::GameTables tables{.modules = std::span(game->modules, game->modules_count),
                                      .code = {.functions = std::span(game->functions, game->functions_count),
                                               .hooks = std::span(game->hooks, game->hooks_count),
                                               .strict_fp = game->strict_fp != 0,
                                               .resume_sites = std::span(game->resume_sites, game->resume_sites_count)},
                                      .patches = std::span(game->patches, game->patches_count)};
    return biwa::rt::RunGame(tables, args, std::cerr);
}
