// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// guest_pack: turns a homebrew test program (an AArch64 ELF linked with tests/guest/link.ld) into
// what `biwa build` reads: a work folder with the program as exefs/main and a manifest, and the
// test port (ports/test) with the program's build ID filled in.
//
//   guest_pack <program.elf> <work> <ports/test> <port>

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

void Pack(const fs::path& elf_path, const fs::path& work, const fs::path& templates, const fs::path& port) {
    const Elf elf(ReadFile(elf_path));
    std::array<Segment, 3> segments = Segments(elf);
    biwa::test::NsoBuildOptions options;
    for (std::size_t i = 0; i < 3; ++i) {
        options.memory_offsets[i] = static_cast<std::uint32_t>(segments[i].address);
        options.segments[i] = std::move(segments[i].bytes);
    }
    options.bss_size = static_cast<std::uint32_t>(segments[2].memory_size - options.segments[2].size());
    options.build_id = BuildId(elf);
    WriteFile(work / "exefs" / "main", biwa::test::BuildNso(options));
    WriteText(work / "manifest.json", std::format("{{\"format\": 1, \"title_id\": \"{}\"}}\n", kTitleId));

    std::string id;
    for (const std::uint8_t byte : *options.build_id) {
        id += std::format("{:02x}", byte);
    }
    const std::vector<std::byte> template_bytes = ReadFile(templates / "port.json.in");
    std::string text(reinterpret_cast<const char*>(template_bytes.data()), template_bytes.size());
    const std::string marker = "@MAIN_BUILD_ID@";
    if (const std::size_t at = text.find(marker); at != std::string::npos) {
        text.replace(at, marker.size(), id);
    }
    WriteText(port / "port.json", text);
    fs::create_directories(port / "hooks");
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 5) {
            std::cerr << "usage: guest_pack <program.elf> <work> <ports/test> <port>\n";
            return 1;
        }
        Pack(argv[1], argv[2], argv[3], argv[4]);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "guest_pack: " << error.what() << '\n';
        return 1;
    }
}
