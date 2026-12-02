# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# Module analysis, function discovery and the C emitter (docs/design/04-cpu-recompiler.md).
biwa_add_module(lift LAYER 2
    SOURCES src/emit.cpp src/entries.cpp src/functions.cpp src/link.cpp src/module.cpp src/port.cpp
    DEPS a64 nx)
