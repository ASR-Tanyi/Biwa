# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# biwa_tidy (the lint preset, where BIWA_CLANG_TIDY is set): clang-tidy on every Biwa source in the
# compile database, src/ and tests/, with .clang-tidy's checks and warnings as errors. LLVM's
# run-clang-tidy runs it in parallel, from the commands configure wrote: nothing is built, and the
# headers Biwa generates are written at configure time.
if(NOT BIWA_CLANG_TIDY)
    return()
endif()

find_program(BIWA_CLANG_TIDY_PATH NAMES ${BIWA_CLANG_TIDY} REQUIRED)
find_program(BIWA_RUN_CLANG_TIDY NAMES run-clang-tidy.py run-clang-tidy REQUIRED)
execute_process(COMMAND ${BIWA_CLANG_TIDY_PATH} --version
    OUTPUT_VARIABLE biwa_clang_tidy_version ERROR_QUIET RESULT_VARIABLE biwa_clang_tidy_result)
if(biwa_clang_tidy_result EQUAL 0 AND NOT biwa_clang_tidy_version MATCHES "version ${BIWA_LINT_LLVM_VERSION}")
    message(WARNING "biwa_tidy: expected clang-tidy ${BIWA_LINT_LLVM_VERSION}; other versions check differently.")
endif()

string(REGEX REPLACE "([][+.*()^$?|\\\\])" "\\\\\\1" biwa_source_regex "${PROJECT_SOURCE_DIR}")
add_custom_target(biwa_tidy
    COMMAND ${BIWA_RUN_CLANG_TIDY} -p ${CMAKE_BINARY_DIR} -quiet -clang-tidy-binary ${BIWA_CLANG_TIDY_PATH}
            "^${biwa_source_regex}/(src|tests)/"
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    COMMENT "clang-tidy on Biwa's sources"
    VERBATIM)
