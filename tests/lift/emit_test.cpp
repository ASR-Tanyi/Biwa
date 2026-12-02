// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/emit.h"

#include <gtest/gtest.h>

#include <string>

#include "lift/emit_program.h"

namespace {

using biwa::test::kProgramBase;

// The C of the test program, and of one of its functions alone.
std::string Code(bool fast = false) {
    const biwa::lift::Module module = biwa::test::Program();
    return biwa::lift::Emit(module, biwa::lift::Analyze(module, biwa::test::ProgramSeeds()),
                            biwa::test::ProgramOptions(fast))
        .code;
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

TEST(EmitTest, WritesPortHooksTakeoversAndImports) {
    const std::string code = Code();
    // The takeover replaces the lifted function, in calls, tail calls and the table.
    EXPECT_EQ(Function(code, biwa::test::kTaken), "");
    EXPECT_NE(code.find("test_takeover(c, 0x70000014ull);"), std::string::npos);
    EXPECT_NE(Function(code, biwa::test::kTailTaken).find("__attribute__((musttail)) return test_takeover(c, ret);"),
              std::string::npos);
    EXPECT_NE(code.find("    {0x70000400ull, test_takeover},\n"), std::string::npos);
    EXPECT_NE(code.find("void test_takeover(BiwaCpu* restrict c, uint64_t ret);\n"), std::string::npos);
    EXPECT_NE(Function(code, biwa::test::kHooked).find("c->pc = 0x70000504ull; test_hook(c);\n{\nc->x[0] ="),
              std::string::npos);
    // A PLT stub the build resolved tail-calls the function; one it did not goes through its GOT slot.
    EXPECT_NE(Function(code, 0xA00)
                  .find("{ (void)(c->x[17]); __attribute__((musttail)) return "
                        "strict_f_0000000070000100(c, ret); }"),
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

}  // namespace
