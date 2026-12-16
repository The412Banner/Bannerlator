#pragma once

#include <cstdint>

// CommonCrypto digests with libSystem's C signatures (darwin_commoncrypto.cpp). Init / Update / Final take the
// caller's CC_*_CTX and return 1; the one-shot forms return `md`.
namespace machlator::darwin::cc {

int md4_init(void* c);
int md4_update(void* c, const void* d, uint32_t n);
int md4_final(uint8_t* md, void* c);
uint8_t* md4(const void* d, uint32_t n, uint8_t* md);
int md5_init(void* c);
int md5_update(void* c, const void* d, uint32_t n);
int md5_final(uint8_t* md, void* c);
uint8_t* md5(const void* d, uint32_t n, uint8_t* md);
int sha1_init(void* c);
int sha1_update(void* c, const void* d, uint32_t n);
int sha1_final(uint8_t* md, void* c);
uint8_t* sha1(const void* d, uint32_t n, uint8_t* md);
int sha224_init(void* c);
int sha224_final(uint8_t* md, void* c);
uint8_t* sha224(const void* d, uint32_t n, uint8_t* md);
int sha256_init(void* c);
int sha256_update(void* c, const void* d, uint32_t n);
int sha256_final(uint8_t* md, void* c);
uint8_t* sha256(const void* d, uint32_t n, uint8_t* md);
int sha384_init(void* c);
int sha384_final(uint8_t* md, void* c);
uint8_t* sha384(const void* d, uint32_t n, uint8_t* md);
int sha512_init(void* c);
int sha512_update(void* c, const void* d, uint32_t n);
int sha512_final(uint8_t* md, void* c);
uint8_t* sha512(const void* d, uint32_t n, uint8_t* md);

}  // namespace machlator::darwin::cc
