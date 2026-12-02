// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/coverage.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "biwa/core/file.h"

namespace biwa::rt {
namespace {

std::mutex g_mutex;
std::set<std::uint64_t> g_starts;  // guarded by g_mutex

std::string PathText(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

}  // namespace

void RecordInterpreterStart(std::uint64_t address) {
    const std::scoped_lock lock(g_mutex);
    g_starts.insert(address);
}

std::vector<std::uint64_t> InterpreterStarts() {
    const std::scoped_lock lock(g_mutex);
    return {g_starts.begin(), g_starts.end()};
}

void ClearInterpreterStarts() {
    const std::scoped_lock lock(g_mutex);
    g_starts.clear();
}

Result<std::vector<std::uint64_t>> ReadCoverage(const std::filesystem::path& file) {
    Result<std::string> text = ReadFileText(file);
    if (!text) {
        return std::unexpected(std::move(text).error());
    }
    std::vector<std::uint64_t> offsets;
    std::string_view rest = *text;
    for (std::size_t number = 1; !rest.empty(); ++number) {
        const std::size_t end = std::min(rest.find('\n'), rest.size());
        std::string_view line = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.remove_suffix(1);
        }
        if (line.empty() || line.starts_with('#')) {
            continue;
        }
        std::uint64_t offset = 0;
        const std::string_view digits = line.substr(line.starts_with("0x") ? 2 : 0);
        const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), offset, 16);
        if (!line.starts_with("0x") || digits.empty() || ec != std::errc() || ptr != digits.data() + digits.size()) {
            return Failf(Errc::kCorrupt, "{}:{}: '{}' is not an offset like 0x1234", PathText(file), number, line);
        }
        offsets.push_back(offset);
    }
    return offsets;
}

Status WriteCoverage(const std::filesystem::path& dir, std::span<const BiwaModule> modules) {
    std::map<std::size_t, std::set<std::uint64_t>> by_module;  // module index -> offsets
    for (const std::uint64_t address : InterpreterStarts()) {
        for (std::size_t i = 0; i < modules.size(); ++i) {
            if (address >= modules[i].base && address - modules[i].base < modules[i].size) {
                by_module[i].insert(address - modules[i].base);
                break;
            }
        }
    }
    for (auto& [index, offsets] : by_module) {
        const std::filesystem::path file = dir / (std::string(modules[index].name) + ".tsv");
        std::error_code ec;
        if (std::filesystem::exists(file, ec)) {
            Result<std::vector<std::uint64_t>> earlier = ReadCoverage(file);
            if (!earlier) {
                return std::unexpected(std::move(earlier).error());
            }
            offsets.insert(earlier->begin(), earlier->end());
        }
        std::string text = std::format(
            "# Where the interpreter started in {}, as offsets from its base. biwa build reads them as entries.\n",
            modules[index].name);
        for (const std::uint64_t offset : offsets) {
            text += std::format("{:#x}\n", offset);
        }
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            return Failf(Errc::kIo, "{}: {}", PathText(dir), ec.message());
        }
        BIWA_RETURN_IF_ERROR(
            WriteFileAtomic(file, std::span(reinterpret_cast<const std::byte*>(text.data()), text.size())));
    }
    return {};
}

}  // namespace biwa::rt
