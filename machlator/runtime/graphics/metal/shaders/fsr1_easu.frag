#version 450
// AMD FidelityFX Super Resolution 1.0, EASU (edge adaptive spatial upsampling), fp32 path, as a fragment shader for
// the present-time upscaler (present_up in metal_runtime_present.inl). Ported to GLSL from the algorithm in AMD's
// ffx_fsr1.h (FsrEasuCon / FsrEasuF):
//   Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
//   documentation files (the "Software"), to deal in the Software without restriction, including without limitation
//   the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and
//   to permit persons to whom the Software is furnished to do so, subject to the following conditions: The above
//   copyright notice and this permission notice shall be included in all copies or substantial portions of the
//   Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND (MIT license).
//
//   glslc --target-env=vulkan1.1 -O -mfmt=num fsr1_easu.frag -o fsr1_easu.frag.spv.inc
layout(set = 0, binding = 0) uniform sampler2DArray u_src;  // game frame (input resolution), linear clamp sampler

layout(push_constant) uniform Params {
    vec4 con0;    // FsrEasuCon con0..con3
    vec4 con1;
    vec4 con2;
    vec4 con3;
    vec2 offset;  // output rectangle origin in the render target (pixels)
    float sharp;  // unused here
    float srgb;   // unused here (the RCAS pass encodes)
} pc;

layout(location = 0) out vec4 o_color;

float rcp_lo(float a) { return uintBitsToFloat(0x7ef07ebbu - floatBitsToUint(a)); }
float rsq_lo(float a) { return uintBitsToFloat(0x5f347d74u - (floatBitsToUint(a) >> 1u)); }
vec3 vmin3(vec3 a, vec3 b, vec3 c) { return min(a, min(b, c)); }
vec3 vmax3(vec3 a, vec3 b, vec3 c) { return max(a, max(b, c)); }

void tap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len, float lob, float clp, vec3 c) {
    vec2 v;
    v.x = off.x * dir.x + off.y * dir.y;
    v.y = off.x * (-dir.y) + off.y * dir.x;
    v *= len;
    float d2 = min(v.x * v.x + v.y * v.y, clp);
    float wB = (2.0 / 5.0) * d2 - 1.0;
    float wA = lob * d2 - 1.0;
    wB *= wB;
    wA *= wA;
    wB = (25.0 / 16.0) * wB - (25.0 / 16.0 - 1.0);
    const float w = wB * wA;
    aC += c * w;
    aW += w;
}

void set_dir(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE) {
    const float dc = lD - lC;
    const float cb = lC - lB;
    float lenX = rcp_lo(max(abs(dc), abs(cb)));
    const float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = clamp(abs(dirX) * lenX, 0.0, 1.0);
    lenX *= lenX;
    len += lenX * w;
    const float ec = lE - lC;
    const float ca = lC - lA;
    float lenY = rcp_lo(max(abs(ec), abs(ca)));
    const float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = clamp(abs(dirY) * lenY, 0.0, 1.0);
    lenY *= lenY;
    len += lenY * w;
}

