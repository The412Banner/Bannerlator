#version 450
// AMD FidelityFX Super Resolution 1.0, RCAS (robust contrast adaptive sharpening) with denoise, fp32 path, as the
// second (final) pass of the FSR1 present-time upscaler (present_up in metal_runtime_present.inl). Ported to GLSL from
// the algorithm in AMD's ffx_fsr1.h (FsrRcasCon / FsrRcasF):
//   Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
//   documentation files (the "Software"), to deal in the Software without restriction, including without limitation
//   the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and
//   to permit persons to whom the Software is furnished to do so, subject to the following conditions: The above
//   copyright notice and this permission notice shall be included in all copies or substantial portions of the
//   Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND (MIT license).
//
//   glslc --target-env=vulkan1.1 -O -mfmt=num fsr1_rcas.frag -o fsr1_rcas.frag.spv.inc
layout(set = 0, binding = 0) uniform sampler2DArray u_src;  // EASU output (output resolution)

layout(push_constant) uniform Params {
    vec4 con0;
    vec4 con1;
    vec4 con2;
    vec4 con3;
    vec2 offset;  // output rectangle origin in the render target (pixels)
    float sharp;  // exp2(-sharpness in stops)
    float srgb;   // 1 = input holds linear values (sRGB drawable) and the target is UNORM: encode
    vec4 rot;     // swapchain pre-rotation: x = 0 / 1 / 2 / 3 (none, 90, 180, 270 clockwise), yz = target size
} pc;

layout(location = 0) out vec4 o_color;

// Pixel position in the picture as the user sees it (the target may hold it turned: pre-rotated swapchain).
vec2 frag_xy() {
    const vec2 p = gl_FragCoord.xy;
    if (pc.rot.x > 2.5) return vec2(pc.rot.z - p.y, p.x);
    if (pc.rot.x > 1.5) return vec2(pc.rot.y - p.x, pc.rot.z - p.y);
    if (pc.rot.x > 0.5) return vec2(p.y, pc.rot.y - p.x);
    return p;
}

const float kRcasLimit = 0.25 - (1.0 / 16.0);

vec3 load(ivec2 p, ivec2 mx) { return texelFetch(u_src, ivec3(clamp(p, ivec2(0), mx), 0), 0).rgb; }

vec3 encode_srgb(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));
}

void main() {
    const ivec2 sp = ivec2(floor(frag_xy() - pc.offset));
    const ivec2 mx = textureSize(u_src, 0).xy - 1;
    //    b
    //  d e f
    //    h
    const vec3 b = load(sp + ivec2(0, -1), mx);
    const vec3 d = load(sp + ivec2(-1, 0), mx);
    const vec3 e = load(sp, mx);
    const vec3 f = load(sp + ivec2(1, 0), mx);
    const vec3 h = load(sp + ivec2(0, 1), mx);
    // Luma times 2.
    const float bL = b.b * 0.5 + (b.r * 0.5 + b.g);
    const float dL = d.b * 0.5 + (d.r * 0.5 + d.g);
    const float eL = e.b * 0.5 + (e.r * 0.5 + e.g);
    const float fL = f.b * 0.5 + (f.r * 0.5 + f.g);
    const float hL = h.b * 0.5 + (h.r * 0.5 + h.g);
    // Noise detection.
    float nz = 0.25 * bL + 0.25 * dL + 0.25 * fL + 0.25 * hL - eL;
    const float rng = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);
    nz = clamp(abs(nz) / max(rng, 1.0 / 65536.0), 0.0, 1.0);
    nz = -0.5 * nz + 1.0;
    // Min and max of the ring; the lobe that keeps the result inside [0, 1].
    const vec3 mn4 = min(min(min(b, d), f), h);
    const vec3 mx4 = max(max(max(b, d), f), h);
    const vec3 hitMin = mn4 / max(4.0 * mx4, vec3(1.0 / 65536.0));
    const vec3 hitMax = (1.0 - mx4) / min(4.0 * mn4 - 4.0, vec3(-1.0 / 65536.0));
    const vec3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-kRcasLimit, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * pc.sharp;
    lobe *= nz;
    const float rcpL = 1.0 / (4.0 * lobe + 1.0);
    vec3 c = (lobe * b + lobe * d + lobe * h + lobe * f + e) * rcpL;
    if (pc.srgb > 0.5) c = encode_srgb(c);
    o_color = vec4(c, 1.0);
}
