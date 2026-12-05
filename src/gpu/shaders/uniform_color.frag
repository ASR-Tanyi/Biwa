// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// One of Biwa's own shaders (src/gpu/src/shaders.h): the colour in the first 16 bytes of the
// uniform buffer the game binds at fragment index 0.

#version 450

layout(set = 0, binding = 0, std140) uniform Color {
    vec4 color;
};

layout(location = 0) out vec4 out_color;

void main() {
    out_color = color;
}
