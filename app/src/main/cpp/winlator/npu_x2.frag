#version 450

// Own NPU upscaler (npusr/): puts the network's detail on the bilinear picture. The network answers per input pixel
// with 12 bytes: the detail of its 2x2 output pixels, 4 bytes R, 4 G, 4 B, each (value - 128) * detailScale.
// Read as three RGBA8 texels per input pixel (R, G, B), a texel's components = the 2x2 pixels in reading order.
// Output exactly twice the input: one output pixel = one network pixel. Any other size: the four nearest network
// pixels, bilinear.

precision mediump float;

layout(set = 0, binding = 0) uniform mediump sampler2D src;
layout(set = 0, binding = 1) uniform mediump samplerBuffer detail;

layout(push_constant) uniform PC {
    highp vec4 ndc;    // consumed by upscale.vert
    highp vec2 inSize; // input picture in pixels
    float detailScale;
    float exact;       // 1 = the output is exactly twice the input
} pc;

layout(location = 0) in highp vec2 fragTexCoord;
layout(location = 0) out vec4 outColor;

vec3 x2(highp ivec2 p) {
    highp ivec2 n = ivec2(pc.inSize);
    p = clamp(p, ivec2(0), n * 2 - 1);
    highp int at = ((p.y >> 1) * n.x + (p.x >> 1)) * 3;
    int c = ((p.y & 1) << 1) | (p.x & 1);
    return vec3(texelFetch(detail, at)[c], texelFetch(detail, at + 1)[c], texelFetch(detail, at + 2)[c]);
}

void main() {
    highp vec2 at = fragTexCoord * pc.inSize * 2.0;
    vec3 d;
    if (pc.exact > 0.5) {
        d = x2(ivec2(at));
    } else {
        highp vec2 b = floor(at - 0.5);
        vec2 f = at - 0.5 - b;
        highp ivec2 i = ivec2(b);
        d = mix(mix(x2(i), x2(i + ivec2(1, 0)), f.x), mix(x2(i + ivec2(0, 1)), x2(i + ivec2(1, 1)), f.x), f.y);
    }
    vec3 c = textureLod(src, fragTexCoord, 0.0).rgb + (d - 128.0 / 255.0) * (255.0 * pc.detailScale);
    outColor = vec4(clamp(c, 0.0, 1.0), 1.0);
}
