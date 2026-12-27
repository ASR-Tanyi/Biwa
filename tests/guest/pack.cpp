// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// guest_pack: turns homebrew test modules (AArch64 ELF files linked with tests/guest/link.ld) into
// what `biwa build` and the runtime read: a work folder with each module as exefs/<name> and as
// modules/<name>.bin and .json, a manifest and npdm.json, and the test port (ports/test) with the
// modules' build IDs filled in.
//
//   guest_pack <work> <ports/test> <port> <name>=<program.elf>...

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "support/nso_builder.h"

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kTitleId = "0100000000001000";  // the test port's

std::vector<std::byte> ReadFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error(std::format("cannot read {}", path.string()));
    }
    const std::vector<char> chars((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::byte> bytes(chars.size());
    std::memcpy(bytes.data(), chars.data(), chars.size());
    return bytes;
}

void WriteFile(const fs::path& path, std::span<const std::byte> bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        throw std::runtime_error(std::format("cannot write {}", path.string()));
    }
}

void WriteText(const fs::path& path, std::string_view text) {
    WriteFile(path, std::as_bytes(std::span(text.data(), text.size())));
}

// Little-endian fields of the ELF file, checked against its size.
class Elf {
   public:
    explicit Elf(std::vector<std::byte> bytes) : bytes_(std::move(bytes)) {
        if (bytes_.size() < 64 ||
            std::memcmp(bytes_.data(),
                        "\x7F"
                        "ELF\x02\x01",
                        6) != 0 ||
            U16(18) != 183) {
            throw std::runtime_error("not a little-endian 64-bit AArch64 ELF file");
        }
    }

    [[nodiscard]] std::uint64_t Get(std::uint64_t offset, unsigned size) const {
        if (offset > bytes_.size() || size > bytes_.size() - offset) {
            throw std::runtime_error("the ELF file is truncated");
        }
        std::uint64_t value = 0;
        std::memcpy(&value, bytes_.data() + offset, size);
        return value;
    }
    [[nodiscard]] std::uint16_t U16(std::uint64_t offset) const { return static_cast<std::uint16_t>(Get(offset, 2)); }
    [[nodiscard]] std::uint32_t U32(std::uint64_t offset) const { return static_cast<std::uint32_t>(Get(offset, 4)); }
    [[nodiscard]] std::uint64_t U64(std::uint64_t offset) const { return Get(offset, 8); }
    [[nodiscard]] std::vector<std::byte> Bytes(std::uint64_t offset, std::uint64_t size) const {
        if (offset > bytes_.size() || size > bytes_.size() - offset) {
            throw std::runtime_error("the ELF file is truncated");
        }
        return {bytes_.begin() + static_cast<std::ptrdiff_t>(offset),
                bytes_.begin() + static_cast<std::ptrdiff_t>(offset + size)};
    }

   private:
    std::vector<std::byte> bytes_;
};

struct Segment {
    std::uint64_t address = 0;
    std::vector<std::byte> bytes;
    std::uint64_t memory_size = 0;
};

// The three PT_LOAD segments, in order: text (R X), rodata (R), data (RW).
std::array<Segment, 3> Segments(const Elf& elf) {
    const std::uint64_t phoff = elf.U64(32);
    const std::uint16_t phentsize = elf.U16(54);
    const std::uint16_t phnum = elf.U16(56);
    std::vector<Segment> loads;
    std::vector<std::uint32_t> flags;
    for (std::uint16_t i = 0; i < phnum; ++i) {
        const std::uint64_t at = phoff + (std::uint64_t{i} * phentsize);
        if (elf.U32(at) != 1) {  // PT_LOAD
            continue;
        }
        flags.push_back(elf.U32(at + 4));
        loads.push_back({.address = elf.U64(at + 16),
                         .bytes = elf.Bytes(elf.U64(at + 8), elf.U64(at + 32)),
                         .memory_size = elf.U64(at + 40)});
    }
    if (loads.size() != 3 || flags[0] != 5 || flags[1] != 4 || flags[2] != 6) {
        throw std::runtime_error("expected three PT_LOAD segments: R X, R, RW (tests/guest/link.ld)");
    }
    for (std::size_t i = 0; i < 3; ++i) {
        if (loads[i].address % 0x1000 != 0 || (i == 0 && loads[i].address != 0) ||
            (i < 2 && loads[i].memory_size != loads[i].bytes.size())) {
            throw std::runtime_error("the segments are not laid out as tests/guest/link.ld lays them out");
        }
    }
    return {std::move(loads[0]), std::move(loads[1]), std::move(loads[2])};
}

