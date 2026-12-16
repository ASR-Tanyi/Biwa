# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The game's window on the host, the keyboard and mouse as a controller, and the audio device (SDL 2;
# docs/design/08-audio-input-media.md).
biwa_add_module(window LAYER 2
    SOURCES src/audio.cpp src/input.cpp src/window.cpp
    DEPS core
    LIBS SDL2::SDL2-static)
