# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# Shaders (docs/design/07-shaders.md): a game's Maxwell code translated to SPIR-V by the shader
# recompiler ported from yuzu (third_party/yuzu).
biwa_add_module(shader LAYER 2
    SOURCES src/translate.cpp
    DEPS core
    LIBS biwa_yuzu_shader)
