# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The host system under the runtime and the tools: virtual memory, threads, running programs
# (docs/design/05-runtime-os.md), and host faults for crash reports (docs/design/09-testing-and-debugging.md).
biwa_add_module(platform LAYER 1
    SOURCES src/fault.cpp src/process.cpp src/thread.cpp src/virtual_memory.cpp
    DEPS core)
