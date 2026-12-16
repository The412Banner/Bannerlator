#include "net_crypto.hpp"

#include <stdlib.h>

#include <cstring>

#include "../darwin/darwin_commoncrypto.hpp"

namespace machlator::vfs {

namespace cc = machlator::darwin::cc;

Sha256::Sha256() { cc::sha256_init(ctx_); }

void Sha256::update(const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    while (n > 0) {
        const uint32_t take = n > (1u << 30) ? (1u << 30) : static_cast<uint32_t>(n);
        cc::sha256_update(ctx_, p, take);
        p += take;
        n -= take;
    }
}

void Sha256::final(uint8_t out[32]) { cc::sha256_final(out, ctx_); }

HmacSha256::HmacSha256(const uint8_t* key, size_t key_len) {
    uint8_t k[64] = {};
    if (key_len > 64) {
        sha256(key, key_len, k);
    } else if (key_len > 0) {
        std::memcpy(k, key, key_len);
    }
    uint8_t ipad[64];
    for (int i = 0; i < 64; ++i) {
        ipad[i] = static_cast<uint8_t>(k[i] ^ 0x36);
        opad_[i] = static_cast<uint8_t>(k[i] ^ 0x5c);
    }
    inner_.update(ipad, 64);
}

void HmacSha256::final(uint8_t out[32]) {
    uint8_t ih[32];
    inner_.final(ih);
    Sha256 outer;
    outer.update(opad_, 64);
    outer.update(ih, 32);
    outer.final(out);
}

void hmac_sha256(const uint8_t* key, size_t key_len, const void* data, size_t n, uint8_t out[32]) {
    HmacSha256 h(key, key_len);
    h.update(data, n);
    h.final(out);
}

void sha256(const void* data, size_t n, uint8_t out[32]) {
    Sha256 s;
    s.update(data, n);
    s.final(out);
}

bool equal_ct(const uint8_t* a, const uint8_t* b, size_t n) {
    uint8_t d = 0;
    for (size_t i = 0; i < n; ++i) d |= static_cast<uint8_t>(a[i] ^ b[i]);
    return d == 0;
}

void random_bytes(void* out, size_t n) { arc4random_buf(out, n); }

std::string to_hex(const uint8_t* p, size_t n) {
    static const char* kDigits = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        s.push_back(kDigits[p[i] >> 4]);
        s.push_back(kDigits[p[i] & 15]);
    }
    return s;
}

bool from_hex(const std::string& s, std::vector<uint8_t>& out) {
    if (s.size() % 2) return false;
    out.clear();
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < s.size(); i += 2) {
        const int hi = nib(s[i]), lo = nib(s[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<uint8_t>(hi << 4 | lo));
    }
    return true;
}

