# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The command line lives in a library so tests can run it without starting a process.
biwa_add_module(cli LAYER 5
    SOURCES src/build.cpp src/extract.cpp src/icon.cpp src/info.cpp src/input.cpp src/lift.cpp src/port.cpp src/romfs.cpp src/run.cpp
    DEPS core nx platform lift window rt)
target_link_libraries(biwa_cli PRIVATE capstone_static)  # disassembly in `biwa lift --explain`
target_link_libraries(biwa_cli PRIVATE biwa_stb)         # a game's icon, a JPEG, in `biwa build`
# Where `biwa build` points the compiler for the C headers lifted code includes (until the runtime
# and its headers ship beside the biwa command).
target_compile_definitions(biwa_cli PRIVATE BIWA_A64_INCLUDE_DIR="${PROJECT_SOURCE_DIR}/src/a64/include")
# The runtime a game executable links, from this build (src/rt/CMakeLists.txt).
target_compile_definitions(biwa_cli PRIVATE BIWA_RUNTIME_RSP="${BIWA_RUNTIME_RSP}")

add_executable(biwa src/main.cpp)
target_link_libraries(biwa PRIVATE biwa::cli)
biwa_warnings(biwa)
