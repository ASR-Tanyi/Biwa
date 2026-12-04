// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/a64/lifted.h"
#include "biwa/core/error.h"
#include "biwa/rt/kernel.h"

// The loader (docs/design/05-runtime-os.md, "Loader and boot"): puts the game's modules into guest
// memory the way Horizon's loader does, at the addresses the executable was lifted for.

namespace biwa::rt {

// Where a segment lies in a module's image.
struct Segment {
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
};

// A module of the work folder: modules/<name>.bin, its memory image, and modules/<name>.json.
struct ModuleFile {
    std::string name;
    std::array<std::uint8_t, 0x20> build_id{};
    std::vector<std::byte> image;  // .text, .rodata and .data at their offsets
    Segment text;
    Segment rodata;
    Segment data;
    std::uint64_t bss_size = 0;  // after .data

    // The pages the module takes, .bss included, as Horizon's loader counts them.
    [[nodiscard]] std::uint64_t PageSize() const;
};

// Errc::kNotFound / kIo for the files, Errc::kCorrupt for a description that does not fit the image.
Result<ModuleFile> ReadModuleFile(const std::filesystem::path& work, std::string_view name);

// The memory an application may use on a 4 GB console (the application pool), until the reported
// system sets it.
inline constexpr std::uint64_t kApplicationMemorySize = std::uint64_t{3285} << 20;

// The process as the work folder's npdm.json describes it (program ID, core and priority masks,
// the main thread's priority, core and stack size, the handle table's size, whether it is an
// application, the services it may use), with kApplicationMemorySize and fresh random entropy. Errc::kNotFound / kIo
// for the file, Errc::kCorrupt for what does not fit.
Result<ProcessInfo> ReadProcessInfo(const std::filesystem::path& work);

// Maps the executable's modules (`modules`, from biwa_modules; `files[i]` is modules[i]'s) as
// Horizon's loader does:
// 1. Each module's build ID must be the one the executable was lifted from; otherwise nothing is
//    mapped and the error (Errc::kInvalidArgument) names the module that changed.
// 2. The images and zeroed .bss go to their addresses, in pages of code memory (MemoryState::kCode,
//    no permission), the modules being one mapping.
// 3. The port's patches are written over them, as biwa build wrote them before lifting.
// 4. Each segment gets its permission: .text R-X and .rodata R-- (kCode), .data and .bss RW-
//    (kCodeData). Host pages of .text and .rodata become read-only; lifted code never runs from
//    them, but the interpreter, the unwinder and data reads use them.
Status LoadModules(Kernel& kernel, std::span<const BiwaModule> modules, std::span<const ModuleFile> files,
                   std::span<const BiwaPatch> patches);

}  // namespace biwa::rt
