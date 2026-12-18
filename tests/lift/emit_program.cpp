// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "lift/emit_program.h"

#include <cstring>
#include <string>
#include <utility>

namespace biwa::test {

lift::Module Program() {
    const std::vector<std::pair<std::uint64_t, std::uint32_t>> code = {
        {0x000, 0xAA1E03F3},  // main: mov x19, x30
        {0x004, 0x9400003F},  // bl square
        {0x008, 0x9400007E},  // bl table
        {0x00C, 0x940000BD},  // bl jumper
        {0x010, 0x940000FC},  // bl taken
        {0x014, 0x9400013B},  // bl hooked
        {0x018, 0x9400017A},  // bl fpcr
        {0x01C, 0xD40000A1},  // svc #5
        {0x020, 0x940001F8},  // bl out_of_range
        {0x024, 0xAA1303FE},  // mov x30, x19
        {0x028, 0x140001B6},  // b tail
        {0x100, 0x9B007C00},  // square: mul x0, x0, x0
        {0x104, 0xD65F03C0},  // ret
        {0x200, 0x71000C1F},  // table: cmp w0, #3
        {0x204, 0x54000208},  // b.hi 0x244
        {0x208, 0x2A0003E8},  // mov w8, w0
        {0x20C, 0xD503201F},  // nop
        {0x210, 0x10006F89},  // adr x9, 0x1000: a table of bytes
        {0x214, 0x1000008A},  // adr x10, 0x224
        {0x218, 0x3868692B},  // ldrb w11, [x9, x8]
        {0x21C, 0x8B0B094A},  // add x10, x10, x11, lsl #2
        {0x220, 0xD61F0140},  // br x10
        {0x224, 0x52800020},  // mov w0, #1
        {0x228, 0xD65F03C0},  // ret
        {0x22C, 0x52800040},  // mov w0, #2
        {0x230, 0xD65F03C0},  // ret
        {0x234, 0x52800060},  // mov w0, #3
        {0x238, 0xD65F03C0},  // ret
        {0x23C, 0x52800080},  // mov w0, #4
        {0x240, 0xD65F03C0},  // ret
        {0x244, 0x52800000},  // mov w0, #0
        {0x248, 0xD65F03C0},  // ret
        {0x300, 0x10000081},  // jumper: adr x1, 0x310 (inside the FDE: no function)
        {0x304, 0x91002800},  // add x0, x0, #10
        {0x308, 0xD65F0020},  // ret x1
        {0x30C, 0xD4200000},  // brk #0
        {0x310, 0x91005000},  // add x0, x0, #20
        {0x314, 0xD65F03C0},  // ret
        {0x400, 0x910FA000},  // taken: add x0, x0, #1000
        {0x404, 0xD65F03C0},  // ret
        {0x500, 0x91000400},  // hooked: add x0, x0, #1
        {0x504, 0x91000800},  // add x0, x0, #2 (the hook is before it)
        {0x508, 0xD65F03C0},  // ret
        {0x600, 0x1E611003},  // fpcr: fmov d3, #3.0
        {0x604, 0x9E620001},  // scvtf d1, x0
        {0x608, 0xD2A00802},  // mov x2, #0x400000 (RMode: towards plus infinity)
        {0x60C, 0xD51B4402},  // msr fpcr, x2
        {0x610, 0x1E631821},  // fdiv d1, d1, d3
        {0x614, 0x9E660020},  // fmov x0, d1
        {0x618, 0xD51B441F},  // msr fpcr, xzr
        {0x61C, 0xD65F03C0},  // ret
        {0x700, 0x91000C00},  // tail: add x0, x0, #3
        {0x704, 0xD65F03C0},  // ret
        {0x800, 0xAA1E03F4},  // out_of_range: mov x20, x30
        {0x804, 0x97FFFE3F},  // bl square, the end of the FDE
        {0x808, 0x91001400},  // after: add x0, x0, #5
        {0x80C, 0xAA1403FE},  // mov x30, x20
        {0x810, 0xD65F03C0},  // ret
        {0x900, 0x91000400},  // tail_taken: add x0, x0, #1
        {0x904, 0x17FFFEBF},  // b taken
        {0xA00, 0xD0000010},  // plt: adrp x16, 0x2000
        {0xA04, 0xF9400E11},  // ldr x17, [x16, #0x18]
        {0xA08, 0x91006210},  // add x16, x16, #0x18
        {0xA0C, 0xD61F0220},  // br x17
        {0xA40, 0xD0000010},  // plt2: adrp x16, 0x2000
        {0xA44, 0xF9401211},  // ldr x17, [x16, #0x20]
        {0xA48, 0x91008210},  // add x16, x16, #0x20
        {0xA4C, 0xD61F0220},  // br x17
        {0xA80, 0xD0000010},  // plt3: adrp x16, 0x2000
        {0xA84, 0xF9401611},  // ldr x17, [x16, #0x28]
        {0xA88, 0x9100A210},  // add x16, x16, #0x28
        {0xA8C, 0xD61F0220},  // br x17
        {0xB00, 0xAA1E03F5},  // calls_imports: mov x21, x30
        {0xB04, 0x97FFFFBF},  // bl plt
        {0xB08, 0x97FFFFCE},  // bl plt2
        {0xB0C, 0x97FFFFDD},  // bl plt3
        {0xB10, 0xAA1503FE},  // mov x30, x21
        {0xB14, 0xD65F03C0},  // ret
        {0xC00, 0xAA1E03F6},  // calls_indirect: mov x22, x30
        {0xC04, 0x10FFA7E5},  // adr x5, square
        {0xC08, 0xD63F00A0},  // blr x5
        {0xC0C, 0xAA1603FE},  // mov x30, x22
        {0xC10, 0xD65F03C0},  // ret
        {0xD00, 0x91000400},  // breaks: add x0, x0, #1
        {0xD04, 0xD42000E0},  // brk #7
        {0xD40, 0x91000400},  // undefined: add x0, x0, #1
        {0xD44, 0x00000000},  // udf #0
        {0xE00, 0x91000400},  // adds_three: add x0, x0, #1
        {0xE04, 0x91000800},  // add x0, x0, #2
        {0xE08, 0xD65F03C0},  // ret
        {0xE0C, 0x91002800},  // from_coverage: add x0, x0, #10
        {0xE10, 0x17FFFFFD},  // b 0xE04 (back, inside the FDE, no entry)
        {0xE20, 0x12000408},  // masked_table: and w8, w0, #3, the only bound
        {0xE24, 0x10000EE9},  // adr x9, 0x1000: kTable's bytes
        {0xE28, 0x100000AA},  // adr x10, 0xE3C
        {0xE2C, 0x3868692B},  // ldrb w11, [x9, x8]
        {0xE30, 0x8B0B094A},  // add x10, x10, x11, lsl #2
        {0xE34, 0xD61F0140},  // br x10
        {0xE38, 0xD4200020},  // brk #1
        {0xE3C, 0x52800020},  // mov w0, #1
        {0xE40, 0xD65F03C0},  // ret
        {0xE44, 0x52800040},  // mov w0, #2
        {0xE48, 0xD65F03C0},  // ret
        {0xE4C, 0x52800060},  // mov w0, #3
        {0xE50, 0xD65F03C0},  // ret
        {0xE54, 0x52800080},  // mov w0, #4
        {0xE58, 0xD65F03C0},  // ret
        {0xF00, 0xA9BE7BFD},  // sum_of_squares: stp x29, x30, [sp, #-32]!
        {0xF04, 0x910003FD},  // mov x29, sp
        {0xF08, 0xA90153F3},  // stp x19, x20, [sp, #16]
        {0xF0C, 0xAA0003F3},  // mov x19, x0
        {0xF10, 0xAA1F03F4},  // mov x20, xzr
        {0xF14, 0xB40000D3},  // cbz x19, 0xF2C
        {0xF18, 0xAA1303E0},  // loop: mov x0, x19
        {0xF1C, 0x97FFFC79},  // bl square
        {0xF20, 0x8B000294},  // add x20, x20, x0
        {0xF24, 0xF1000673},  // subs x19, x19, #1
        {0xF28, 0x54FFFF81},  // b.ne loop
        {0xF2C, 0xAA1403E0},  // mov x0, x20
        {0xF30, 0xA94153F3},  // ldp x19, x20, [sp, #16]
        {0xF34, 0xA8C27BFD},  // ldp x29, x30, [sp], #32
        {0xF38, 0xD65F03C0},  // ret
        {0xF80, 0xF100141F},  // flags_across_br: cmp x0, #5
        {0xF84, 0x10000061},  // adr x1, 0xF90 (inside the FDE: no function)
        {0xF88, 0xD61F0020},  // br x1
        {0xF8C, 0xD4200000},  // brk #0
        {0xF90, 0x9A9F17E0},  // cset x0, eq: the interpreter reads the flags CMP set
        {0xF94, 0xD65F03C0},  // ret
    };
    lift::Module module;
    module.image.resize(kProgramSize);
    module.text = {0, 0x1000};
    module.rodata = {0x1000, 0x2000};
    module.data = {0x2000, 0x3000};
    for (const auto& [at, word] : code) {
        std::memcpy(&module.image[at], &word, 4);
    }
    const std::uint8_t entries[] = {0, 2, 4, 6};
    std::memcpy(&module.image[kTableBytes], entries, sizeof entries);
    for (const auto& [slot, target] :
         {std::pair{kResolvedSlot, kSquare}, {kUnresolvedSlot, kTail}, {kMisboundSlot, kTail}}) {
        const std::uint64_t address = kProgramBase + target;  // as rtld would have written it
        std::memcpy(&module.image[slot], &address, 8);
    }
    module.fdes = {{kMain, 0x2C, 0},          {kSquare, 8, 0},         {kTable, 0x4C, 0},
                   {kJumper, 0x18, 0},        {kTaken, 8, 0},          {kHooked, 0xC, 0},
                   {kFpcr, 0x20, 0},          {kTail, 8, 0},           {kOutOfRange, 8, 0},
                   {kAfter, 0xC, 0},          {kTailTaken, 8, 0},      {kCallsImports, 0x18, 0},
                   {kCallsIndirect, 0x14, 0}, {kBreaks, 8, 0},         {kUndefined, 8, 0},
                   {kAddsThree, 0x14, 0},     {kMaskedTable, 0x3C, 0}, {kSumOfSquares, 0x3C, 0},
                   {kFlagsAcrossBr, 0x18, 0}};
    return module;
}

std::vector<lift::Entry> ProgramSeeds() {
    std::vector<lift::Entry> seeds;
    const lift::Module module = Program();
    seeds.reserve(module.fdes.size());
    for (std::size_t i = 0; i < module.fdes.size(); ++i) {
        seeds.push_back({module.fdes[i].begin, lift::EntrySource::kFde, i});
    }
    // Where a run started the interpreter: the code it branches to comes before it.
    seeds.push_back({kFromCoverage, lift::EntrySource::kCoverage, 0});
    return seeds;
}

lift::EmitOptions ProgramOptions(bool fast, bool strict_state) {
    lift::EmitOptions options;
    options.base = kProgramBase;
    options.fast_fp = fast;
    options.strict_state = strict_state;
    options.prefix = std::string(strict_state ? "" : "locals_") + (fast ? "fast_f_" : "strict_f_");
    options.table = std::string(strict_state ? "" : "locals_") + (fast ? "fast_functions" : "strict_functions");
    options.takeovers = {{kProgramBase + kTaken, "test_takeover"}};
    options.hooks = {{kProgramBase + kHook, "test_hook"}};
    // The third slot holds kTail at run time: the guard must notice.
    options.imports = {{kProgramBase + kResolvedSlot, kProgramBase + kSquare},
                       {kProgramBase + kMisboundSlot, kProgramBase + kSquare}};
    return options;
}

}  // namespace biwa::test
