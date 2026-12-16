// CommonCrypto digests (libSystem's CC_MD4 / CC_MD5 / CC_SHA1 / CC_SHA224 / CC_SHA256 / CC_SHA384 / CC_SHA512, the
// one-shot forms and Init / Update / Final). Written here from the published algorithms (RFC 1320, RFC 1321,
// FIPS 180-4); tests: tests/test_commoncrypto. The context is the caller's CC_*_CTX: our state is kept inside it and
// fits the size Apple's header gives it (MD4 / MD5 92 bytes, SHA1 96, SHA256 104, SHA512 208).
//
// First needed by Control (0.1.67 log 174258: every one of them unresolved).

#include "darwin_commoncrypto.hpp"

#include <algorithm>
#include <cstring>

namespace machlator::darwin::cc {
namespace {

inline uint32_t rol32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
inline uint32_t ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
inline uint64_t ror64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }
inline uint32_t le32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24); }
inline uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
inline uint64_t be64(const uint8_t* p) { return (uint64_t(be32(p)) << 32) | be32(p + 4); }
inline void put_le32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
inline void put_be32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (24 - 8 * i)); }
inline void put_be64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = uint8_t(v >> (56 - 8 * i)); }

// --- MD4 / MD5 -------------------------------------------------------------------------------------------------------
struct Md {  // 88 bytes
    uint64_t total;
    uint32_t h[4];
    uint8_t buf[64];
};
static_assert(sizeof(Md) <= 92);

