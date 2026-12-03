# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The host system under the runtime and the tools: virtual memory, threads, and running programs
# (docs/design/05-runtime-os.md).
biwa_add_module(platform LAYER 1
    SOURCES src/process.cpp src/thread.cpp src/virtual_memory.cpp
    DEPS core)
