# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The command line lives in a library so tests can run it without starting a process.
biwa_add_module(cli LAYER 5
    SOURCES src/build.cpp src/extract.cpp src/icon.cpp src/info.cpp src/input.cpp src/lift.cpp src/port.cpp src/romfs.cpp src/run.cpp
    DEPS core nx platform lift window rt)
target_link_libraries(biwa_cli PRIVATE capstone_static)  # disassembly in `biwa lift --explain`
target_link_libraries(biwa_cli PRIVATE biwa_stb)         # a game's icon, a JPEG, in `biwa build`
# The C headers lifted code and ports' hooks include, where `biwa build` looks for them: in include/
# beside the folder biwa is in, as the runtime is in lib/ (src/rt/CMakeLists.txt).
set(biwa_lifted_headers "")
foreach(header a64_fast.h a64_sem.h cpu.h lifted.h)
    set(copy ${CMAKE_BINARY_DIR}/include/biwa/a64/${header})
    add_custom_command(OUTPUT ${copy}
        COMMAND ${CMAKE_COMMAND} -E copy ${PROJECT_SOURCE_DIR}/src/a64/include/biwa/a64/${header} ${copy}
        DEPENDS ${PROJECT_SOURCE_DIR}/src/a64/include/biwa/a64/${header}
        VERBATIM)
    list(APPEND biwa_lifted_headers ${copy})
endforeach()
add_custom_target(biwa_lifted_headers ALL DEPENDS ${biwa_lifted_headers})
add_dependencies(biwa_cli biwa_lifted_headers)

add_executable(biwa src/main.cpp)
target_link_libraries(biwa PRIVATE biwa::cli)
biwa_warnings(biwa)
