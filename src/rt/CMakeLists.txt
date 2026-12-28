# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The runtime library the game executable links (docs/design/05-runtime-os.md). For now: dispatch
# between lifted code and the interpreter, coverage (docs/design/04-cpu-recompiler.md), the guest's
# address space, and the kernel's first SVCs.
biwa_add_module(rt LAYER 4
    SOURCES src/address_space.cpp src/audio.cpp src/before_exit.cpp src/coverage.cpp src/dispatch.cpp src/game.cpp src/handles.cpp
            src/hipc.cpp src/ipc.cpp
            src/kernel.cpp src/kernel_memory.cpp src/loader.cpp src/memory_map.cpp src/movie.cpp src/report.cpp src/settings.cpp
            src/video.cpp
            src/nvn/functions.cpp src/nvn/nvn.cpp src/nvn/submissions.cpp
            src/services/acc.cpp src/services/am.cpp src/services/aoc.cpp src/services/apm.cpp
            src/services/audio_dsp.cpp src/services/audout.cpp src/services/audren.cpp
            src/services/controller_applet.cpp src/services/ectx.cpp
            src/services/fonts.cpp src/services/fs.cpp src/services/hid.cpp src/services/hwopus.cpp src/services/lm.cpp src/services/pctl.cpp src/services/prepo.cpp
            src/services/pl.cpp
            src/services/registry.cpp src/services/save_folder.cpp src/services/set.cpp src/services/sm.cpp src/services/test.cpp
            src/services/time.cpp src/services/vi.cpp
    DEPS core a64 platform shader window gpu
    LIBS opus biwa_vpx)

# The data the runtime carries in itself (src/embedded.h): the shared fonts' stand-in.
set(biwa_standard_font_source ${CMAKE_CURRENT_BINARY_DIR}/embedded/standard_font.cpp)
add_custom_command(OUTPUT ${biwa_standard_font_source}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${BIWA_STANDARD_FONT} -DOUTPUT=${biwa_standard_font_source} -DNAME=kStandardFont
            -P ${PROJECT_SOURCE_DIR}/cmake/BiwaEmbed.cmake
    DEPENDS ${BIWA_STANDARD_FONT} ${PROJECT_SOURCE_DIR}/cmake/BiwaEmbed.cmake
    COMMENT "Embedding the standard shared font"
    VERBATIM)
target_sources(biwa_rt PRIVATE ${biwa_standard_font_source})

# On Windows an executable with the runtime does without high-entropy ASLR: its bottom-up
# randomization starts the process's first allocations (stack, heap) anywhere in its first TiB,
# sometimes inside the guest window, which then cannot be reserved. Ordinary ASLR stays.
if(WIN32)
    set(biwa_window_link_options -Wl,--disable-high-entropy-va)
    target_link_options(biwa_rt INTERFACE ${biwa_window_link_options})
endif()

# The runtime as a game executable links it (biwa build --runtime): this build's link flags and the
# runtime's libraries in link order, one per line; the libraries by name, in the file's own folder, so
# that the folder can be anywhere (biwa build writes the line for Clang's @file).
set(BIWA_RUNTIME_RSP ${CMAKE_BINARY_DIR}/lib/biwa-runtime.rsp CACHE INTERNAL "")
separate_arguments(biwa_runtime_flags NATIVE_COMMAND "${CMAKE_EXE_LINKER_FLAGS}")
list(APPEND biwa_runtime_flags ${biwa_window_link_options})
if(BIWA_SANITIZE)
    list(APPEND biwa_runtime_flags -fsanitize=${BIWA_SANITIZE})
endif()
set(biwa_runtime_lines "")
foreach(flag IN LISTS biwa_runtime_flags)
    string(APPEND biwa_runtime_lines "${flag}\n")
endforeach()
set(biwa_runtime_libraries "")
foreach(library biwa_rt opus biwa_vpx biwa_gpu biwa_yuzu_astc biwa_shader biwa_yuzu_shader biwa_sirit fmt boost_container
                biwa_volk biwa_window biwa_imgui SDL2-static biwa_platform biwa_a64 biwa_core MbedTLS::mbedcrypto everest p256m)
    if(TARGET ${library})
        string(APPEND biwa_runtime_lines "\"$<TARGET_LINKER_FILE_NAME:${library}>\"\n")
        list(APPEND biwa_runtime_libraries ${library})
    endif()
endforeach()
set(BIWA_RUNTIME_LIBRARIES ${biwa_runtime_libraries} CACHE INTERNAL "")
# SDL's system libraries (user32, gdi32, ... on Windows; m and -pthread elsewhere), as its target
# names them.
get_target_property(biwa_sdl_libraries SDL2-static INTERFACE_LINK_LIBRARIES)
foreach(library IN LISTS biwa_sdl_libraries)
    string(REGEX REPLACE "^\\$<LINK_ONLY:(.*)>$" "\\1" library "${library}")
    if(library MATCHES "BUILD_INTERFACE")
        continue()
    elseif(library MATCHES "^-")
        string(APPEND biwa_runtime_lines "${library}\n")
    else()
        string(APPEND biwa_runtime_lines "-l${library}\n")
    endif()
endforeach()
foreach(library IN LISTS CMAKE_DL_LIBS)  # volk opens the Vulkan loader with dlopen
    string(APPEND biwa_runtime_lines "-l${library}\n")
endforeach()
file(GENERATE OUTPUT ${BIWA_RUNTIME_RSP} CONTENT "${biwa_runtime_lines}" NEWLINE_STYLE UNIX)
