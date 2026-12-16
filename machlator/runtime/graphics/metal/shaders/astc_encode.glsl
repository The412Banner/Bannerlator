// ASTC 4x4 LDR encoder of one block, for bcn_decode.comp: on a GPU without BC (Mali) the RGBA8 BC formats (BC1, BC2,
// BC3, BC7) are stored as ASTC 4x4 instead of RGBA8 when the driver samples ASTC: 1 byte a texel instead of 4, the
// size of BC2 / BC3 / BC7 and twice that of BC1, so textures take a quarter of the memory and of the bandwidth they
// took decoded. The decoded block (g_tex, RGBA8) is re-encoded; written for this runtime from the format description
// (Khronos Data Format Specification, ASTC), tables from tools/gen_astc_tables.py.
//
// One partition, one 4x4 weight grid. Candidates, the one with the smallest squared error is kept:
//   all 16 texels equal            -> void-extent block (exact)
//   alpha 255 everywhere           -> RGB (CEM 8): 16 weight levels + endpoints of range 192 (46 bits),
//                                     8 levels + range 256, 4 levels + range 256 (BC1 blocks: its weights 0, 21, 43, 64
//                                     of 64 and its 8-bit endpoints are both representable, so they stay exact)
//   alpha varies                   -> RGBA (CEM 12): 8 levels + range 192, 4 levels + range 256, and two weight
//                                     planes (alpha on its own plane) of 4 levels + range 48
// Endpoints: principal axis of the texels, then one least-squares pass for the quantized weights. A block that BC7
// splits into 2-3 subsets loses detail here (no partitions searched).
#include "astc_encode_tables.glsl"

uint tbl8(uint w, uint i) { return (w >> (8u * (i & 3u))) & 0xFFu; }
uint trit_pack(uint k) { return tbl8(kTritPack[k >> 2u], k); }
uint unq_e192(uint v) { return tbl8(kUnqE192[v >> 2u], v); }
uint quant_e192(uint x) { return tbl8(kQuantE192[x >> 2u], x); }
uint unq_e48(uint v) { return tbl8(kUnqE48[v >> 2u], v); }
uint quant_e48(uint x) { return tbl8(kQuantE48[x >> 2u], x); }

// Endpoint ranges (codes of the candidates).
const uint kE256 = 0u, kE192 = 1u, kE48 = 2u;

uint ep_quant(uint range, float x) {
    uint v = uint(clamp(x + 0.5, 0.0, 255.0));
    return range == kE256 ? v : range == kE192 ? quant_e192(v) : quant_e48(v);
}
uint ep_unq(uint range, uint q) { return range == kE256 ? q : range == kE192 ? unq_e192(q) : unq_e48(q); }

// Unquantized weight (of 64) of a weight of `wbits` bits (2, 3 or 4: bit replication to 6 bits, +1 above 32).
uint w_unq(uint wbits, uint q) {
    uint v = wbits == 2u ? (q << 4u) | (q << 2u) | q : wbits == 3u ? (q << 3u) | q : (q << 2u) | (q >> 2u);
    return v > 32u ? v + 1u : v;
}
// Nearest quantized weight of `t` (0..1).
uint w_quant(uint wbits, float t) {
    uint levels = 1u << wbits;
    float w = clamp(t, 0.0, 1.0) * 64.0;
    uint q = uint(clamp(t, 0.0, 1.0) * float(levels - 1u) + 0.5);
    uint best = q;
    float be = abs(float(w_unq(wbits, q)) - w);
    if (q > 0u && abs(float(w_unq(wbits, q - 1u)) - w) < be) { best = q - 1u; be = abs(float(w_unq(wbits, q - 1u)) - w); }
    if (q + 1u < levels && abs(float(w_unq(wbits, q + 1u)) - w) < be) best = q + 1u;
    return best;
}

// The 8-bit value an ASTC decoder gives for endpoints e0, e1 (8-bit) and weight w (of 64): the endpoints are widened to
// 16 bits (e * 257), interpolated, and the top 8 bits are the UNORM8 / sRGB value.
uint lerp8(uint e0, uint e1, uint w) { return ((e0 * 257u * (64u - w) + e1 * 257u * w + 32u) >> 6u) >> 8u; }