void main() {
    const vec2 ip = floor(gl_FragCoord.xy - pc.offset);
    vec2 pp = ip * pc.con0.xy + pc.con0.zw;
    const vec2 fp = floor(pp);
    pp -= fp;
    const vec2 p0 = fp * pc.con1.xy + pc.con1.zw;
    const vec2 p1 = p0 + pc.con2.xy;
    const vec2 p2 = p0 + pc.con2.zw;
    const vec2 p3 = p0 + pc.con3.xy;
    // 12-tap kernel:  b c / e f g h / i j k l / n o
    const vec4 bczzR = textureGather(u_src, vec3(p0, 0.0), 0);
    const vec4 bczzG = textureGather(u_src, vec3(p0, 0.0), 1);
    const vec4 bczzB = textureGather(u_src, vec3(p0, 0.0), 2);
    const vec4 ijfeR = textureGather(u_src, vec3(p1, 0.0), 0);
    const vec4 ijfeG = textureGather(u_src, vec3(p1, 0.0), 1);
    const vec4 ijfeB = textureGather(u_src, vec3(p1, 0.0), 2);
    const vec4 klhgR = textureGather(u_src, vec3(p2, 0.0), 0);
    const vec4 klhgG = textureGather(u_src, vec3(p2, 0.0), 1);
    const vec4 klhgB = textureGather(u_src, vec3(p2, 0.0), 2);
    const vec4 zzonR = textureGather(u_src, vec3(p3, 0.0), 0);
    const vec4 zzonG = textureGather(u_src, vec3(p3, 0.0), 1);
    const vec4 zzonB = textureGather(u_src, vec3(p3, 0.0), 2);
    // Luma times 2.
    const vec4 bczzL = bczzB * 0.5 + (bczzR * 0.5 + bczzG);
    const vec4 ijfeL = ijfeB * 0.5 + (ijfeR * 0.5 + ijfeG);
    const vec4 klhgL = klhgB * 0.5 + (klhgR * 0.5 + klhgG);
    const vec4 zzonL = zzonB * 0.5 + (zzonR * 0.5 + zzonG);
    const float bL = bczzL.x, cL = bczzL.y;
    const float iL = ijfeL.x, jL = ijfeL.y, fL = ijfeL.z, eL = ijfeL.w;
    const float kL = klhgL.x, lL = klhgL.y, hL = klhgL.z, gL = klhgL.w;
    const float oL = zzonL.z, nL = zzonL.w;
    // Direction and length from the 4 bilinear quads around the sample.
    vec2 dir = vec2(0.0);
    float len = 0.0;
    set_dir(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
    set_dir(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);
    set_dir(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);
    set_dir(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);
    const vec2 dir2 = dir * dir;
    float dirR = dir2.x + dir2.y;
    const bool zro = dirR < (1.0 / 32768.0);
    dirR = zro ? 1.0 : rsq_lo(dirR);
    dir.x = zro ? 1.0 : dir.x;
    dir *= dirR;
    len = len * 0.5;
    len *= len;
    const float stretch = (dir.x * dir.x + dir.y * dir.y) * rcp_lo(max(abs(dir.x), abs(dir.y)));
    const vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    const float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    const float clp = rcp_lo(lob);
    // Deringing: clamp to the 2x2 nearest texels.
    const vec3 f = vec3(ijfeR.z, ijfeG.z, ijfeB.z);
    const vec3 g = vec3(klhgR.w, klhgG.w, klhgB.w);
    const vec3 j = vec3(ijfeR.y, ijfeG.y, ijfeB.y);
    const vec3 k = vec3(klhgR.x, klhgG.x, klhgB.x);
    const vec3 min4 = min(vmin3(f, g, j), k);
    const vec3 max4 = max(vmax3(f, g, j), k);
    vec3 aC = vec3(0.0);
    float aW = 0.0;
    tap(aC, aW, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, vec3(bczzR.x, bczzG.x, bczzB.x));  // b
    tap(aC, aW, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, vec3(bczzR.y, bczzG.y, bczzB.y));  // c
    tap(aC, aW, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, vec3(ijfeR.x, ijfeG.x, ijfeB.x));  // i
    tap(aC, aW, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, j);                                  // j
    tap(aC, aW, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, f);                                  // f
    tap(aC, aW, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, vec3(ijfeR.w, ijfeG.w, ijfeB.w));  // e
    tap(aC, aW, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, k);                                  // k
    tap(aC, aW, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, vec3(klhgR.y, klhgG.y, klhgB.y));   // l
    tap(aC, aW, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, vec3(klhgR.z, klhgG.z, klhgB.z));   // h
    tap(aC, aW, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, g);                                  // g
    tap(aC, aW, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, vec3(zzonR.z, zzonG.z, zzonB.z));   // o
    tap(aC, aW, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, vec3(zzonR.w, zzonG.w, zzonB.w));   // n
    o_color = vec4(min(max4, max(min4, aC / aW)), 1.0);
}
