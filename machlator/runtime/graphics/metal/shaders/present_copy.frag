#version 450
// Plain (bilinear) copy of the game's frame into a pre-rotated swapchain image: the present path's blit cannot turn
// a picture, so with swapchain pre-rotation (VkContext::swapchain_rotation) the composite without an upscaler draws
// it with this shader instead (present_up in metal_runtime_present.inl). Same push block as the upscaler passes.
// HDR output (srgb = 2): the game's extended-range linear frame (scRGB: BT.709 primaries, 1.0 = SDR white, values
// above 1 = EDR headroom) is written into an HDR10 swapchain (A2B10G10R10, BT.2020 primaries, SMPTE ST 2084 / PQ).
//   glslc --target-env=vulkan1.1 -O -mfmt=num present_copy.frag -o present_copy.frag.spv.inc
layout(set = 0, binding = 0) uniform sampler2DArray u_src;  // game frame, linear clamp sampler

layout(push_constant) uniform Params {
    vec4 con0;    // xy = 1 / output rectangle size
    vec4 con1;
    vec4 con2;    // HDR output: x = SDR white in nits (scRGB 1.0), y = brightest nits the panel shows
    vec4 con3;
    vec2 offset;  // output rectangle origin (pixels, as the user sees the picture)
    float sharp;
    float srgb;   // 1 = input holds linear values (sRGB drawable) and the target is UNORM: encode; 2 = scRGB -> PQ; 3 = PQ -> SDR
    vec4 rot;     // swapchain pre-rotation: x = 0 / 1 / 2 / 3 (none, 90, 180, 270 clockwise), yz = target size
} pc;

layout(location = 0) out vec4 o_color;

vec2 frag_xy() {
    const vec2 p = gl_FragCoord.xy;
    if (pc.rot.x > 2.5) return vec2(pc.rot.z - p.y, p.x);
    if (pc.rot.x > 1.5) return vec2(pc.rot.y - p.x, pc.rot.z - p.y);
    if (pc.rot.x > 0.5) return vec2(p.y, pc.rot.y - p.x);
    return p;
}

vec3 encode_srgb(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));
}

// Linear BT.709 / sRGB primaries -> BT.2020 primaries (ITU-R BT.2087); GLSL matrices are given column by column.
const mat3 kBt709To2020 = mat3(0.627404, 0.069097, 0.016391,
                               0.329283, 0.919540, 0.088013,
                               0.043313, 0.011362, 0.895595);

vec3 encode_pq(vec3 scrgb) {
    // Negative scRGB values are colours outside BT.709; most of them lie inside BT.2020 after the conversion.
    vec3 nits = kBt709To2020 * scrgb * pc.con2.x;
    nits = clamp(nits, 0.0, pc.con2.y);
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const vec3 y = pow(nits / 10000.0, vec3(m1));
    return pow((c1 + c2 * y) / (1.0 + c3 * y), vec3(m2));
}

// BT.2020 -> BT.709 primaries (inverse of kBt709To2020), column by column.
const mat3 kBt2020To709 = mat3(1.660491, -0.124550, -0.018151,
                               -0.587641, 1.132900, -0.100579,
                               -0.072850, -0.008349, 1.118730);

// srgb = 3: the game's frame is already PQ (Cyberpunk 2077's HDR10, colour space kCGColorSpaceITUR_2100_PQ) but the
// swapchain is SDR: decode to nits, BT.2020 -> BT.709, SDR white (con2.x nits) = 1.0, soft shoulder from 0.8 into 1.0,
// then sRGB-encode unless the swapchain view does it (con2.z = 1: encode here).
vec3 pq_to_sdr(vec3 e) {
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const vec3 p = pow(clamp(e, 0.0, 1.0), vec3(1.0 / m2));
    const vec3 nits = 10000.0 * pow(max(p - c1, 0.0) / (c2 - c3 * p), vec3(1.0 / m1));
    vec3 c = max(kBt2020To709 * (nits / pc.con2.x), 0.0);
    const vec3 over = max(c - 0.8, 0.0);
    c = min(c, 0.8) + 0.2 * (1.0 - exp(-over / 0.2));
    return pc.con2.z > 0.5 ? encode_srgb(c) : c;
}

void main() {
    const vec2 uv = (floor(frag_xy() - pc.offset) + 0.5) * pc.con0.xy;
    vec3 c = textureLod(u_src, vec3(uv, 0.0), 0.0).rgb;
    if (pc.srgb > 2.5) c = pq_to_sdr(c);
    else if (pc.srgb > 1.5) c = encode_pq(c);
    else if (pc.srgb > 0.5) c = encode_srgb(c);
    o_color = vec4(c, 1.0);
}
