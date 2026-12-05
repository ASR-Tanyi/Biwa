# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The GPU (docs/design/06-gpu-nvn-vulkan.md): the objects and commands NVN's calls become, kept by
# reference counts so that a recorded command keeps what it names.
biwa_add_module(gpu LAYER 3
    SOURCES src/objects.cpp
    DEPS core)
