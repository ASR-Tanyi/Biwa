# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The game's window on the host, the keyboard, mouse and game controllers as the players' controllers,
# their key map and its editor, and the audio device (SDL 2; docs/design/08-audio-input-media.md).
biwa_add_module(window LAYER 2
    SOURCES src/audio.cpp src/editor.cpp src/gamepads.cpp src/host.cpp src/input.cpp src/window.cpp
    DEPS core
    LIBS SDL2::SDL2-static biwa_imgui)

# nanosvg's implementation, without Biwa's warnings (it is not Biwa's code).
target_sources(biwa_window PRIVATE src/nanosvg.cpp)
set_source_files_properties(src/nanosvg.cpp PROPERTIES COMPILE_OPTIONS "-w")
target_link_libraries(biwa_window PRIVATE biwa_nanosvg)

# The key-map editor's controller picture, carried in the code (src/editor.cpp).
set(biwa_controller_svg ${CMAKE_CURRENT_SOURCE_DIR}/assets/controller.svg)
set(biwa_controller_svg_source ${CMAKE_CURRENT_BINARY_DIR}/embedded/controller_svg.cpp)
add_custom_command(OUTPUT ${biwa_controller_svg_source}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${biwa_controller_svg} -DOUTPUT=${biwa_controller_svg_source}
            -DNAME=kControllerSvg -DNAMESPACE=biwa::window::embedded -P ${PROJECT_SOURCE_DIR}/cmake/BiwaEmbed.cmake
    DEPENDS ${biwa_controller_svg} ${PROJECT_SOURCE_DIR}/cmake/BiwaEmbed.cmake
    COMMENT "Embedding the controller's picture"
    VERBATIM)
target_sources(biwa_window PRIVATE ${biwa_controller_svg_source})
