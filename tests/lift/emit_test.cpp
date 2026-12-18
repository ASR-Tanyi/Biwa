// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/emit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "biwa/lift/link.h"
#include "biwa/lift/port.h"
#include "lift/emit_program.h"

namespace {

using biwa::test::kProgramBase;

// The C of the test program, and of one of its functions alone.
std::string Code(bool fast = false) {
    const biwa::lift::Module module = biwa::test::Program();
    return biwa::lift::Emit(module, biwa::lift::Analyze(module, biwa::test::ProgramSeeds()),
                            biwa::test::ProgramOptions(fast));
}
std::string Function(const std::string& code, std::uint64_t entry) {
    const std::string name = biwa::lift::FunctionName(kProgramBase + entry, biwa::test::ProgramOptions(false));
    const std::size_t begin = code.find("void " + name + "(BiwaCpu* restrict c, uint64_t ret) {");
    if (begin == std::string::npos) {
        return "";
    }
    return code.substr(begin, code.find("\n}\n\n", begin) + 3 - begin);  // functions end with a blank line
}

TEST(EmitTest, WritesGuestAddresses) {
    const std::string main = Function(Code(), biwa::test::kMain);
    // BL: X30 and `ret` are the guest address after it; a function's name is its guest address.
    EXPECT_NE(main.find("c->x[30] = 0x70000008ull;\nstrict_f_0000000070000100(c, 0x70000008ull);"), std::string::npos);
    EXPECT_NE(main.find("/* 0x70000004: 9400003f */"), std::string::npos);
    // B to another function: a musttail call that passes `ret` on.
    EXPECT_NE(main.find("__attribute__((musttail)) return strict_f_0000000070000700(c, ret);"), std::string::npos);
    EXPECT_NE(main.find("c->pc = 0x70000020ull; rt_svc(c, 5);"), std::string::npos);
    // ADR: the guest address.
    EXPECT_NE(Function(Code(), biwa::test::kTable).find("c->x[9] = 0x70001000ull;"), std::string::npos);
}

TEST(EmitTest, WritesLabelsOnlyWhereSomethingBranches) {
    const std::string table = Function(Code(), biwa::test::kTable);
    EXPECT_EQ(table.find("L_0000000070000200:"), std::string::npos);  // the entry
    EXPECT_NE(table.find("if (sem_condition_holds(c->nzcv, 8)) goto L_0000000070000244;"), std::string::npos);
    EXPECT_NE(table.find("L_0000000070000244:;"), std::string::npos);
    // BR through the table: a switch over its targets, dispatch for anything else.
    EXPECT_NE(table.find("{ const uint64_t target = c->x[10]; switch (target) { case 0x70000224ull: goto "
                         "L_0000000070000224; case 0x7000022cull: goto L_000000007000022c; case 0x70000234ull: goto "
                         "L_0000000070000234; case 0x7000023cull: goto L_000000007000023c; default: c->pc = target; "
                         "__attribute__((musttail)) return rt_jump(c, ret); } }"),
              std::string::npos);
}

TEST(EmitTest, ReturnsOnlyToTheCaller) {
    EXPECT_NE(Function(Code(), biwa::test::kSquare)
                  .find("{ const uint64_t r = c->x[30]; if (r == ret) return; c->pc = r; __attribute__((musttail)) "
                        "return rt_jump(c, ret); }"),
              std::string::npos);
    EXPECT_NE(Function(Code(), biwa::test::kJumper).find("{ const uint64_t r = c->x[1]; if (r == ret) return;"),
              std::string::npos);
}

// Past a BL at the end of its FDE, on through dispatch, never into the next label; a trap returns.
TEST(EmitTest, NeverRunsOnIntoTheNextLabel) {
    const std::string out_of_range = Function(Code(), biwa::test::kOutOfRange);
    EXPECT_TRUE(out_of_range.ends_with("c->pc = 0x70000808ull; __attribute__((musttail)) return rt_jump(c, ret);\n}\n"))
        << out_of_range;
    EXPECT_NE(Function(Code(), biwa::test::kBreaks)
                  .find("{ c->pc = 0x70000d04ull; rt_trap(c, BIWA_TRAP_BREAKPOINT); return; }"),
              std::string::npos);
    EXPECT_TRUE(Function(Code(), biwa::test::kUndefined)
                    .ends_with("{ c->pc = 0x70000d44ull; rt_trap(c, BIWA_TRAP_UNDEFINED); return; }\n}\n"));
}

// An entry inside other code (from coverage) that branches back to code before it: its blocks
// still go in address order, so the function starts by going to the entry.
TEST(EmitTest, StartsAtTheEntryBeforeCodeItBranchesBackTo) {
    const std::string from = Function(Code(), biwa::test::kFromCoverage);
    EXPECT_TRUE(
        from.starts_with("void strict_f_0000000070000e0c(BiwaCpu* restrict c, uint64_t ret) {\n"
                         "goto L_0000000070000e0c;\nL_0000000070000e04:;\n"))
        << from;
    EXPECT_NE(from.find("L_0000000070000e0c:;\n"), std::string::npos) << from;
    EXPECT_EQ(Function(Code(), biwa::test::kAddsThree).find("goto"), std::string::npos);
}

TEST(EmitTest, WritesPortHooksTakeoversAndImports) {
    const std::string code = Code();
    // The takeover replaces the lifted function, in calls, tail calls and the table, through its
    // entry, which runs it in the host's FP environment; so does the hook's call.
    EXPECT_EQ(Function(code, biwa::test::kTaken), "");
    EXPECT_NE(code.find("strict_f_takeover_test_takeover(c, 0x70000014ull);"), std::string::npos);
    EXPECT_NE(Function(code, biwa::test::kTailTaken)
                  .find("__attribute__((musttail)) return strict_f_takeover_test_takeover(c, ret);"),
              std::string::npos);
    EXPECT_NE(code.find("    {0x70000400ull, strict_f_takeover_test_takeover},\n"), std::string::npos);
    EXPECT_NE(code.find("void test_takeover(BiwaCpu* restrict c, uint64_t ret);\n"
                        "void strict_f_takeover_test_takeover(BiwaCpu* restrict c, uint64_t ret) {\n"
                        "    BIWA_HOST_FP_SCOPE(c);\n"
                        "    test_takeover(c, ret);\n"
                        "}\n"),
              std::string::npos);
    EXPECT_NE(Function(code, biwa::test::kHooked)
                  .find("c->pc = 0x70000504ull; { BIWA_HOST_FP_SCOPE(c); test_hook(c); }\n{\nc->x[0] ="),
              std::string::npos);
    // A PLT stub the build resolved tail-calls the function when the slot holds it, and goes
    // through dispatch otherwise; one it did not resolve always goes through its GOT slot.
    EXPECT_NE(Function(code, 0xA00)
                  .find("{ const uint64_t target = c->x[17]; if (target == 0x70000100ull) __attribute__((musttail)) "
                        "return strict_f_0000000070000100(c, ret); c->pc = target; __attribute__((musttail)) return "
                        "rt_jump(c, ret); }"),
              std::string::npos);
    EXPECT_NE(Function(code, 0xA40).find("c->pc = c->x[17]; __attribute__((musttail)) return rt_jump(c, ret);"),
              std::string::npos);
    EXPECT_NE(Function(code, biwa::test::kCallsIndirect).find("rt_call(c, c->x[5], 0x70000c0cull);"),
              std::string::npos);
}

// MSR FPCR is an out-of-line call (a barrier for FP code), in the model the file is built for.
TEST(EmitTest, WritesFpcrOutOfLine) {
    EXPECT_NE(Code(false).find("#define BIWA_WRITE_FPCR(v) biwa_write_fpcr(c, (v))\n"), std::string::npos);
    EXPECT_NE(Code(false).find("#include \"biwa/a64/a64_sem.h\"\n"), std::string::npos);
    const std::string fast = Code(true);
    EXPECT_NE(fast.find("#define BIWA_WRITE_FPCR(v) biwa_write_fpcr_fast(c, (v))\n"), std::string::npos);
    EXPECT_NE(fast.find("sem_fast_fp_binary(c, true, 3,"), std::string::npos);  // the FDIV
}

// Each function names what it calls, so a file declares only that.
TEST(EmitTest, DeclaresOnlyWhatAFileCalls) {
    const biwa::lift::Module module = biwa::test::Program();
    biwa::lift::EmitOptions options = biwa::test::ProgramOptions(false);
    options.functions = {0x123400};  // a function of another module
    const std::vector<biwa::lift::EmittedFunction> functions =
        biwa::lift::EmitFunctions(module, biwa::lift::Analyze(module, biwa::test::ProgramSeeds()), options);
    const auto find = [&](std::uint64_t entry) -> const biwa::lift::EmittedFunction& {
        const auto found = std::ranges::find(functions, kProgramBase + entry, &biwa::lift::EmittedFunction::address);
        EXPECT_NE(found, functions.end());
        return *found;
    };
    EXPECT_TRUE(std::ranges::is_sorted(functions, {}, &biwa::lift::EmittedFunction::address));
    EXPECT_EQ(std::ranges::count(functions, kProgramBase + biwa::test::kTaken, &biwa::lift::EmittedFunction::address),
              0);
    const biwa::lift::EmittedFunction& tail_taken = find(biwa::test::kTailTaken);
    EXPECT_EQ(tail_taken.calls,
              (std::set<std::string>{"strict_f_0000000070000900", "strict_f_takeover_test_takeover"}));
    EXPECT_TRUE(tail_taken.hooks.empty());
    const biwa::lift::EmittedFunction& hooked = find(biwa::test::kHooked);
    EXPECT_EQ(hooked.hooks, (std::set<std::string>{"test_hook"}));

    const std::string file = biwa::lift::EmitFile({&tail_taken}, options);
    EXPECT_NE(file.find("/* Generated by biwa: 1 functions, strict_fp. */"), std::string::npos);
    EXPECT_NE(file.find("void strict_f_0000000070000900(BiwaCpu* restrict c, uint64_t ret);\n"
                        "void strict_f_takeover_test_takeover(BiwaCpu* restrict c, uint64_t ret);\n\n"),
              std::string::npos);
    EXPECT_EQ(file.find("test_hook"), std::string::npos);
    EXPECT_EQ(file.find("strict_f_0000000070000100"), std::string::npos);
    EXPECT_EQ(file.find("strict_functions"), std::string::npos);  // no table
}

// A call to another module's function is a direct call, when it was lifted.
TEST(EmitTest, CallsFunctionsOfOtherModules) {
    biwa::lift::Module module = biwa::test::Program();
    biwa::lift::EmitOptions options = biwa::test::ProgramOptions(false);
    // main's BL square, made a BL past the module's end.
    const auto bl_from_main = [&](std::uint64_t target) {
        const std::uint64_t at = biwa::test::kMain + 4;
        const auto word = static_cast<std::uint32_t>(0x94000000 | (((target - at) / 4) & 0x3FFFFFF));
        std::memcpy(&module.image[at], &word, 4);
    };
    bl_from_main(0x10000);
    const auto main = [&] {
        const std::vector<biwa::lift::EmittedFunction> functions =
            biwa::lift::EmitFunctions(module, biwa::lift::Analyze(module, biwa::test::ProgramSeeds()), options);
        return functions.front();
    };
    EXPECT_NE(main().code.find("rt_call(c, 0x70010000ull, 0x70000008ull);"), std::string::npos);
    options.functions = {kProgramBase + 0x10000};
    const biwa::lift::EmittedFunction known = main();
    EXPECT_NE(known.code.find("strict_f_0000000070010000(c, 0x70000008ull);"), std::string::npos);
    EXPECT_TRUE(known.calls.contains("strict_f_0000000070010000"));
}

TEST(EmitTest, WritesTheExecutablesTables) {
    biwa::lift::ExecutableTables tables;
    tables.modules = {{.name = "main", .base = 0x1000000000, .size = 0x3000, .build_id = {0xAB, 0x01}}};
    tables.functions = {{0x2000, "f_b"}, {0x1000, "f_a"}, {0x3000, "f_a"}};
    tables.hooks = {{0x1004, "port_hook"}};
    tables.resume_sites = {{0x1010, 0x1000}};
    tables.patches = {{0x1020, {0xD503201F, 0xD65F03C0}}, {0x1008, {0x52800020}}};
    tables.strict_fp = true;
    tables.symbols = {{0x1000, {.size = 0x40, .name = "_ZN2nn2os4WaitEv"}},
                      {0x1080, {.size = 0, .name = "odd\"\\?\x01"}}};
    const std::string zeros = [] {
        std::string text;
        for (int i = 0; i < 30; ++i) {
            text += ", 0x00";
        }
        return text;
    }();
    EXPECT_EQ(biwa::lift::EmitTables(tables),
              "/* Generated by biwa: the executable's tables, 1 modules, 3 functions, 1 hooks. */\n\n"
              "#include \"biwa/a64/lifted.h\"\n\n"
              "void f_a(BiwaCpu* restrict c, uint64_t ret);\n"
              "void f_b(BiwaCpu* restrict c, uint64_t ret);\n"
              "void port_hook(BiwaCpu* restrict c);\n\n"
              "const BiwaModule biwa_modules[] = {\n"
              "    {\"main\", 0x1000000000ull, 0x3000ull, {0xab, 0x01" +
                  zeros +
                  "}},\n"
                  "};\n"
                  "const unsigned biwa_modules_count = 1;\n\n"
                  "const BiwaLiftedFunction biwa_functions[] = {\n"
                  "    {0x1000ull, f_a},\n"
                  "    {0x2000ull, f_b},\n"
                  "    {0x3000ull, f_a},\n"
                  "};\n"
                  "const unsigned biwa_functions_count = 3;\n\n"
                  "const BiwaLiftedFunction biwa_takeovers[] = {\n"
                  "    {0, 0},\n"
                  "};\n"
                  "const unsigned biwa_takeovers_count = 0;\n\n"
                  "const BiwaHookEntry biwa_hooks[] = {\n"
                  "    {0x1004ull, port_hook},\n"
                  "};\n"
                  "const unsigned biwa_hooks_count = 1;\n\n"
                  "const BiwaResumeSite biwa_resume_sites[] = {\n"
                  "    {0x1010ull, 0x1000ull},\n"
                  "};\n"
                  "const unsigned biwa_resume_sites_count = 1;\n\n"
                  "static const uint32_t biwa_patch_words[] = {0x52800020, 0xd503201f, 0xd65f03c0};\n"
                  "const BiwaPatch biwa_patches[] = {\n"
                  "    {0x1008ull, 1, biwa_patch_words + 0},\n"
                  "    {0x1020ull, 2, biwa_patch_words + 1},\n"
                  "};\n"
                  "const unsigned biwa_patches_count = 2;\n\n"
                  "const int biwa_strict_fp = 1;\n\n"
                  "const BiwaSymbol biwa_symbols[] = {\n"
                  "    {0x1000ull, 0x40ull, \"_ZN2nn2os4WaitEv\"},\n"
                  "    {0x1080ull, 0x0ull, \"odd\\\"\\\\\\077\\001\"},\n"
                  "};\n"
                  "const unsigned biwa_symbols_count = 2;\n");
    EXPECT_TRUE(biwa::lift::EmitTables({}).contains("const BiwaHookEntry biwa_hooks[] = {\n    {0, 0},\n};\n"));
    // Takeovers are among the functions, and in a table of their own, which runs under --interp.
    tables.functions.emplace(0x4000, "biwa_takeover_port_open");
    tables.takeovers = {"port_open"};
    tables.prefix = "biwa_";
    const std::string with_takeover = biwa::lift::EmitTables(tables);
    EXPECT_TRUE(
        with_takeover.contains("const BiwaLiftedFunction biwa_takeovers[] = {\n"
                               "    {0x4000ull, biwa_takeover_port_open},\n"
                               "};\n"
                               "const unsigned biwa_takeovers_count = 1;\n"));
    EXPECT_TRUE(biwa::lift::EmitTables({}).contains("const BiwaPatch biwa_patches[] = {\n    {0, 0, 0},\n};\n"));
    EXPECT_TRUE(biwa::lift::EmitTables({}).contains("const BiwaSymbol biwa_symbols[] = {\n    {0, 0, 0},\n};\n"));
}

// A symbol taken over by name, through Link: in the importing module the PLT stub's guard compares
// the slot with the export rtld will write there and calls the takeover; in the exporting module
// the body is gone, and BLs and the table reach the takeover.
TEST(EmitTest, TakesOverASymbolForImportsCallsAndDispatch) {
    using biwa::lift::Symbol;
    biwa::lift::Module main = biwa::test::Program();  // its first PLT stub's slot imports `square`
    main.symbols = {Symbol{}, Symbol{.name = "square",
                                     .value = 0,
                                     .size = 0,
                                     .type = biwa::lift::kSymbolFunction,
                                     .binding = biwa::lift::kBindingGlobal,
                                     .defined = false}};
    main.relocations = {
        {.offset = biwa::test::kResolvedSlot, .type = biwa::lift::kRelocJumpSlot, .symbol = 1, .addend = 0}};
    biwa::lift::Module sdk = biwa::test::Program();  // exports `square`
    sdk.symbols = {Symbol{}, Symbol{.name = "square",
                                    .value = biwa::test::kSquare,
                                    .size = 8,
                                    .type = biwa::lift::kSymbolFunction,
                                    .binding = biwa::lift::kBindingGlobal,
                                    .defined = true}};
    biwa::lift::Port port;
    port.takeovers = {{.symbol = "square", .at = std::nullopt, .with = "port_square"}};
    const biwa::Result<biwa::lift::Linked> linked = biwa::lift::Link({{"main", &main}, {"sdk", &sdk}}, port);
    ASSERT_TRUE(linked) << linked.error();
    const std::uint64_t main_base = linked->modules[0].base;
    const std::uint64_t sdk_base = linked->modules[1].base;
    const std::uint64_t square = sdk_base + biwa::test::kSquare;
    ASSERT_EQ(linked->slots.size(), 1U);
    EXPECT_EQ(linked->slots.at(main_base + biwa::test::kResolvedSlot), square);  // what rtld writes

    const auto emit = [&](const biwa::lift::Module& module, std::uint64_t base) {
        biwa::lift::EmitOptions options;
        options.base = base;
        options.fast_fp = false;
        options.strict_state = true;  // phase 1's C, which the strings below are
        options.takeovers = linked->takeovers;
        options.imports = linked->slots;
        const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, biwa::test::ProgramSeeds());
        return std::pair{biwa::lift::EmitFunctions(module, analysis, options),
                         biwa::lift::TableEntries(analysis, options)};
    };
    const auto find = [](const std::vector<biwa::lift::EmittedFunction>& functions, std::uint64_t address) {
        const auto found = std::ranges::find(functions, address, &biwa::lift::EmittedFunction::address);
        return found == functions.end() ? std::string() : found->code;
    };

