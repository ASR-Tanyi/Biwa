# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# cmake -DFILE=<coverage/<module>.tsv> -DCOUNT=<n> -DLOG=<the run's output> -P check_coverage.cmake:
# the file a game's run wrote holds n offsets (lines like 0x1234), each once, and the run said each
# as it found it.
file(STRINGS ${FILE} lines REGEX "^0x[0-9a-f]+$")
list(LENGTH lines count)
list(REMOVE_DUPLICATES lines)
list(LENGTH lines unique)
if(NOT count EQUAL COUNT OR NOT unique EQUAL count)
    message(FATAL_ERROR "${FILE}: ${count} offsets (${unique} different), not ${COUNT}: ${lines}")
endif()
file(STRINGS ${LOG} said REGEX "^biwa: the interpreter started at main\\+0x[0-9a-f]+; coverage/main.tsv has it")
list(LENGTH said said_count)
if(NOT said_count EQUAL COUNT)
    message(FATAL_ERROR "${LOG}: the run said ${said_count} starts, not ${COUNT}")
endif()
file(READ ${LOG} log)
foreach(offset IN LISTS lines)
    string(FIND "${log}" "main+${offset}; coverage/main.tsv" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "${LOG}: the run did not say main+${offset}")
    endif()
endforeach()
