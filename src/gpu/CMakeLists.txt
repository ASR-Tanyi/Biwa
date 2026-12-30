# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The GPU (docs/design/06-gpu-nvn-vulkan.md): the objects and commands NVN's calls become, kept by
# reference counts so that a recorded command keeps what it names, and the Vulkan device that runs
# them, loaded at run time through volk.
biwa_add_module(gpu LAYER 3
    SOURCES src/astc.cpp src/block_linear.cpp src/device.cpp src/objects.cpp src/pipelines.cpp src/program.cpp
            src/submit.cpp src/swapchain.cpp src/vma.cpp
    DEPS core
    LIBS biwa_volk biwa_vma biwa_xxhash biwa_yuzu_astc)
# Vulkan's create-info structs are filled with designated initializers that name only what differs
# from zero; the rest is zero by the language's rules.
target_compile_options(biwa_gpu PRIVATE -Wno-missing-field-initializers)

# Biwa's own shaders and yuzu's ASTC decoder, compiled again into src/gpu/src/shaders.inc by `biwa_shaders` (which needs
# glslang; the build itself does not).
find_program(BIWA_GLSLANG NAMES glslangValidator)
if(BIWA_GLSLANG)
    add_custom_target(biwa_shaders
        COMMAND ${CMAKE_COMMAND} -DGLSLANG=${BIWA_GLSLANG} -DROOT=${PROJECT_SOURCE_DIR}
                -DOUTPUT=${CMAKE_CURRENT_SOURCE_DIR}/src/shaders.inc -DWORK=${CMAKE_CURRENT_BINARY_DIR}/shaders
                -P ${PROJECT_SOURCE_DIR}/cmake/BiwaShaders.cmake
        COMMENT "Compiling shaders into src/gpu/src/shaders.inc"
        VERBATIM)
endif()
