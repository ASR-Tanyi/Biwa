// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// lift_emit_gen <directory>: writes the test program's functions (emit_program.h) as C, strict
// (emitted_strict.c) and with the FP fast path (emitted_fast.c), for the end-to-end test.

#include <cstdio>
#include <exception>
#include <fstream>
#include <string>

#include "biwa/lift/emit.h"
#include "biwa/lift/functions.h"
#include "lift/emit_program.h"

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fputs("usage: lift_emit_gen <output directory>\n", stderr);
        return 1;
    }
    try {
        const biwa::lift::Module module = biwa::test::Program();
        const biwa::lift::Analysis analysis = biwa::lift::Analyze(module, biwa::test::ProgramSeeds());
        for (const bool fast : {false, true}) {
            std::ofstream out(std::string(argv[1]) + (fast ? "/emitted_fast.c" : "/emitted_strict.c"),
                              std::ios::binary);
            out << biwa::lift::Emit(module, analysis, biwa::test::ProgramOptions(fast)).code;
            if (!out) {
                return 1;
            }
        }
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "lift_emit_gen: %s\n", e.what());
        return 1;
    }
}
