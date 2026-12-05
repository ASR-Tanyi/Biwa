// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// One of Biwa's own shaders (src/gpu/src/shaders.h): the triangle with corners (-1, -1), (1, -1)
// and (-1, 1), half of whatever it renders to, from the vertex index alone.

#version 450

void main() {
    const vec2 corners[3] = vec2[3](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(-1.0, 1.0));
    gl_Position = vec4(corners[gl_VertexIndex % 3], 0.0, 1.0);
}