vec4 g_px[16];
uvec4 g_out;

void put_bits(uint off, uint n, uint v) {
    if (n == 0u) return;
    if (n < 32u) v &= (1u << n) - 1u;
    uint w = off >> 5u, s = off & 31u;
    g_out[w] |= v << s;
    if (s + n > 32u) g_out[w + 1u] |= v >> (32u - s);
}

// Integer sequence: `count` endpoint values of range `range` from bit 17.
void put_endpoints(uint range, uint q[8], uint count) {
    uint pos = 17u;
    if (range == kE256) {
        for (uint i = 0u; i < count; ++i) { put_bits(pos, 8u, q[i]); pos += 8u; }
        return;
    }
    uint n = range == kE192 ? 6u : 4u;
    uint end = pos + count * n + (8u * count + 4u) / 5u;
    for (uint g = 0u; g < count; g += 5u) {
        uint t[5], m[5];
        for (uint i = 0u; i < 5u; ++i) {
            uint v = g + i < count ? q[g + i] : 0u;
            t[i] = v >> n;
            m[i] = v & ((1u << n) - 1u);
        }
        uint T = trit_pack(t[0] + 3u * t[1] + 9u * t[2] + 27u * t[3] + 81u * t[4]);
        // m0, T[1:0], m1, T[3:2], m2, T[4], m3, T[6:5], m4, T[7]; a partial last group stops at `end`.
        uint vals[10] = uint[](m[0], T & 3u, m[1], (T >> 2u) & 3u, m[2], (T >> 4u) & 1u, m[3], (T >> 5u) & 3u, m[4],
                               T >> 7u);
        uint lens[10] = uint[](n, 2u, n, 2u, n, 1u, n, 2u, n, 1u);
        for (uint k = 0u; k < 10u && pos < end; ++k) {
            put_bits(pos, min(lens[k], end - pos), vals[k]);
            pos += lens[k];
        }
    }
}

// The weight stream (weight i at bit i * b, at most 64 bits) is stored bit-reversed from bit 127 down.
void put_weights(uint64_t ws) {
    g_out.w |= bitfieldReverse(uint(ws));
    g_out.z |= bitfieldReverse(uint(ws >> 32));
}

// Principal axis of the texels (channels 0..nc-1) around `mean`.
vec4 principal_axis(vec4 mean, uint nc) {
    mat4 cov = mat4(0.0);
    vec4 lo = vec4(255.0), hi = vec4(0.0);
    for (uint t = 0u; t < 16u; ++t) {
        vec4 d = g_px[t] - mean;
        if (nc == 3u) d.a = 0.0;
        cov += outerProduct(d, d);
        lo = min(lo, g_px[t]);
        hi = max(hi, g_px[t]);
    }
    vec4 axis = hi - lo;
    if (nc == 3u) axis.a = 0.0;
    if (dot(axis, axis) < 1e-6) return nc == 3u ? vec4(0.57735, 0.57735, 0.57735, 0.0) : vec4(0.5);
    for (int i = 0; i < 6; ++i) {
        vec4 n = cov * axis;
        float l = length(n);
        if (l < 1e-6) break;
        axis = n / l;
    }
    return normalize(axis);
}

