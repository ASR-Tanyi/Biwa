# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The game's window on the host, and the keyboard and mouse as a controller (SDL 2;
# docs/design/05-runtime-os.md, "Window and input").
biwa_add_module(window LAYER 2
    SOURCES src/input.cpp src/window.cpp
    DEPS core
    LIBS SDL2::SDL2-static)
