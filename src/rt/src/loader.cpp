// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/loader.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <format>
#include <random>
#include <system_error>
#include <utility>

#include "biwa/a64/a64_sem.h"
#include "biwa/core/file.h"
#include "biwa/core/hex.h"
#include "biwa/core/json.h"
#include "biwa/platform/virtual_memory.h"
#include "biwa/rt/address_space.h"

namespace biwa::rt {
namespace {

std::uint64_t PageUp(std::uint64_t value) { return (value + platform::kPageSize - 1) & ~(platform::kPageSize - 1); }

std::string PathText(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

Status SetPages(Kernel& kernel, std::uint64_t address, std::uint64_t size, MemoryState state,
                std::uint32_t permission) {
    if (size == 0) {
        return {};
    }
    return kernel.memory().Set(address, PageUp(size), {.state = state, .permission = permission});
}

}  // namespace

std::uint64_t ModuleFile::PageSize() const {
    return PageUp(std::max({text.offset + text.size, rodata.offset + rodata.size, data.offset + data.size}) + bss_size);
}

Result<ModuleFile> ReadModuleFile(const std::filesystem::path& work, std::string_view name) {
    const std::filesystem::path folder = work / "modules";
    const std::filesystem::path described = folder / (std::string(name) + ".json");
    Result<Json> json = ReadJson(described);
    if (!json) {
        return std::unexpected(std::move(json).error());
    }
    Result<std::vector<std::byte>> image = ReadFileBytes(folder / (std::string(name) + ".bin"));
    if (!image) {
        return std::unexpected(std::move(image).error());
    }
    ModuleFile file;
    file.name = name;
    file.image = std::move(*image);
    try {
        Result<std::vector<std::uint8_t>> id = ParseHex(json->at("build_id").get<std::string>());
        if (!id || id->size() != file.build_id.size()) {
            return Failf(Errc::kCorrupt, "{}: the build ID is not 32 bytes of hex", PathText(described));
        }
        std::ranges::copy(*id, file.build_id.begin());
        const Json& segments = json->at("segments");
        for (auto [key, segment] : {std::pair{"text", &file.text}, {"rodata", &file.rodata}, {"data", &file.data}}) {
            segment->offset = segments.at(key).at("memory_offset").get<std::uint64_t>();
            segment->size = segments.at(key).at("size").get<std::uint64_t>();
            if (segment->offset > file.image.size() || segment->size > file.image.size() - segment->offset) {
                return Failf(Errc::kCorrupt, "{}: .{} ends past the image's {:#x} bytes", PathText(described), key,
                             file.image.size());
            }
        }
        file.bss_size = json->at("bss_size").get<std::uint64_t>();
    } catch (const Json::exception& e) {
        return Failf(Errc::kCorrupt, "{}: {}", PathText(described), e.what());
    }
    return file;
}

Result<ProcessInfo> ReadProcessInfo(const std::filesystem::path& work) {
    const std::filesystem::path path = work / "npdm.json";
    Result<Json> json = ReadJson(path);
    if (!json) {
        return std::unexpected(std::move(json).error());
    }
    ProcessInfo process{.memory_size = kApplicationMemorySize};
    const auto bits = [](std::uint64_t low, std::uint64_t high) {
        return high < 64 && low <= high ? ((~std::uint64_t{0}) >> (63 - high)) & ~((std::uint64_t{1} << low) - 1) : 0;
    };
    try {
        const std::string id = json->at("program_id").get<std::string>();
        const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), process.program_id, 16);
        if (error != std::errc{} || end != id.data() + id.size() || id.size() != 16) {
            return Failf(Errc::kCorrupt, "{}: program_id '{}' is not 16 hex digits", PathText(path), id);
        }
        const Json& main_thread = json->at("main_thread");
        process.main_thread_priority = main_thread.at("priority").get<std::uint32_t>();
        process.ideal_core = main_thread.at("core").get<std::int32_t>();
        process.main_stack_size = main_thread.at("stack_size").get<std::uint64_t>();
        if (json->contains("cores")) {
            process.core_mask = bits(json->at("cores").at("min").get<std::uint64_t>(),
                                     json->at("cores").at("max").get<std::uint64_t>());
        }
        if (json->contains("thread_priorities")) {
            process.priority_mask = bits(json->at("thread_priorities").at("highest").get<std::uint64_t>(),
                                         json->at("thread_priorities").at("lowest").get<std::uint64_t>());
        }
        if (const Json& size = json->value("handle_table_size", Json()); !size.is_null()) {
            process.handle_table_size = size.get<std::uint32_t>();
        }
        process.system_resource_size = json->value("system_resource_size", std::uint64_t{0});
        if (const Json& type = json->value("program_type", Json()); !type.is_null()) {
            process.is_application = type.get<std::uint32_t>() == 1;
        }
        if (!json->contains("services")) {
            return Failf(Errc::kCorrupt, "{}: no services (from a biwa extract older than this runtime): extract again",
                         PathText(path));
        }
        process.services = json->at("services").get<std::vector<std::string>>();
    } catch (const Json::exception& e) {
        return Failf(Errc::kCorrupt, "{}: {}", PathText(path), e.what());
    }
    std::random_device random;
    for (std::uint64_t& entropy : process.random_entropy) {
        entropy = (std::uint64_t{random()} << 32) | random();
    }
    process.work = work;
    return process;
}