// The GNU build ID note's descriptor, zero-padded to 0x20 bytes as an NSO holds it.
std::array<std::uint8_t, 0x20> BuildId(const Elf& elf) {
    const std::uint64_t shoff = elf.U64(40);
    const std::uint16_t shentsize = elf.U16(58);
    const std::uint16_t shnum = elf.U16(60);
    for (std::uint16_t i = 0; i < shnum; ++i) {
        const std::uint64_t at = shoff + (std::uint64_t{i} * shentsize);
        if (elf.U32(at + 4) != 7) {  // SHT_NOTE
            continue;
        }
        const std::uint64_t offset = elf.U64(at + 24);
        const std::uint32_t name_size = elf.U32(offset);
        const std::uint32_t size = elf.U32(offset + 4);
        if (elf.U32(offset + 8) == 3 && name_size == 4 && size <= 0x20) {  // NT_GNU_BUILD_ID, "GNU"
            std::array<std::uint8_t, 0x20> id{};
            const std::vector<std::byte> bytes = elf.Bytes(offset + 16, size);
            std::memcpy(id.data(), bytes.data(), bytes.size());
            return id;
        }
    }
    throw std::runtime_error("no GNU build ID note (link with --build-id)");
}

std::string Hex(std::span<const std::uint8_t> bytes) {
    std::string text;
    for (const std::uint8_t byte : bytes) {
        text += std::format("{:02x}", byte);
    }
    return text;
}

// One module: exefs/<name> (the NSO), and modules/<name>.bin and .json as biwa extract writes them.
// Returns its build ID in hex.
std::string PackModule(const fs::path& elf_path, const fs::path& work, const std::string& name) {
    const Elf elf(ReadFile(elf_path));
    std::array<Segment, 3> segments = Segments(elf);
    biwa::test::NsoBuildOptions options;
    std::string described;
    std::vector<std::byte> image;
    static constexpr std::array<std::string_view, 3> kNames = {"text", "rodata", "data"};
    for (std::size_t i = 0; i < 3; ++i) {
        options.memory_offsets[i] = static_cast<std::uint32_t>(segments[i].address);
        image.resize(std::max<std::size_t>(image.size(), segments[i].address + segments[i].bytes.size()));
        std::memcpy(image.data() + segments[i].address, segments[i].bytes.data(), segments[i].bytes.size());
        described += std::format("{}\"{}\": {{\"memory_offset\": {}, \"size\": {}}}", i == 0 ? "" : ", ", kNames[i],
                                 segments[i].address, segments[i].bytes.size());
        options.segments[i] = std::move(segments[i].bytes);
    }
    options.bss_size = static_cast<std::uint32_t>(segments[2].memory_size - options.segments[2].size());
    options.build_id = BuildId(elf);
    const std::string id = Hex(*options.build_id);
    WriteFile(work / "exefs" / name, biwa::test::BuildNso(options));
    WriteFile(work / "modules" / (name + ".bin"), image);
    WriteText(work / "modules" / (name + ".json"),
              std::format("{{\"name\": \"{}\", \"build_id\": \"{}\", \"image_size\": {}, \"bss_size\": {}, "
                          "\"segments\": {{{}}}}}\n",
                          name, id, image.size(), options.bss_size, described));
    return id;
}

