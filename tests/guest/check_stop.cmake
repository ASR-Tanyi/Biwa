# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# Runs a game that must stop (a case of biwa_guest_game ... STOPS): it must end with exit code 3 and
# a report on the standard error that matches the patterns <game>_expect.cmake gives for every case
# (stop_common), for those on the main thread (stop_deep, unless the case is "thread") and for this
# one (stop_<case>).
#   cmake -DGAME=<executable> -DWORK=<the case's work> -DCASE=<case> -DEXPECT=<patterns file>
#         [-DINTERP=--interp] [-DEMULATOR=<wine>] -P check_stop.cmake
include(${EXPECT})
execute_process(COMMAND ${EMULATOR} ${GAME} ${INTERP} ${WORK}
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE report)
message("${output}${report}")
if(NOT result STREQUAL "3")
    message(FATAL_ERROR "the game ended with '${result}', not 3 (stopped)")
endif()
if(CASE STREQUAL "thread")
    set(stop_deep "")
endif()
foreach(pattern IN LISTS stop_common stop_deep stop_${CASE})
    if(NOT report MATCHES "${pattern}")
        message(FATAL_ERROR "the report does not match: ${pattern}")
    endif()
endforeach()
