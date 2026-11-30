# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The command line lives in a library so tests can run it without starting a process.
biwa_add_module(cli LAYER 5
    SOURCES src/extract.cpp src/info.cpp src/lift.cpp src/romfs.cpp src/run.cpp
    DEPS core nx lift)
target_link_libraries(biwa_cli PRIVATE capstone_static)  # disassembly in `biwa lift --explain`

add_executable(biwa src/main.cpp)
target_link_libraries(biwa PRIVATE biwa::cli)
biwa_warnings(biwa)