Status LoadModules(Kernel& kernel, std::span<const BiwaModule> modules, std::span<const ModuleFile> files,
                   std::span<const BiwaPatch> patches) {
    if (modules.size() != files.size() || modules.empty()) {
        return Failf(Errc::kInvalidArgument, "{} modules for {} module files", modules.size(), files.size());
    }
    for (std::size_t i = 0; i < modules.size(); ++i) {
        const BiwaModule& module = modules[i];
        const ModuleFile& file = files[i];
        if (file.name != module.name) {
            return Failf(Errc::kInvalidArgument, "module {} where the executable has {}", file.name, module.name);
        }
        if (std::memcmp(file.build_id.data(), module.build_id, file.build_id.size()) != 0) {
            return Failf(Errc::kInvalidArgument,
                         "{} has changed: its build ID is {}, the executable was built from {}; build it again",
                         module.name, ToHex(file.build_id), ToHex(std::span(module.build_id)));
        }
        if (file.PageSize() != module.size || module.base % platform::kPageSize != 0 ||
            (i > 0 && module.base < modules[i - 1].base + modules[i - 1].size)) {
            return Failf(Errc::kCorrupt, "{}: {:#x} bytes at {:#x} do not fit the executable's layout", module.name,
                         file.PageSize(), module.base);
        }
    }

    // The images and zeroed .bss, as one mapping of code memory (the modules lie one after another).
    const std::uint64_t first = modules.front().base;
    const std::uint64_t end = modules.back().base + modules.back().size;
    BIWA_RETURN_IF_ERROR(CommitGuest(first, end - first, platform::Protection::kReadWrite));
    BIWA_RETURN_IF_ERROR(kernel.memory().Set(first, end - first, {.state = MemoryState::kCode}, Mapping::kMap));
    for (std::size_t i = 0; i < modules.size(); ++i) {
        std::memcpy(sem_host(modules[i].base), files[i].image.data(), files[i].image.size());
    }

    for (const BiwaPatch& patch : patches) {
        const std::uint64_t size = std::uint64_t{patch.count} * 4;
        const auto in_text = [&](std::size_t i) {
            const Segment& text = files[i].text;
            return patch.address >= modules[i].base + text.offset &&
                   patch.address - (modules[i].base + text.offset) <= text.size &&
                   size <= text.size - (patch.address - (modules[i].base + text.offset));
        };
        std::size_t i = 0;
        while (i < modules.size() && !in_text(i)) {
            ++i;
        }
        if (i == modules.size()) {
            return Failf(Errc::kInvalidArgument, "the patch at {:#x} is in no module's .text", patch.address);
        }
        for (std::uint32_t word = 0; word < patch.count; ++word) {
            sem_write(patch.address + (std::uint64_t{word} * 4), 4, patch.words[word]);
        }
    }

    for (std::size_t i = 0; i < modules.size(); ++i) {
        const ModuleFile& file = files[i];
        const std::uint64_t base = modules[i].base;
        BIWA_RETURN_IF_ERROR(SetPages(kernel, base + file.text.offset, file.text.size, MemoryState::kCode,
                                      kPermissionRead | kPermissionExecute));
        BIWA_RETURN_IF_ERROR(
            SetPages(kernel, base + file.rodata.offset, file.rodata.size, MemoryState::kCode, kPermissionRead));
        BIWA_RETURN_IF_ERROR(SetPages(kernel, base + file.data.offset, file.data.size + file.bss_size,
                                      MemoryState::kCodeData, kPermissionRead | kPermissionWrite));
        for (const Segment& segment : {file.text, file.rodata}) {
            if (segment.size != 0) {
                BIWA_RETURN_IF_ERROR(
                    ProtectGuest(base + segment.offset, PageUp(segment.size), platform::Protection::kRead));
            }
        }
    }
    return {};
}

}  // namespace biwa::rt
