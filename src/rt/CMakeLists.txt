# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The runtime library the game executable links (docs/design/05-runtime-os.md). For now: dispatch
# between lifted code and the interpreter, and coverage (docs/design/04-cpu-recompiler.md).
biwa_add_module(rt LAYER 4
    SOURCES src/address_space.cpp src/coverage.cpp src/dispatch.cpp src/memory_map.cpp
    DEPS core a64 platform)