// --- 2048-bit Diffie-Hellman (Montgomery arithmetic, 32 limbs of 64 bits, least significant limb first) ------------
namespace {

constexpr int kLimbs = 32;
using Limbs = uint64_t[kLimbs];
using u128 = unsigned __int128;

// RFC 3526 group 14 prime (checked to be a safe prime by tests/test_nethost against tools/machlator_host.py's copy).
constexpr const char* kPrimeHex =
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A08798E3404DD"
    "EF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7ED"
    "EE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF0598DA48361C55D39A69163FA8FD24CF5F"
    "83655D23DCA3AD961C62F356208552BB9ED529077096966D670C354E4ABC9804F1746C08CA18217C32905E462E36CE3B"
    "E39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF6955817183995497CEA956AE515D2261898FA0510"
    "15728E5A8AACAA68FFFFFFFFFFFFFFFF";

void from_be(const uint8_t* be, uint64_t* out) {
    for (int i = 0; i < kLimbs; ++i) {
        uint64_t v = 0;
        const uint8_t* p = be + (kLimbs - 1 - i) * 8;
        for (int k = 0; k < 8; ++k) v = v << 8 | p[k];
        out[i] = v;
    }
}

void to_be(const uint64_t* in, uint8_t* be) {
    for (int i = 0; i < kLimbs; ++i) {
        uint8_t* p = be + (kLimbs - 1 - i) * 8;
        for (int k = 0; k < 8; ++k) p[k] = static_cast<uint8_t>(in[i] >> (56 - 8 * k));
    }
}

int cmp(const uint64_t* a, const uint64_t* b) {
    for (int i = kLimbs - 1; i >= 0; --i) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

// a -= b; returns the borrow.
uint64_t sub_in(uint64_t* a, const uint64_t* b) {
    uint64_t borrow = 0;
    for (int i = 0; i < kLimbs; ++i) {
        const u128 d = static_cast<u128>(a[i]) - b[i] - borrow;
        a[i] = static_cast<uint64_t>(d);
        borrow = static_cast<uint64_t>(d >> 64) ? 1 : 0;
    }
    return borrow;
}

struct Group {
    Limbs p;
    Limbs r2;      // R^2 mod p, R = 2^2048
    uint64_t n0;   // -p^-1 mod 2^64

    Group() {
        uint8_t be[kDhBytes];
        for (size_t i = 0; i < kDhBytes; ++i) {
            auto nib = [](char c) { return c <= '9' ? c - '0' : c - 'A' + 10; };
            be[i] = static_cast<uint8_t>(nib(kPrimeHex[2 * i]) << 4 | nib(kPrimeHex[2 * i + 1]));
        }
        from_be(be, p);
        uint64_t inv = p[0];  // correct to 3 bits for an odd p; each step doubles that
        for (int i = 0; i < 5; ++i) inv *= 2 - p[0] * inv;
        n0 = ~inv + 1;
        // R^2 mod p by doubling 1 4096 times.
        std::memset(r2, 0, sizeof(r2));
        r2[0] = 1;
        for (int k = 0; k < 2 * 64 * kLimbs; ++k) {
            uint64_t carry = 0;
            for (int i = 0; i < kLimbs; ++i) {
                const uint64_t v = r2[i];
                r2[i] = v << 1 | carry;
                carry = v >> 63;
            }
            if (carry || cmp(r2, p) >= 0) sub_in(r2, p);
        }
    }

    // out = a * b * R^-1 mod p (CIOS). a, b < p.
    void mul(const uint64_t* a, const uint64_t* b, uint64_t* out) const {
        uint64_t t[kLimbs + 2] = {};
        for (int i = 0; i < kLimbs; ++i) {
            uint64_t c = 0;
            for (int j = 0; j < kLimbs; ++j) {
                const u128 s = static_cast<u128>(a[j]) * b[i] + t[j] + c;
                t[j] = static_cast<uint64_t>(s);
                c = static_cast<uint64_t>(s >> 64);
            }
            u128 s = static_cast<u128>(t[kLimbs]) + c;
            t[kLimbs] = static_cast<uint64_t>(s);
            t[kLimbs + 1] = static_cast<uint64_t>(s >> 64);
            const uint64_t m = t[0] * n0;
            s = static_cast<u128>(m) * p[0] + t[0];
            c = static_cast<uint64_t>(s >> 64);
            for (int j = 1; j < kLimbs; ++j) {
                s = static_cast<u128>(m) * p[j] + t[j] + c;
                t[j - 1] = static_cast<uint64_t>(s);
                c = static_cast<uint64_t>(s >> 64);
            }
            s = static_cast<u128>(t[kLimbs]) + c;
            t[kLimbs - 1] = static_cast<uint64_t>(s);
            t[kLimbs] = t[kLimbs + 1] + static_cast<uint64_t>(s >> 64);
        }
        std::memcpy(out, t, sizeof(Limbs));
        if (t[kLimbs] != 0 || cmp(out, p) >= 0) sub_in(out, p);
    }

    // base^exp mod p; exp big-endian bytes.
    void pow(const uint64_t* base, const uint8_t* exp, size_t exp_len, uint64_t* out) const {
        Limbs one = {}, xb, acc;
        one[0] = 1;
        mul(base, r2, xb);
        mul(one, r2, acc);
        for (size_t i = 0; i < exp_len; ++i) {
            for (int bit = 7; bit >= 0; --bit) {
                mul(acc, acc, acc);
                if ((exp[i] >> bit) & 1) mul(acc, xb, acc);
            }
        }
        mul(acc, one, out);
    }
};

const Group& group() {
    static const Group g;
    return g;
}

}  // namespace

void dh_keypair(std::vector<uint8_t>& priv, std::vector<uint8_t>& pub) {
    priv.assign(32, 0);
    random_bytes(priv.data(), priv.size());
    priv[0] |= 0x80;
    Limbs g = {}, r;
    g[0] = 2;
    group().pow(g, priv.data(), priv.size(), r);
    pub.assign(kDhBytes, 0);
    to_be(r, pub.data());
}

bool dh_shared(const std::vector<uint8_t>& priv, const std::vector<uint8_t>& peer, std::vector<uint8_t>& shared) {
    if (peer.size() != kDhBytes || priv.empty()) return false;
    const Group& gr = group();
    Limbs y, two = {}, pm2, r;
    from_be(peer.data(), y);
    two[0] = 2;
    std::memcpy(pm2, gr.p, sizeof(Limbs));
    sub_in(pm2, two);  // p - 2
    if (cmp(y, two) < 0 || cmp(y, pm2) > 0) return false;
    gr.pow(y, priv.data(), priv.size(), r);
    shared.assign(kDhBytes, 0);
    to_be(r, shared.data());
    return true;
}

}  // namespace machlator::vfs
