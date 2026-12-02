// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "support/nso_builder.h"
#include "support/pfs0_builder.h"

namespace biwa::test {

// A small module: .text starts with a branch and MOD0; code at 0x40 calls f at 0x50, a dynamic
// symbol. .rodata holds the symbol table, strings and DT_HASH; .data the dynamic section.
inline std::vector<std::byte> TestModule() {
    std::vector<std::byte> text(0x100);
    PutU32(text, 0x00, 0x14000010);  // b 0x40
    PutU32(text, 0x04, 8);           // MOD0 at 8
    std::memcpy(text.data() + 8, "MOD0", 4);
    const auto relative = [](std::uint32_t target) { return target - 8; };
    PutU32(text, 0x0C, relative(0x2000));  // .dynamic
    PutU32(text, 0x10, relative(0x2100));  // .bss
    PutU32(text, 0x14, relative(0x2200));
    PutU32(text, 0x18, relative(0x1300));  // .eh_frame_hdr: empty
    PutU32(text, 0x1C, relative(0x1300));
    PutU32(text, 0x20, relative(0x2100));
    PutU32(text, 0x40, 0x94000004);  // bl f
    PutU32(text, 0x44, 0xB4000040);  // cbz x0, 0x4c
    PutU32(text, 0x48, 0xD503201F);  // nop
    PutU32(text, 0x4C, 0xD65F03C0);  // ret
    PutU32(text, 0x50, 0xD65F03C0);  // f: ret

    std::vector<std::byte> rodata(0x300);
    PutU32(rodata, 0x18, 1);         // symbol 1: name "f"
    rodata[0x1C] = std::byte{0x12};  // global function
    rodata[0x1E] = std::byte{1};     // defined
    PutU64(rodata, 0x20, 0x50);      // value
    rodata[0x101] = std::byte{'f'};  // strings at 0x1100: "\0f\0"
    PutU32(rodata, 0x200, 1);        // DT_HASH at 0x1200: one bucket, two symbols
    PutU32(rodata, 0x204, 2);

    std::vector<std::byte> data(0x100);
    const std::vector<std::uint64_t> dynamic = {6, 0x1000, 5, 0x1100, 10, 3, 4, 0x1200, 0, 0};
    for (std::size_t i = 0; i < dynamic.size(); ++i) {
        PutU64(data, i * 8, dynamic[i]);
    }
    biwa::test::NsoBuildOptions options;
    options.segments = {text, rodata, data};
    options.bss_size = 0x100;
    return biwa::test::BuildNso(options);
}

}  // namespace biwa::test
