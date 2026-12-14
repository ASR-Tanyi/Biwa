# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# biwa_tidy (the lint preset, where BIWA_CLANG_TIDY is set): clang-tidy on every Biwa source in the
# compile database, src/ and tests/, with .clang-tidy's checks and warnings as errors. LLVM's
# run-clang-tidy runs it in parallel, from the commands configure wrote: nothing is built, and the
# headers Biwa generates are written at configure time. SDL copies its public headers at build time
# (sdl_headers_copy), so that step runs first.
# biwa_tidy_full: the same with the top .clang-tidy alone, without what directories below relax
# (the a64 tests' mains in bugprone-exception-escape): some minutes more, for a change that
# touches what they leave out. Not part of the lint preset.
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
set(biwa_tidy_command ${BIWA_RUN_CLANG_TIDY} -p ${CMAKE_BINARY_DIR} -quiet -clang-tidy-binary ${BIWA_CLANG_TIDY_PATH})
add_custom_target(biwa_tidy
    COMMAND ${biwa_tidy_command} "^${biwa_source_regex}/(src|tests)/"
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    COMMENT "clang-tidy on Biwa's sources"
    VERBATIM)
add_custom_target(biwa_tidy_full
    COMMAND ${biwa_tidy_command} -config-file ${PROJECT_SOURCE_DIR}/.clang-tidy "^${biwa_source_regex}/(src|tests)/"
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    COMMENT "clang-tidy on Biwa's sources, with the top .clang-tidy alone"
    VERBATIM)
# The sources that include SDL's headers need them copied first (a copy, nothing compiled; the
# target comes with SDL in Dependencies.cmake, after this file).
add_dependencies(biwa_tidy sdl_headers_copy)
add_dependencies(biwa_tidy_full sdl_headers_copy)
