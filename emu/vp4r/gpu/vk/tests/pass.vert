#version 450
/* Test: x, y, z, w, a colour and a texture coordinate, as they are.
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later */
layout(set = 0, binding = 1) readonly buffer Vertices { float v[]; };
layout(push_constant) uniform View { vec4 scale; vec4 offset; };
layout(location = 0) out vec4 colour;
layout(location = 1) out vec4 coord;

void main()
{
    int at = gl_VertexIndex * 10;
    vec4 p = vec4(v[at], v[at + 1], v[at + 2], v[at + 3]);

    colour = vec4(v[at + 4], v[at + 5], v[at + 6], v[at + 7]);
    coord = vec4(v[at + 8], v[at + 9], 0, 1);
    gl_Position = vec4(p.xyz * scale.xyz + offset.xyz * p.w, p.w);
}