void md4_block(uint32_t* h, const uint8_t* p) {
    uint32_t x[16];
    for (int i = 0; i < 16; ++i) x[i] = le32(p + 4 * i);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    auto F = [](uint32_t x, uint32_t y, uint32_t z) { return (x & y) | (~x & z); };
    auto G = [](uint32_t x, uint32_t y, uint32_t z) { return (x & y) | (x & z) | (y & z); };
    auto H = [](uint32_t x, uint32_t y, uint32_t z) { return x ^ y ^ z; };
    static const int r1[4] = {3, 7, 11, 19}, r2[4] = {3, 5, 9, 13}, r3[4] = {3, 9, 11, 15};
    for (int i = 0; i < 16; ++i) {
        const uint32_t t = rol32(a + F(b, c, d) + x[i], r1[i % 4]);
        a = d; d = c; c = b; b = t;
    }
    static const int o2[16] = {0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15};
    for (int i = 0; i < 16; ++i) {
        const uint32_t t = rol32(a + G(b, c, d) + x[o2[i]] + 0x5A827999u, r2[i % 4]);
        a = d; d = c; c = b; b = t;
    }
    static const int o3[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    for (int i = 0; i < 16; ++i) {
        const uint32_t t = rol32(a + H(b, c, d) + x[o3[i]] + 0x6ED9EBA1u, r3[i % 4]);
        a = d; d = c; c = b; b = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
}

void md5_block(uint32_t* h, const uint8_t* p) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int S[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                              5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                              4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                              6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t m[16];
    for (int i = 0; i < 16; ++i) m[i] = le32(p + 4 * i);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    for (int i = 0; i < 64; ++i) {
        uint32_t f;
        int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; }
        else { f = c ^ (b | ~d); g = (7 * i) % 16; }
        const uint32_t t = d;
        d = c;
        c = b;
        b = b + rol32(a + f + K[i] + m[g], S[i]);
        a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
}

void md_init(Md* s) {
    s->total = 0;
    s->h[0] = 0x67452301; s->h[1] = 0xefcdab89; s->h[2] = 0x98badcfe; s->h[3] = 0x10325476;
}
template <void (*Block)(uint32_t*, const uint8_t*)>
void md_update(Md* s, const uint8_t* p, size_t n) {
    size_t used = s->total % 64;
    s->total += n;
    if (used) {
        const size_t take = std::min(n, 64 - used);
        std::memcpy(s->buf + used, p, take);
        p += take; n -= take; used += take;
        if (used < 64) return;
        Block(s->h, s->buf);
    }
    for (; n >= 64; p += 64, n -= 64) Block(s->h, p);
    std::memcpy(s->buf, p, n);
}
template <void (*Block)(uint32_t*, const uint8_t*)>
void md_final(Md* s, uint8_t* out) {
    const uint64_t bits = s->total * 8;
    static const uint8_t pad[64] = {0x80};
    const size_t used = s->total % 64;
    md_update<Block>(s, pad, used < 56 ? 56 - used : 120 - used);
    uint8_t len[8];
    for (int i = 0; i < 8; ++i) len[i] = uint8_t(bits >> (8 * i));
    md_update<Block>(s, len, 8);
    for (int i = 0; i < 4; ++i) put_le32(out + 4 * i, s->h[i]);
}

// --- SHA-1 -----------------------------------------------------------------------------------------------------------
struct Sha1 {  // 92 bytes
    uint64_t total;
    uint32_t h[5];
    uint8_t buf[64];
};
static_assert(sizeof(Sha1) <= 96);

void sha1_block(uint32_t* h, const uint8_t* p) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) w[i] = be32(p + 4 * i);
    for (int i = 16; i < 80; ++i) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        const uint32_t t = rol32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol32(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

// --- SHA-256 / SHA-224 -----------------------------------------------------------------------------------------------
struct Sha256 {  // 104 bytes: exactly CC_SHA256_CTX
    uint64_t total;
    uint32_t h[8];
    uint8_t buf[64];
};
static_assert(sizeof(Sha256) <= 104);

void sha256_block(uint32_t* h, const uint8_t* p) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = be32(p + 4 * i);
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = hh + S1 + ch + K[i] + w[i];
        const uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        const uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

// One update / final for the 64-byte-block, big-endian-length hashes (SHA-1, SHA-256).
template <typename S, void (*Block)(uint32_t*, const uint8_t*)>
void be_update(S* s, const uint8_t* p, size_t n) {
    size_t used = s->total % 64;
    s->total += n;
    if (used) {
        const size_t take = std::min(n, 64 - used);
        std::memcpy(s->buf + used, p, take);
        p += take; n -= take; used += take;
        if (used < 64) return;
        Block(s->h, s->buf);
    }
    for (; n >= 64; p += 64, n -= 64) Block(s->h, p);
    std::memcpy(s->buf, p, n);
}
template <typename S, void (*Block)(uint32_t*, const uint8_t*)>
void be_final(S* s, uint8_t* out, int words) {
    const uint64_t bits = s->total * 8;
    static const uint8_t pad[64] = {0x80};
    const size_t used = s->total % 64;
    be_update<S, Block>(s, pad, used < 56 ? 56 - used : 120 - used);
    uint8_t len[8];
    put_be64(len, bits);
    be_update<S, Block>(s, len, 8);
    for (int i = 0; i < words; ++i) put_be32(out + 4 * i, s->h[i]);
}

// --- SHA-512 / SHA-384 -----------------------------------------------------------------------------------------------
struct Sha512 {  // 200 bytes (CC_SHA512_CTX: 208)
    uint64_t total;
    uint64_t h[8];
    uint8_t buf[128];
};
static_assert(sizeof(Sha512) <= 208);

void sha512_block(uint64_t* h, const uint8_t* p) {
    static const uint64_t K[80] = {
        0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL,
        0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
        0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL, 0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
        0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
        0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL, 0x983e5152ee66dfabULL,
        0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
        0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL,
        0x53380d139d95b3dfULL, 0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
        0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
        0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL, 0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
        0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL,
        0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
        0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL, 0xca273eceea26619cULL,
        0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
        0x113f9804bef90daeULL, 0x1b710b35131c471bULL, 0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
        0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL};
    uint64_t w[80];
    for (int i = 0; i < 16; ++i) w[i] = be64(p + 8 * i);
    for (int i = 16; i < 80; ++i) {
        const uint64_t s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        const uint64_t s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 80; ++i) {
        const uint64_t S1 = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
        const uint64_t ch = (e & f) ^ (~e & g);
        const uint64_t t1 = hh + S1 + ch + K[i] + w[i];
        const uint64_t S0 = ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39);
        const uint64_t mj = (a & b) ^ (a & c) ^ (b & c);
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + S0 + mj;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void s512_update(Sha512* s, const uint8_t* p, size_t n) {
    size_t used = s->total % 128;
    s->total += n;
    if (used) {
        const size_t take = std::min(n, 128 - used);
        std::memcpy(s->buf + used, p, take);
        p += take; n -= take; used += take;
        if (used < 128) return;
        sha512_block(s->h, s->buf);
    }
    for (; n >= 128; p += 128, n -= 128) sha512_block(s->h, p);
    std::memcpy(s->buf, p, n);
}
void s512_final(Sha512* s, uint8_t* out, int words) {
    const uint64_t bits = s->total * 8;
    static const uint8_t pad[128] = {0x80};
    const size_t used = s->total % 128;
    s512_update(s, pad, used < 112 ? 112 - used : 240 - used);
    uint8_t len[16] = {};
    put_be64(len + 8, bits);  // a 128-bit length; inputs here stay below 2^64 bits
    s512_update(s, len, 16);
    for (int i = 0; i < words; ++i) put_be64(out + 8 * i, s->h[i]);
}

}  // namespace

// --- The C entry points ----------------------------------------------------------------------------------------------
int md4_init(void* c) { md_init(static_cast<Md*>(c)); return 1; }
int md4_update(void* c, const void* d, uint32_t n) { md_update<md4_block>(static_cast<Md*>(c), static_cast<const uint8_t*>(d), n); return 1; }
int md4_final(uint8_t* md, void* c) { md_final<md4_block>(static_cast<Md*>(c), md); return 1; }
uint8_t* md4(const void* d, uint32_t n, uint8_t* md) { Md s; md_init(&s); md_update<md4_block>(&s, static_cast<const uint8_t*>(d), n); md_final<md4_block>(&s, md); return md; }

int md5_init(void* c) { md_init(static_cast<Md*>(c)); return 1; }
int md5_update(void* c, const void* d, uint32_t n) { md_update<md5_block>(static_cast<Md*>(c), static_cast<const uint8_t*>(d), n); return 1; }
int md5_final(uint8_t* md, void* c) { md_final<md5_block>(static_cast<Md*>(c), md); return 1; }
uint8_t* md5(const void* d, uint32_t n, uint8_t* md) { Md s; md_init(&s); md_update<md5_block>(&s, static_cast<const uint8_t*>(d), n); md_final<md5_block>(&s, md); return md; }

int sha1_init(void* c) {
    auto* s = static_cast<Sha1*>(c);
    s->total = 0;
    static const uint32_t iv[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::memcpy(s->h, iv, sizeof(iv));
    return 1;
}
int sha1_update(void* c, const void* d, uint32_t n) { be_update<Sha1, sha1_block>(static_cast<Sha1*>(c), static_cast<const uint8_t*>(d), n); return 1; }
int sha1_final(uint8_t* md, void* c) { be_final<Sha1, sha1_block>(static_cast<Sha1*>(c), md, 5); return 1; }
uint8_t* sha1(const void* d, uint32_t n, uint8_t* md) { Sha1 s; sha1_init(&s); sha1_update(&s, d, n); sha1_final(md, &s); return md; }

int sha256_init(void* c) {
    auto* s = static_cast<Sha256*>(c);
    s->total = 0;
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::memcpy(s->h, iv, sizeof(iv));
    return 1;
}
int sha224_init(void* c) {
    auto* s = static_cast<Sha256*>(c);
    s->total = 0;
    static const uint32_t iv[8] = {0xc1059ed8, 0x367cd507, 0x3070dd17, 0xf70e5939, 0xffc00b31, 0x68581511, 0x64f98fa7, 0xbefa4fa4};
    std::memcpy(s->h, iv, sizeof(iv));
    return 1;
}
int sha256_update(void* c, const void* d, uint32_t n) { be_update<Sha256, sha256_block>(static_cast<Sha256*>(c), static_cast<const uint8_t*>(d), n); return 1; }
int sha256_final(uint8_t* md, void* c) { be_final<Sha256, sha256_block>(static_cast<Sha256*>(c), md, 8); return 1; }
int sha224_final(uint8_t* md, void* c) { be_final<Sha256, sha256_block>(static_cast<Sha256*>(c), md, 7); return 1; }
uint8_t* sha256(const void* d, uint32_t n, uint8_t* md) { Sha256 s; sha256_init(&s); sha256_update(&s, d, n); sha256_final(md, &s); return md; }
uint8_t* sha224(const void* d, uint32_t n, uint8_t* md) { Sha256 s; sha224_init(&s); sha256_update(&s, d, n); sha224_final(md, &s); return md; }

int sha512_init(void* c) {
    auto* s = static_cast<Sha512*>(c);
    s->total = 0;
    static const uint64_t iv[8] = {0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
                                   0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};
    std::memcpy(s->h, iv, sizeof(iv));
    return 1;
}
int sha384_init(void* c) {
    auto* s = static_cast<Sha512*>(c);
    s->total = 0;
    static const uint64_t iv[8] = {0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
                                   0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL, 0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL};
    std::memcpy(s->h, iv, sizeof(iv));
    return 1;
}
int sha512_update(void* c, const void* d, uint32_t n) { s512_update(static_cast<Sha512*>(c), static_cast<const uint8_t*>(d), n); return 1; }
int sha512_final(uint8_t* md, void* c) { s512_final(static_cast<Sha512*>(c), md, 8); return 1; }
int sha384_final(uint8_t* md, void* c) { s512_final(static_cast<Sha512*>(c), md, 6); return 1; }
uint8_t* sha512(const void* d, uint32_t n, uint8_t* md) { Sha512 s; sha512_init(&s); sha512_update(&s, d, n); sha512_final(md, &s); return md; }
uint8_t* sha384(const void* d, uint32_t n, uint8_t* md) { Sha512 s; sha384_init(&s); sha512_update(&s, d, n); sha384_final(md, &s); return md; }

}  // namespace machlator::darwin::cc
