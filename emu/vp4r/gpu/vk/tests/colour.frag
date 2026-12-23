#version 450
/* Test: the colour, over the pixel by its alpha if BLEND, times a texture if
 * TEXTURE, only the texture if COPY, only the cube if CUBE.
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later */
#extension GL_ARB_fragment_shader_interlock : require
layout(early_fragment_tests) in;
layout(pixel_interlock_ordered) in;
#if defined COPY || defined CUBE
layout(location = 0) in vec4 coord;
#else
layout(location = 0) in vec4 colour;
layout(location = 1) in vec4 coord;
#endif
layout(set = 2, binding = 0, r32ui) coherent uniform uimage2D pixel;
#ifdef CUBE
layout(set = 1, binding = 0) uniform samplerCube image;
#else
layout(set = 1, binding = 0) uniform sampler2D image;
#endif

void main()
{
#ifdef COPY
    vec4 c = texture(image, coord.xy);
#elif defined CUBE
    vec4 c = texture(image, coord.xyz);
#elif defined TEXTURE
    vec4 c = colour * texture(image, coord.xy);
#else
    vec4 c = colour;
#endif
    ivec2 at = ivec2(gl_FragCoord.xy);

    beginInvocationInterlockARB();
#ifdef BLEND
    vec4 under = unpackUnorm4x8(imageLoad(pixel, at).x);

    c = c * c.a + under * (1 - c.a);
#endif
    if (!gl_HelperInvocation) {
        imageStore(pixel, at, uvec4(packUnorm4x8(c)));
    }
    endInvocationInterlockARB();
}