// Single plane: CEM 8 (rgb, nc 3) or CEM 12 (rgba, nc 4). Returns the squared error; the block is in g_out.
float encode_single(uint nc, uint wbits, uint range) {
    vec4 mean = vec4(0.0);
    for (uint t = 0u; t < 16u; ++t) mean += g_px[t];
    mean /= 16.0;
    if (nc == 3u) mean.a = 255.0;
    vec4 axis = principal_axis(mean, nc);
    float tmin = 1e9, tmax = -1e9;
    for (uint t = 0u; t < 16u; ++t) {
        float p = dot(g_px[t] - mean, axis);
        tmin = min(tmin, p);
        tmax = max(tmax, p);
    }
    vec4 e0 = clamp(mean + axis * tmin, 0.0, 255.0), e1 = clamp(mean + axis * tmax, 0.0, 255.0);
    // Least squares for the weights the endpoints give (quantized as they will be stored).
    {
        vec4 d = e1 - e0;
        float dd = dot(d, d);
        float A = 0.0, B = 0.0, C = 0.0;
        vec4 X = vec4(0.0), Y = vec4(0.0);
        for (uint t = 0u; t < 16u; ++t) {
            float w = dd > 0.0 ? float(w_unq(wbits, w_quant(wbits, dot(g_px[t] - e0, d) / dd))) / 64.0 : 0.0;
            A += (1.0 - w) * (1.0 - w);
            B += (1.0 - w) * w;
            C += w * w;
            X += (1.0 - w) * g_px[t];
            Y += w * g_px[t];
        }
        float det = A * C - B * B;
        if (abs(det) > 1e-3) {
            e0 = clamp((C * X - B * Y) / det, 0.0, 255.0);
            e1 = clamp((A * Y - B * X) / det, 0.0, 255.0);
        }
    }
    uvec4 q0, q1, u0, u1;
    for (uint c = 0u; c < 4u; ++c) {
        q0[c] = ep_quant(range, e0[c]);
        q1[c] = ep_quant(range, e1[c]);
        u0[c] = ep_unq(range, q0[c]);
        u1[c] = ep_unq(range, q1[c]);
    }
    // The decoder swaps the endpoints and applies blue contraction when the second endpoint's RGB sum is the smaller.
    if (u1.r + u1.g + u1.b < u0.r + u0.g + u0.b) {
        uvec4 tq = q0; q0 = q1; q1 = tq;
        uvec4 tu = u0; u0 = u1; u1 = tu;
    }
    if (nc == 3u) { u0.a = 255u; u1.a = 255u; }
    g_out = uvec4(0u);
    uint bm = wbits == 4u ? 578u : wbits == 3u ? 83u : 66u;  // 4x4 grid, single plane; 16 / 8 / 4 weight levels
    put_bits(0u, 11u, bm);
    put_bits(13u, 4u, nc == 3u ? 8u : 12u);
    uint q[8] = uint[](q0.r, q1.r, q0.g, q1.g, q0.b, q1.b, q0.a, q1.a);
    put_endpoints(range, q, nc * 2u);
    vec4 d = vec4(u1) - vec4(u0);
    if (nc == 3u) d.a = 0.0;
    float dd = dot(d, d);
    float err = 0.0;
    uint64_t ws = 0ul;
    for (uint t = 0u; t < 16u; ++t) {
        uint wq = dd > 0.0 ? w_quant(wbits, dot(g_px[t] - vec4(u0), d) / dd) : 0u;
        ws |= uint64_t(wq) << (t * wbits);
        uint w = w_unq(wbits, wq);
        vec4 r = vec4(lerp8(u0.r, u1.r, w), lerp8(u0.g, u1.g, w), lerp8(u0.b, u1.b, w), lerp8(u0.a, u1.a, w));
        vec4 e = r - g_px[t];
        err += dot(e, e);
    }
    put_weights(ws);
    return err;
}

