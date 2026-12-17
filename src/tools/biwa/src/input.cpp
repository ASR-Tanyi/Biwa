// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// `biwa input`: the key-map editor, or with --show the key map a game would use
// (docs/design/08-audio-input-media.md, "Input").

#include "biwa/window/input.h"

#include <filesystem>
#include <format>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>

#include "biwa/cli/run.h"
#include "biwa/core/error.h"
#include "biwa/core/json.h"
#include "biwa/window/editor.h"
#include "commands.h"

namespace biwa::cli {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kUsage = "[--show] [--global <input.json>] [<work>]";

fs::path PathOf(std::string_view text) { return {std::u8string(text.begin(), text.end())}; }

}  // namespace

int RunInput(Args args, std::ostream& out, std::ostream& err) {
    bool show = false;
    std::optional<fs::path> global = window::GlobalInputConfigPath();
    std::optional<fs::path> work;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--show") {
            show = true;
        } else if (arg == "--global") {
            if (i + 1 == args.size()) {
                return UsageError("input", kUsage, "--global needs a file", err);
            }
            global = PathOf(args[++i]);
        } else if (arg.starts_with('-') || work) {
            return UsageError("input", kUsage, std::format("unexpected argument '{}'", arg), err);
        } else {
            work = PathOf(arg);
        }
    }
    std::error_code ec;
    if (work && !fs::is_directory(*work, ec)) {
        return Report("input", Error(Errc::kNotFound, std::format("{} is not a folder", PathText(*work))), err);
    }
    const window::InputFiles files{.global = global, .game = work ? std::optional(*work / "input.json") : std::nullopt};
    if (show) {
        Result<window::InputConfig> config = window::LoadInputConfig(files.global, files.game);
        if (!config) {
            return Report("input", config.error(), err);
        }
        out << window::InputConfigJson(*config).dump(2) << '\n';
        return kExitOk;
    }
    if (Status run = window::RunInputEditor(files); !run) {
        return Report("input", run.error(), err);
    }
    return kExitOk;
}

}  // namespace biwa::cli
