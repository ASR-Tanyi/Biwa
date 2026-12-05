# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The GPU (docs/design/06-gpu-nvn-vulkan.md): the objects and commands NVN's calls become, kept by
# reference counts so that a recorded command keeps what it names, and the Vulkan device that runs
# them, loaded at run time through volk.
biwa_add_module(gpu LAYER 3
    SOURCES src/device.cpp src/objects.cpp src/submit.cpp
    DEPS core
    LIBS biwa_volk)
# Vulkan's create-info structs are filled with designated initializers that name only what differs
# from zero; the rest is zero by the language's rules.
target_compile_options(biwa_gpu PRIVATE -Wno-missing-field-initializers)
