#pragma once

// Cryptography of the PC link (net_client.cpp; the PC side is tools/machlator_host.py): SHA-256 / HMAC-SHA256 on the
// runtime's own SHA-256 (darwin_commoncrypto.cpp) and the Diffie-Hellman exchange of the pairing in RFC 3526 group 14
// (2048-bit MODP, generator 2) with a 256-bit private exponent.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace machlator::vfs {

class Sha256 {
public:
    Sha256();
    void update(const void* data, size_t n);
    void final(uint8_t out[32]);

private:
    alignas(8) uint8_t ctx_[112];
};

class HmacSha256 {
public:
    HmacSha256(const uint8_t* key, size_t key_len);
    void update(const void* data, size_t n) { inner_.update(data, n); }
    void final(uint8_t out[32]);

private:
    Sha256 inner_;
    uint8_t opad_[64];
};

void hmac_sha256(const uint8_t* key, size_t key_len, const void* data, size_t n, uint8_t out[32]);
void sha256(const void* data, size_t n, uint8_t out[32]);
bool equal_ct(const uint8_t* a, const uint8_t* b, size_t n);
void random_bytes(void* out, size_t n);

std::string to_hex(const uint8_t* p, size_t n);
bool from_hex(const std::string& s, std::vector<uint8_t>& out);

constexpr size_t kDhBytes = 256;

// A fresh private exponent (32 bytes) and the public value g^x mod p (256 bytes, big-endian).
void dh_keypair(std::vector<uint8_t>& priv, std::vector<uint8_t>& pub);
// peer^priv mod p into `shared` (256 bytes); false when the peer's value is not in 2..p-2.
bool dh_shared(const std::vector<uint8_t>& priv, const std::vector<uint8_t>& peer, std::vector<uint8_t>& shared);

}  // namespace machlator::vfs
