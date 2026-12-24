#version 450
/*
 * The object of a transfer or of a scene's background: corners that the
 * renderer has worked out. Same interface as ../../usse/usse.h, stage vertex:
 * x, y, z, w and four texture coordinates per vertex.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
layout(set = 0, binding = 1) readonly buffer Vertices { float v[]; };
layout(push_constant) uniform View { vec4 scale; vec4 offset; };
layout(location = 0) out vec4 coord0;
layout(location = 1) out vec4 coord1;
layout(location = 2) out vec4 coord2;
layout(location = 3) out vec4 coord3;

void main()
{
    int at = gl_VertexIndex * 12;
    vec4 p = vec4(v[at], v[at + 1], v[at + 2], v[at + 3]);

    coord0 = vec4(v[at + 4], v[at + 5], 0, 1);
    coord1 = vec4(v[at + 6], v[at + 7], 0, 1);
    coord2 = vec4(v[at + 8], v[at + 9], 0, 1);
    coord3 = vec4(v[at + 10], v[at + 11], 0, 1);
    gl_Position = vec4(p.xyz * scale.xyz + offset.xyz * p.w, p.w);
}
