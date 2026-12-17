# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The game's window on the host, the keyboard, mouse and game controllers as the players' controllers
# and their key map, and the audio device (SDL 2; docs/design/08-audio-input-media.md).
biwa_add_module(window LAYER 2
    SOURCES src/audio.cpp src/gamepads.cpp src/input.cpp src/window.cpp
    DEPS core
    LIBS SDL2::SDL2-static)