    const auto [main_functions, main_table] = emit(main, main_base);
    EXPECT_NE(
        find(main_functions, main_base + 0xA00)
            .find(std::format(
                "if (target == {:#x}ull) __attribute__((musttail)) return f_takeover_port_square(c, ret);", square)),
        std::string::npos);
    // main's own square is no export: still lifted, still called.
    EXPECT_NE(find(main_functions, main_base + biwa::test::kSquare), "");
    EXPECT_NE(find(main_functions, main_base)
                  .find(std::format("f_{:016x}(c, {:#x}ull);", main_base + biwa::test::kSquare, main_base + 8)),
              std::string::npos);

    const auto [sdk_functions, sdk_table] = emit(sdk, sdk_base);
    EXPECT_EQ(find(sdk_functions, square), "");
    EXPECT_NE(find(sdk_functions, sdk_base).find(std::format("f_takeover_port_square(c, {:#x}ull);", sdk_base + 8)),
              std::string::npos);
    EXPECT_EQ(sdk_table.at(square), "f_takeover_port_square");
}

// In a function with resume sites, calls are guarded and go on to the resume site they return.
TEST(EmitTest, GuardsTheCallsOfFunctionsWithResumeSites) {
    biwa::lift::Module module;
    module.image.resize(0x100);
    module.text = {0, 0x100};
    const std::vector<std::pair<std::uint64_t, std::uint32_t>> code = {
        {0x00, 0x94000010},  // bl 0x40
        {0x04, 0xD63F00A0},  // blr x5
        {0x08, 0xD65F03C0},  // ret
        {0x0C, 0xD2800020},  // landing pad: mov x0, #1
        {0x10, 0xD65F03C0},  // ret
        {0x40, 0xD65F03C0},  // ret
    };
    for (const auto& [at, word] : code) {
        std::memcpy(&module.image[at], &word, 4);
    }
    module.fdes = {{.begin = 0x00, .size = 0x14, .lsda = 0x80, .landing_pads = {0x0C}}, {0x40, 4, 0}};
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(
        module, {{0x00, biwa::lift::EntrySource::kFde, 0}, {0x40, biwa::lift::EntrySource::kFde, 1}});
    biwa::lift::EmitOptions options;
    options.base = 0x1000;
    options.strict_state = true;  // phase 1's C; phase 2's below
    const std::vector<biwa::lift::EmittedFunction> functions = biwa::lift::EmitFunctions(module, analysis, options);
    ASSERT_EQ(functions.size(), 2U);
    const std::string resume =
        "if (resume != 0) { switch (resume) { case 0x100cull: goto L_000000000000100c; default: c->pc = resume; "
        "__attribute__((musttail)) return rt_jump(c, ret); } } }";
    const std::string& guarded = functions[0].code;
    EXPECT_TRUE(
        guarded.contains("{ const uint64_t resume = rt_guarded_call(c, f_0000000000001040, 0x1040ull, "
                         "0x1004ull, 0x1000ull); " +
                         resume))
        << guarded;
    EXPECT_TRUE(
        guarded.contains("{ const uint64_t resume = rt_guarded_call(c, 0, c->x[5], 0x1008ull, 0x1000ull); " + resume))
        << guarded;
    EXPECT_TRUE(guarded.contains("L_000000000000100c:;\n")) << guarded;
    EXPECT_FALSE(functions[1].code.contains("rt_guarded_call"));
    // Phase 2: the registers written back before the guarded call and read again after it, before
    // it goes on to a resume site, whose code then sees what the guest's unwinder restored.
    options.strict_state = false;
    const std::string locals = biwa::lift::EmitFunctions(module, analysis, options)[0].code;
    EXPECT_TRUE(
        locals.contains("x30 = 4100;\n{ c->x[30] = x30; const uint64_t resume = rt_guarded_call(c, "
                        "f_0000000000001040, 0x1040ull, 0x1004ull, 0x1000ull); x5 = c->x[5]; x30 = c->x[30]; "
                        "if (resume != 0)"))
        << locals;
    EXPECT_TRUE(locals.contains("L_000000000000100c:;\n"));
    options.strict_state = true;
    EXPECT_EQ(biwa::lift::ResumeSites(analysis, options), (std::map<std::uint64_t, std::uint64_t>{{0x100C, 0x1000}}));
    options.takeovers = {{0x1000, "port_f"}};
    EXPECT_TRUE(biwa::lift::ResumeSites(analysis, options).empty());
}

