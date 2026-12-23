#version 450

// Own NPU upscaler (npusr/): puts the network's detail on the bilinear picture. The network answers per input pixel
// with 12 bytes: the detail of its 2x2 output pixels, 4 bytes R, 4 G, 4 B, each (value - 128) * detailScale.
// Output exactly twice the input: one output pixel = one network pixel. Any other size: the four nearest network
// pixels, bilinear.

layout(set = 0, binding = 0) uniform sampler2D src;
layout(set = 0, binding = 1, std430) readonly buffer Detail { uint word[]; } detail;

layout(push_constant) uniform PC {
    vec4 ndc;          // consumed by upscale.vert
    vec2 inSize;       // input picture in pixels
    float detailScale;
    float exact;       // 1 = the output is exactly twice the input
} pc;

layout(location = 0) in vec2 fragTexCoord;
layout(location = 0) out vec4 outColor;

vec3 x2(ivec2 p) {
    ivec2 n = ivec2(pc.inSize);
    p = clamp(p, ivec2(0), n * 2 - 1);
    int at = ((p.y >> 1) * n.x + (p.x >> 1)) * 3;
    int sh = (((p.y & 1) << 1) | (p.x & 1)) << 3;
    uvec3 w = uvec3(detail.word[at], detail.word[at + 1], detail.word[at + 2]);
    vec3 d = (vec3((w >> sh) & 255u) - 128.0) * pc.detailScale;
    return clamp(textureLod(src, (vec2(p) + 0.5) / (pc.inSize * 2.0), 0.0).rgb + d, 0.0, 1.0);
}

void main() {
    vec2 at = fragTexCoord * pc.inSize * 2.0;
    vec3 c;
    if (pc.exact > 0.5) {
        c = x2(ivec2(at));
    } else {
        vec2 b = floor(at - 0.5);
        vec2 f = at - 0.5 - b;
        ivec2 i = ivec2(b);
        c = mix(mix(x2(i), x2(i + ivec2(1, 0)), f.x), mix(x2(i + ivec2(0, 1)), x2(i + ivec2(1, 1)), f.x), f.y);
    }
    outColor = vec4(c, 1.0);
}
