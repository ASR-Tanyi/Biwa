# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# Runs a game that must stop (a case of biwa_guest_game ... STOPS): it must end with exit code 3 and
# a report on the standard error that matches the patterns <game>_expect.cmake gives for every case
# (stop_common), for those on the main thread (stop_deep, unless the case is "thread") and for this
# one (stop_<case>). With EXIT_CODE (biwa_guest_game ... EXPECT), a game that must end with that
# code and print what stop_<case> gives.
#   cmake -DGAME=<executable> -DWORK=<the case's work> -DCASE=<case> -DEXPECT=<patterns file>
#         [-DEXIT_CODE=<code>] [-DINTERP=--interp] [-DEMULATOR=<wine>] -P check_stop.cmake
include(${EXPECT})
execute_process(COMMAND ${EMULATOR} ${GAME} ${INTERP} --headless ${WORK}
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE report)
message("${output}${report}")
if(NOT DEFINED EXIT_CODE)
    set(EXIT_CODE 3)
endif()
if(NOT result STREQUAL EXIT_CODE)
    message(FATAL_ERROR "the game ended with '${result}', not ${EXIT_CODE}")
endif()
if(CASE STREQUAL "thread" OR NOT EXIT_CODE STREQUAL "3")
    set(stop_deep "")
endif()
if(NOT EXIT_CODE STREQUAL "3")
    set(stop_common "")
endif()
foreach(pattern IN LISTS stop_common stop_deep stop_${CASE})
    if(NOT report MATCHES "${pattern}")
        message(FATAL_ERROR "the report does not match: ${pattern}")
    endif()
endforeach()
