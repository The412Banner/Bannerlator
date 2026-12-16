#version 450
// Snapdragon Game Super Resolution 1 (SGSR1): single-pass edge-directed spatial upscaler with built-in sharpening, as
// a fragment shader for the present-time upscaler (present_up in metal_runtime_present.inl). GLSL port of the algorithm
// of Qualcomm's sgsr_shader_mobile (OperationMode 1: RGBA input, luma taken from green; textureGather convention of
// Vulkan: x=(i0,j1) y=(i1,j1) z=(i1,j0) w=(i0,j0)):
//   Copyright (c) 2023, Qualcomm Innovation Center, Inc. All rights reserved.
//   SPDX-License-Identifier: BSD-3-Clause
//   Redistribution and use in source and binary forms, with or without modification, are permitted provided that the
//   following conditions are met: (1) redistributions of source code must retain the above copyright notice, this
//   list of conditions and the following disclaimer; (2) redistributions in binary form must reproduce the above
//   copyright notice, this list of conditions and the following disclaimer in the documentation and/or other
//   materials provided with the distribution; (3) neither the name of the copyright holder nor the names of its
//   contributors may be used to endorse or promote products derived from this software without specific prior
//   written permission. THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR
//   IMPLIED WARRANTIES ARE DISCLAIMED.
//
//   glslc --target-env=vulkan1.1 -O -mfmt=num sgsr1.frag -o sgsr1.frag.spv.inc
layout(set = 0, binding = 0) uniform sampler2DArray u_src;  // game frame (input resolution), linear clamp sampler

layout(push_constant) uniform Params {
    vec4 con0;    // xy = 1 / output size
    vec4 con1;    // xy = 1 / input size, zw = input size
    vec4 con2;
    vec4 con3;
    vec2 offset;  // output rectangle origin in the render target (pixels)
    float sharp;  // edge sharpness (2.0 in the reference)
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

const float kEdgeThreshold = 8.0 / 255.0;

float fast_lanczos2(float x) {
    float wA = x - 4.0;
    const float wB = x * wA - wA;
    wA *= wA;
    return wB * wA;
}

vec2 weight_y(float dx, float dy, float c, vec3 data) {
    const float std_dev = data.x;
    const vec2 dir = data.yz;
    const float edge_dis = dx * dir.y + dy * dir.x;
    const float x = (dx * dx + dy * dy) + (edge_dis * edge_dis) * (clamp(c * c * std_dev, 0.0, 1.0) * 0.7 - 1.0);
    const float w = fast_lanczos2(x);
    return vec2(w, w * c);
}

vec2 edge_direction(vec4 left, vec4 right) {
    const float RxLz = right.x - left.z;
    const float RwLy = right.w - left.y;
    const vec2 delta = vec2(RxLz + RwLy, RxLz - RwLy);
    const float len_inv = inversesqrt(delta.x * delta.x + 3.075740e-05 + delta.y * delta.y);
    return delta * len_inv;
}

vec3 encode_srgb(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));
}

void main() {
    const vec2 uv = (floor(frag_xy() - pc.offset) + 0.5) * pc.con0.xy;
    vec4 pix = vec4(textureLod(u_src, vec3(uv, 0.0), 0.0).rgb, 0.0);
    const vec2 img_coord = uv * pc.con1.zw + vec2(-0.5, 0.5);
    const vec2 img_coord_pixel = floor(img_coord);
    vec2 coord = img_coord_pixel * pc.con1.xy;
    const vec2 pl = img_coord - img_coord_pixel;
    vec4 left = textureGather(u_src, vec3(coord, 0.0), 1);
    const float edge_vote = abs(left.z - left.y) + abs(pix.g - left.y) + abs(pix.g - left.z);
    if (edge_vote > kEdgeThreshold) {
        coord.x += pc.con1.x;
        vec4 right = textureGather(u_src, vec3(coord + vec2(pc.con1.x, 0.0), 0.0), 1);
        vec4 up_down;
        up_down.xy = textureGather(u_src, vec3(coord + vec2(0.0, -pc.con1.y), 0.0), 1).wz;
        up_down.zw = textureGather(u_src, vec3(coord + vec2(0.0, pc.con1.y), 0.0), 1).yx;
        const float mean = (left.y + left.z + right.x + right.w) * 0.25;
        left -= vec4(mean);
        right -= vec4(mean);
        up_down -= vec4(mean);
        pix.w = pix.g - mean;
        const float sum = abs(left.x) + abs(left.y) + abs(left.z) + abs(left.w) + abs(right.x) + abs(right.y) +
                          abs(right.z) + abs(right.w) + abs(up_down.x) + abs(up_down.y) + abs(up_down.z) +
                          abs(up_down.w);
        const float sum_mean = 1.014185e+01 / max(sum, 1e-6);
        const float std_dev = sum_mean * sum_mean;
        const vec3 data = vec3(std_dev, edge_direction(left, right));
        vec2 aWY = weight_y(pl.x, pl.y + 1.0, up_down.x, data);
        aWY += weight_y(pl.x - 1.0, pl.y + 1.0, up_down.y, data);
        aWY += weight_y(pl.x - 1.0, pl.y - 2.0, up_down.z, data);
        aWY += weight_y(pl.x, pl.y - 2.0, up_down.w, data);
        aWY += weight_y(pl.x + 1.0, pl.y - 1.0, left.x, data);
        aWY += weight_y(pl.x, pl.y - 1.0, left.y, data);
        aWY += weight_y(pl.x, pl.y, left.z, data);
        aWY += weight_y(pl.x + 1.0, pl.y, left.w, data);
        aWY += weight_y(pl.x - 1.0, pl.y - 1.0, right.x, data);
        aWY += weight_y(pl.x - 2.0, pl.y - 1.0, right.y, data);
        aWY += weight_y(pl.x - 2.0, pl.y, right.z, data);
        aWY += weight_y(pl.x - 1.0, pl.y, right.w, data);
        float final_y = aWY.y / aWY.x;
        const float max_y = max(max(left.y, left.z), max(right.x, right.w));
        const float min_y = min(min(left.y, left.z), min(right.x, right.w));
        final_y = clamp(pc.sharp * final_y, min_y, max_y);
        const float delta_y = clamp(final_y - pix.w, -23.0 / 255.0, 23.0 / 255.0);
        pix.rgb = clamp(pix.rgb + delta_y, 0.0, 1.0);
    }
    vec3 c = pix.rgb;
    if (pc.srgb > 0.5) c = encode_srgb(c);
    o_color = vec4(c, 1.0);
}
