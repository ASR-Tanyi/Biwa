# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# cmake -DLOG=<file> -P logged.cmake -- <command> [<argument>...]: runs the command with its output
# added to <file>, and prints that output only where the command fails.

set(command "")
set(given FALSE)
math(EXPR last "${CMAKE_ARGC} - 1")
foreach(i RANGE ${last})
    if(given)
        string(APPEND command " [==[${CMAKE_ARGV${i}}]==]")  # empty arguments too
    elseif(CMAKE_ARGV${i} STREQUAL "--")
        set(given TRUE)
    endif()
endforeach()
cmake_language(EVAL CODE "execute_process(COMMAND ${command} RESULT_VARIABLE result OUTPUT_VARIABLE output)")
file(APPEND ${LOG} "${output}")
if(NOT result EQUAL 0)
    message("${output}")
    message(FATAL_ERROR "failed: ${result}")
endif()