// The tables file defines the takeovers' entries: the port's function in a host FP scope.
TEST(EmitTest, WrapsTakeoversInTheTables) {
    biwa::lift::ExecutableTables tables;
    tables.functions = {{0x1000, "f_takeover_port_copy"}, {0x2000, "f_0000000000002000"}};
    tables.takeovers = {"port_copy"};
    const std::string code = biwa::lift::EmitTables(tables);
    EXPECT_TRUE(
        code.contains("void f_0000000000002000(BiwaCpu* restrict c, uint64_t ret);\n\n"
                      "void port_copy(BiwaCpu* restrict c, uint64_t ret);\n"
                      "void f_takeover_port_copy(BiwaCpu* restrict c, uint64_t ret) {\n"
                      "    BIWA_HOST_FP_SCOPE(c);\n"
                      "    port_copy(c, ret);\n"
                      "}\n"))
        << code;
    EXPECT_FALSE(code.contains("void f_takeover_port_copy(BiwaCpu* restrict c, uint64_t ret);")) << code;
    EXPECT_TRUE(code.contains("    {0x1000ull, f_takeover_port_copy},\n")) << code;
}

// Phase 2 (registers in locals): what each kind of sync writes back and reads again. A call writes
// back what may have changed but the flags, and reads again what is read after it; SVCs and hooks
// write back and read the flags too; RET to the caller leaves them out, dispatch writes them back;
// MSR FPCR is a barrier for the registers.
TEST(EmitTest, KeepsRegistersInLocalsBetweenSyncs) {
    const biwa::lift::Module module = biwa::test::Program();
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, biwa::test::ProgramSeeds());
    const std::string code = biwa::lift::Emit(module, analysis, biwa::test::ProgramOptions(false, false));
    const auto function = [&](std::uint64_t entry) {
        const std::string name =
            biwa::lift::FunctionName(kProgramBase + entry, biwa::test::ProgramOptions(false, false));
        const std::size_t begin = code.find("void " + name + "(BiwaCpu* restrict c, uint64_t ret) {");
        return begin == std::string::npos ? std::string() : code.substr(begin, code.find("\n}\n\n", begin) + 3 - begin);
    };
    const std::string sum = function(biwa::test::kSumOfSquares);
    EXPECT_TRUE(sum.contains("uint64_t x19 = c->x[19];\n")) << sum;
    EXPECT_TRUE(sum.contains("sem_store(sem_address(sp, 16), 3, x19);"));
    // BL square: no flags written back; x30 not read again (written before it is read).
    EXPECT_TRUE(
        sum.contains("c->x[0] = x0; c->x[19] = x19; c->x[20] = x20; c->x[29] = x29; c->x[30] = x30; c->sp = "
                     "sp; locals_strict_f_0000000070000100(c, 0x70000f20ull);x0 = c->x[0]; x19 = c->x[19]; x20 "
                     "= c->x[20]; x29 = c->x[29]; sp = c->sp; \n"))
        << sum;
    EXPECT_TRUE(sum.contains("if (sem_condition_holds(nzcv, 1)) goto L_0000000070000f18;"));
    // RET: the flags only when it dispatches.
    EXPECT_TRUE(
        sum.contains("if (r == ret) { c->x[0] = x0; c->x[19] = x19; c->x[20] = x20; c->x[29] = x29; c->x[30] = "
                     "x30; c->sp = sp; return; } c->pc = r; c->x[0] = x0; c->x[19] = x19; c->x[20] = x20; "
                     "c->x[29] = x29; c->x[30] = x30; c->sp = sp; c->nzcv = nzcv; __attribute__((musttail)) "
                     "return rt_jump(c, ret);"))
        << sum;
    // BR to dispatch: the flags CMP set, for the code there.
    EXPECT_TRUE(
        function(biwa::test::kFlagsAcrossBr)
            .contains("c->pc = x1; c->x[1] = x1; c->nzcv = nzcv; __attribute__((musttail)) return rt_jump(c, ret);"))
        << function(biwa::test::kFlagsAcrossBr);
    // The hook: x0 written back and read again around it.
    EXPECT_TRUE(
        function(biwa::test::kHooked)
            .contains("c->pc = 0x70000504ull; c->x[0] = x0; { BIWA_HOST_FP_SCOPE(c); test_hook(c); }x0 = c->x[0]; "))
        << function(biwa::test::kHooked);
    // MSR FPCR: what may have changed written back, and what is read after it read again, around
    // the out-of-line write.
    const std::string fpcr = function(biwa::test::kFpcr);
    EXPECT_TRUE(
        fpcr.contains("{ const uint64_t fpcr = x2; c->x[2] = x2; sem_set_v(c, 1, v1); sem_set_v(c, 3, v3); "
                      "BIWA_WRITE_FPCR(fpcr);v1 = sem_v(c, 1); v3 = sem_v(c, 3);  }"))
        << fpcr;
    // SVC in main: nothing changed since the call before it, nothing read after it but by the
    // next call, which reads c.
    EXPECT_TRUE(function(biwa::test::kMain).contains("c->pc = 0x70000020ull; rt_svc(c, 5);\n"))
        << function(biwa::test::kMain);
}