// Two planes (CEM 12, alpha on plane 2): RGB and alpha weights of 4 levels each, endpoints of range 48.
float encode_dual() {
    vec4 mean = vec4(0.0);
    for (uint t = 0u; t < 16u; ++t) mean += g_px[t];
    mean /= 16.0;
    vec4 axis = principal_axis(vec4(mean.rgb, 0.0), 3u);
    float tmin = 1e9, tmax = -1e9, amin = 255.0, amax = 0.0;
    for (uint t = 0u; t < 16u; ++t) {
        float p = dot(vec4(g_px[t].rgb, 0.0) - vec4(mean.rgb, 0.0), axis);
        tmin = min(tmin, p);
        tmax = max(tmax, p);
        amin = min(amin, g_px[t].a);
        amax = max(amax, g_px[t].a);
    }
    vec3 e0 = clamp(mean.rgb + axis.rgb * tmin, 0.0, 255.0), e1 = clamp(mean.rgb + axis.rgb * tmax, 0.0, 255.0);
    uvec4 q0, q1, u0, u1;
    for (uint c = 0u; c < 3u; ++c) {
        q0[c] = ep_quant(kE48, e0[c]);
        q1[c] = ep_quant(kE48, e1[c]);
        u0[c] = ep_unq(kE48, q0[c]);
        u1[c] = ep_unq(kE48, q1[c]);
    }
    q0.a = ep_quant(kE48, amin);
    q1.a = ep_quant(kE48, amax);
    u0.a = ep_unq(kE48, q0.a);
    u1.a = ep_unq(kE48, q1.a);
    if (u1.r + u1.g + u1.b < u0.r + u0.g + u0.b) {
        uvec4 tq = q0; q0 = q1; q1 = tq;
        uvec4 tu = u0; u0 = u1; u1 = tu;
    }
    g_out = uvec4(0u);
    put_bits(0u, 11u, 1090u);  // 4x4 grid, dual plane, 4 weight levels
    put_bits(13u, 4u, 12u);
    put_bits(62u, 2u, 3u);     // colour component selector: alpha (below the 64 weight bits)
    uint q[8] = uint[](q0.r, q1.r, q0.g, q1.g, q0.b, q1.b, q0.a, q1.a);
    put_endpoints(kE48, q, 8u);
    vec3 d = vec3(u1.rgb) - vec3(u0.rgb);
    float dd = dot(d, d);
    float da = float(u1.a) - float(u0.a);
    float err = 0.0;
    uint64_t ws = 0ul;  // planes interleaved: weight 2t is the RGB plane, 2t + 1 alpha
    for (uint t = 0u; t < 16u; ++t) {
        uint wq = dd > 0.0 ? w_quant(2u, dot(g_px[t].rgb - vec3(u0.rgb), d) / dd) : 0u;
        uint aq = da != 0.0 ? w_quant(2u, (g_px[t].a - float(u0.a)) / da) : 0u;
        ws |= uint64_t(wq | (aq << 2u)) << (4u * t);
        uint w = w_unq(2u, wq), wa = w_unq(2u, aq);
        vec4 r = vec4(lerp8(u0.r, u1.r, w), lerp8(u0.g, u1.g, w), lerp8(u0.b, u1.b, w), lerp8(u0.a, u1.a, wa));
        vec4 e = r - g_px[t];
        err += dot(e, e);
    }
    put_weights(ws);
    return err;
}

// Encodes g_tex[0..15].x (RGBA8) into one ASTC 4x4 block.
uvec4 astc_encode_block() {
    bool opaque = true, uniform_block = true;
    for (uint t = 0u; t < 16u; ++t) {
        uint c = g_tex[t].x;
        g_px[t] = vec4(float(c & 0xFFu), float((c >> 8u) & 0xFFu), float((c >> 16u) & 0xFFu), float(c >> 24u));
        opaque = opaque && (c >> 24u) == 255u;
        uniform_block = uniform_block && c == g_tex[0].x;
    }
    if (uniform_block) {  // void extent: no extent given, the colour as UNORM16
        uint c = g_tex[0].x;
        uint r = (c & 0xFFu) * 257u, g = ((c >> 8u) & 0xFFu) * 257u, b = ((c >> 16u) & 0xFFu) * 257u,
             a = (c >> 24u) * 257u;
        return uvec4(0xFFFFFDFCu, 0xFFFFFFFFu, r | (g << 16u), b | (a << 16u));
    }
    uvec4 best;
    float best_err = 1e30;
    const uint kCands = 3u;
    for (uint k = 0u; k < kCands; ++k) {
        float e;
        if (opaque) {
            e = k == 0u ? encode_single(3u, 4u, kE192) : k == 1u ? encode_single(3u, 3u, kE256)
                                                                  : encode_single(3u, 2u, kE256);
        } else {
            e = k == 0u ? encode_single(4u, 3u, kE192) : k == 1u ? encode_single(4u, 2u, kE256) : encode_dual();
        }
        if (e < best_err) { best_err = e; best = g_out; }
        if (best_err == 0.0) break;
    }
    return best;
}