// The work folder (the modules, a manifest, npdm.json) and the test port, its versions naming the
// modules' build IDs.
void Pack(const std::vector<std::pair<std::string, fs::path>>& modules, const fs::path& work, const fs::path& templates,
          const fs::path& port) {
    std::string ids;
    for (const auto& [name, elf] : modules) {
        ids += std::format("{}\"{}\": \"{}\"", ids.empty() ? "" : ", ", name, PackModule(elf, work, name));
    }
    WriteText(work / "manifest.json", std::format("{{\"format\": 1, \"title_id\": \"{}\"}}\n", kTitleId));
    // The console as these programs expect it, whatever the host's language and the user's settings.
    WriteText(work / "settings.json", "{\"version\": 1, \"language\": \"en-US\", \"mode\": \"docked\"}\n");
    WriteText(work / "npdm.json",
              std::format(
                  "{{\"name\": \"test\", \"program_id\": \"{}\", \"main_thread\": {{\"priority\": 44, "
                  "\"core\": 0, \"stack_size\": 65536}}, \"thread_priorities\": {{\"highest\": 24, "
                  "\"lowest\": 59}}, \"cores\": {{\"min\": 0, \"max\": 2}}, \"handle_table_size\": null, "
                  "\"program_type\": null, \"system_resource_size\": 1048576, \"services\": [\"acc:u0\", "
                  "\"aoc:u\", \"apm\", \"appletOE\", \"audout:u\", \"audren:u\", \"biwa*\", \"ectx:aw\", \"fsp-srv\", "
                  "\"hid\", \"hwopus\", \"lm\", \"pctl\", \"pl:u\", \"prepo:u\", \"set\", \"time:u\", \"vi:m\", "
                  "\"vi:u\"]}}\n",
                  kTitleId));

    const std::vector<std::byte> template_bytes = ReadFile(templates / "port.json.in");
    std::string text(reinterpret_cast<const char*>(template_bytes.data()), template_bytes.size());
    const std::string marker = "@MODULES@";
    if (const std::size_t at = text.find(marker); at != std::string::npos) {
        text.replace(at, marker.size(), ids);
    }
    WriteText(port / "port.json", text);
    fs::create_directories(port / "hooks");
}

// A RomFS image of `size` bytes for the file system test: byte i is RomfsByte(i) (tests/guest/fs_main.c
// has the same), which differs at every 256-byte step, so a read from the wrong offset shows.
void WriteRomfs(const fs::path& path, std::uint64_t size) {
    std::vector<std::byte> bytes(size);
    for (std::uint64_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<std::byte>((i ^ (i >> 8) ^ (i >> 16)) & 0xFF);
    }
    WriteFile(path, bytes);
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const std::span<char*> args(argv, static_cast<std::size_t>(argc));
        if (args.size() < 5) {
            std::cerr << "usage: guest_pack <work> <ports/test> <port> <name>=<program.elf>...\n";
            return 1;
        }
        std::vector<std::pair<std::string, fs::path>> modules;
        std::uint64_t romfs_size = 0;
        for (std::size_t i = 4; i < args.size(); ++i) {
            const std::string_view arg = args[i];
            if (arg.starts_with("--romfs=")) {
                romfs_size = std::stoull(std::string(arg.substr(8)));
                continue;
            }
            const std::size_t equals = arg.find('=');
            if (equals == std::string_view::npos) {
                std::cerr << "guest_pack: '" << arg << "' is not <name>=<program.elf>\n";
                return 1;
            }
            modules.emplace_back(std::string(arg.substr(0, equals)), fs::path(arg.substr(equals + 1)));
        }
        Pack(modules, args[1], args[2], args[3]);
        if (romfs_size != 0) {
            const fs::path work = args[1];
            WriteRomfs(work / "romfs.bin", romfs_size);
            // Two add-on contents, 2 and 10 (tests/guest/fs_main.c), and a file that is not one.
            fs::create_directories(work / "aoc");
            WriteRomfs(work / "aoc" / "2.bin", 0x2000);
            WriteRomfs(work / "aoc" / "10.bin", 0x10);
            WriteRomfs(work / "aoc" / "10.bin.part", 0x10);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "guest_pack: " << error.what() << '\n';
        return 1;
    }
}