// The dispatch after a block that runs off its FDE is a sync of that block: written for the next
// function, it once took the place of a call there and lost what the prologue wrote (here SP).
TEST(EmitTest, KeepsEachSyncInItsOwnBlock) {
    biwa::lift::Module module;
    module.image.resize(0x100);
    module.text = {0, 0x100};
    const std::vector<std::pair<std::uint64_t, std::uint32_t>> code = {
        {0x00, 0x94000010},  // a: bl 0x40
        {0x04, 0x9400000F},  // bl 0x40, the end of its FDE: dispatch to 0x08 after it
        {0x10, 0xA9BF7BFD},  // b: stp x29, x30, [sp, #-16]!
        {0x14, 0x9400000B},  // bl 0x40
        {0x18, 0x9400000A},  // bl 0x40
        {0x1C, 0x94000009},  // bl 0x40
        {0x20, 0xA8C17BFD},  // ldp x29, x30, [sp], #16
        {0x24, 0xD65F03C0},  // ret
        {0x40, 0xD65F03C0},  // ret
    };
    for (const auto& [at, word] : code) {
        std::memcpy(&module.image[at], &word, 4);
    }
    module.fdes = {{0x00, 8, 0}, {0x10, 0x18, 0}, {0x40, 4, 0}};
    const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, {{0x00, biwa::lift::EntrySource::kFde, 0},
                                                                       {0x10, biwa::lift::EntrySource::kFde, 1},
                                                                       {0x40, biwa::lift::EntrySource::kFde, 2}});
    biwa::lift::EmitOptions options;
    options.base = 0x1000;
    const std::vector<biwa::lift::EmittedFunction> functions = biwa::lift::EmitFunctions(module, analysis, options);
    ASSERT_EQ(functions.size(), 3U);
    EXPECT_TRUE(
        functions[1].code.contains("x30 = 4120;\nc->x[30] = x30; c->sp = sp; f_0000000000001040(c, 0x1018ull);"))
        << functions[1].code;
}

}  // namespace
