#include "code_signature.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string_view>

#include "../darwin/darwin_commoncrypto.hpp"

namespace machlator::frameworks::codesign {
namespace {

using Bytes = std::vector<uint8_t>;

struct FileCloser {
    void operator()(std::FILE* f) const { std::fclose(f); }
};
using File = std::unique_ptr<std::FILE, FileCloser>;

bool read_at(std::FILE* f, uint64_t offset, void* to, size_t n) {
    return ::fseeko(f, static_cast<off_t>(offset), SEEK_SET) == 0 && std::fread(to, 1, n, f) == n;
}
bool read_file(const std::string& path, Bytes* out) {
    File f(std::fopen(path.c_str(), "rb"));
    if (!f) return false;
    out->clear();
    uint8_t buf[65536];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f.get())) > 0) out->insert(out->end(), buf, buf + n);
    return std::ferror(f.get()) == 0;
}
bool exists(const std::string& path) { return File(std::fopen(path.c_str(), "rb")) != nullptr; }

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint64_t be64(const uint8_t* p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }
uint32_t le32(const uint8_t* p) { return uint32_t(p[3]) << 24 | uint32_t(p[2]) << 16 | uint32_t(p[1]) << 8 | p[0]; }

// The digest a code directory uses, over a buffer that may be larger than one call of the hash takes.
class Hasher {
public:
    explicit Hasher(int type) : type_(type) {
        if (type_ == 1) darwin::cc::sha1_init(ctx_);
        else if (type_ == 4) darwin::cc::sha384_init(ctx_);
        else darwin::cc::sha256_init(ctx_);
    }
    void update(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        while (n > 0) {
            const auto part = static_cast<uint32_t>(std::min<size_t>(n, 1u << 30));
            if (type_ == 1) darwin::cc::sha1_update(ctx_, b, part);
            else if (type_ == 4) darwin::cc::sha512_update(ctx_, b, part);
            else darwin::cc::sha256_update(ctx_, b, part);
            b += part;
            n -= part;
        }
    }
    Bytes finish() {
        Bytes out(64);
        if (type_ == 1) darwin::cc::sha1_final(out.data(), ctx_), out.resize(20);
        else if (type_ == 4) darwin::cc::sha384_final(out.data(), ctx_), out.resize(48);
        else darwin::cc::sha256_final(out.data(), ctx_), out.resize(type_ == 3 ? 20 : 32);
        return out;
    }

private:
    int type_;
    alignas(16) uint8_t ctx_[512] = {};
};
Bytes digest(int type, const void* p, size_t n) {
    Hasher h(type);
    h.update(p, n);
    return h.finish();
}
bool known_hash(int type, size_t size) {
    return (type == 1 && size == 20) || (type == 2 && size == 32) || (type == 3 && size == 20) || (type == 4 && size == 48);
}

// =====================================================================================================================
// The Mach-O file
// =====================================================================================================================
bool parse_directory(const uint8_t* p, size_t n, CodeDirectory* d) {
    if (n < 44 || be32(p) != 0xfade0c02u || be32(p + 4) > n) return false;
    n = be32(p + 4);
    if (n < 44) return false;
    const uint32_t version = be32(p + 8);
    d->bytes.assign(p, p + n);
    d->hash_offset = be32(p + 16);
    d->special_slots = be32(p + 24);
    d->code_slots = be32(p + 28);
    d->code_limit = be32(p + 32);
    d->hash_size = p[36];
    d->hash_type = p[37];
    d->page_shift = p[39];
    const auto text = [&](uint32_t at) -> std::string {
        if (at == 0 || at >= n) return {};
        const void* end = std::memchr(p + at, 0, n - at);
        return end ? std::string(reinterpret_cast<const char*>(p + at)) : std::string();
    };
    d->identifier = text(be32(p + 20));
    if (version >= 0x20200 && n >= 52) d->team = text(be32(p + 48));
    if (version >= 0x20300 && n >= 64 && be64(p + 56) != 0) d->code_limit = be64(p + 56);
    return known_hash(d->hash_type, d->hash_size) && d->page_shift < 32 && d->hash_offset <= n &&
           uint64_t(d->special_slots) * d->hash_size <= d->hash_offset &&
           uint64_t(d->code_slots) * d->hash_size <= n - d->hash_offset;
}

// Where the arm64 program starts in the file.
bool find_slice(std::FILE* f, uint64_t* slice) {
    uint8_t h[8];
    if (!read_at(f, 0, h, 8)) return false;
    *slice = 0;
    if (le32(h) == 0xfeedfacfu) return true;
    const bool wide = be32(h) == 0xcafebabfu;
    if (be32(h) != 0xcafebabeu && !wide) return false;
    const uint32_t count = std::min<uint32_t>(be32(h + 4), 32);
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t a[32] = {};
        const size_t size = wide ? 32 : 20;
        if (!read_at(f, 8 + uint64_t(i) * size, a, size)) return false;
        if (be32(a) == 0x0100000cu) {  // CPU_TYPE_ARM64
            *slice = wide ? be64(a + 8) : be32(a + 8);
            uint8_t m[4];
            return read_at(f, *slice, m, 4) && le32(m) == 0xfeedfacfu;
        }
    }
    return false;
}

bool read_signature(const std::string& program, Code* out, std::string* why) {
    File f(std::fopen(program.c_str(), "rb"));
    if (!f) return *why = "cannot open " + program, false;
    if (!find_slice(f.get(), &out->slice)) return *why = program + " holds no arm64 Mach-O program", false;
    uint8_t h[32];
    if (!read_at(f.get(), out->slice, h, 32)) return *why = "cut short", false;
    const uint32_t count = le32(h + 16), size = le32(h + 20);
    if (size > (16u << 20)) return *why = "damaged header", false;
    Bytes cmds(size);
    if (size && !read_at(f.get(), out->slice + 32, cmds.data(), size)) return *why = "cut short", false;
    uint32_t sig_at = 0, sig_size = 0;
    for (size_t at = 0, i = 0; i < count && at + 8 <= cmds.size(); ++i) {
        const uint32_t cmd = le32(&cmds[at]), len = le32(&cmds[at + 4]);
        if (len < 8 || at + len > cmds.size()) break;
        if (cmd == 0x1d && len >= 16) {  // LC_CODE_SIGNATURE
            sig_at = le32(&cmds[at + 8]);
            sig_size = le32(&cmds[at + 12]);
        }
        at += len;
    }
    if (!sig_at || sig_size < 12 || sig_size > (256u << 20)) return *why = program + " is not signed", false;
    Bytes sig(sig_size);
    if (!read_at(f.get(), out->slice + sig_at, sig.data(), sig.size())) return *why = "cut short", false;
    if (be32(sig.data()) != 0xfade0cc0u) return *why = "its signature has an unknown form", false;
    const uint32_t blobs = be32(&sig[8]);
    std::map<uint32_t, CodeDirectory> found;  // the main one is slot 0, others 0x1000 and up
    for (uint32_t i = 0; i < blobs && 12 + (size_t(i) + 1) * 8 <= sig.size(); ++i) {
        const uint32_t type = be32(&sig[12 + size_t(i) * 8]), at = be32(&sig[16 + size_t(i) * 8]);
        if (at + 8ull > sig.size()) return *why = "damaged signature", false;
        const uint32_t len = be32(&sig[at + 4]);
        if (len < 8 || len > sig.size() - at) return *why = "damaged signature", false;
        if (type == 0 || (type >= 0x1000 && type < 0x1005)) {
            CodeDirectory d;
            if (!parse_directory(&sig[at], len, &d)) return *why = "damaged code directory", false;
            found.emplace(type, std::move(d));
        } else if (type == 0x10000 && be32(&sig[at]) == 0xfade0b01u) {
            out->cms.assign(sig.begin() + at + 8, sig.begin() + at + len);
        }
    }
    if (found.empty() || found.begin()->first != 0) return *why = "the signature has no code directory", false;
    for (auto& [type, d] : found) out->directories.push_back(std::move(d));
    return true;
}

// =====================================================================================================================
// DER / BER
// =====================================================================================================================
struct Der {
    uint8_t tag = 0;
    const uint8_t* start = nullptr;  // of the tag
    const uint8_t* data = nullptr;
    size_t size = 0;                 // of the contents
    const uint8_t* next = nullptr;   // what follows
    bool ok() const { return data != nullptr; }
    Bytes contents() const { return Bytes(data, data + size); }
    Bytes whole() const { return Bytes(start, next); }
};
Der der_read(const uint8_t* p, const uint8_t* end, int depth = 0) {
    Der d;
    if (depth > 32 || end - p < 2) return d;
    d.start = p;
    d.tag = *p++;
    if ((d.tag & 31) == 31) return d;  // long tags are not used here
    const uint8_t l = *p++;
    if (l == 0x80) {  // indefinite: elements up to 00 00
        const uint8_t* q = p;
        while (end - q >= 2 && !(q[0] == 0 && q[1] == 0)) {
            const Der inner = der_read(q, end, depth + 1);
            if (!inner.ok()) return d;
            q = inner.next;
        }
        if (end - q < 2) return d;
        d.data = p;
        d.size = static_cast<size_t>(q - p);
        d.next = q + 2;
        return d;
    }
    size_t n = l;
    if (l > 0x80) {
        const int bytes = l & 0x7f;
        if (bytes > 4 || end - p < bytes) return d;
        n = 0;
        for (int i = 0; i < bytes; ++i) n = n << 8 | *p++;
    }
    if (n > static_cast<size_t>(end - p)) return d;
    d.data = p;
    d.size = n;
    d.next = p + n;
    return d;
}
std::vector<Der> der_children(const Der& d) {
    std::vector<Der> out;
    const uint8_t* p = d.data;
    const uint8_t* end = p ? p + d.size : nullptr;
    while (p && p < end) {
        const Der c = der_read(p, end);
        if (!c.ok()) break;
        out.push_back(c);
        p = c.next;
    }
    return out;
}
bool der_is(const Der& d, std::string_view contents) {
    return d.ok() && d.size == contents.size() && std::memcmp(d.data, contents.data(), d.size) == 0;
}
bool der_equal(const Der& a, const Der& b) {
    return a.ok() && b.ok() && a.tag == b.tag && a.size == b.size && std::memcmp(a.data, b.data, a.size) == 0;
}
using namespace std::string_view_literals;
constexpr std::string_view kOidSignedData = "\x2a\x86\x48\x86\xf7\x0d\x01\x07\x02"sv, kOidMessageDigest = "\x2a\x86\x48\x86\xf7\x0d\x01\x09\x04"sv,
                           kOidRsa = "\x2a\x86\x48\x86\xf7\x0d\x01\x01\x01"sv, kOidSha1Rsa = "\x2a\x86\x48\x86\xf7\x0d\x01\x01\x05"sv,
                           kOidSha256Rsa = "\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0b"sv, kOidSha384Rsa = "\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0c"sv,
                           kOidSha1 = "\x2b\x0e\x03\x02\x1a"sv, kOidSha256 = "\x60\x86\x48\x01\x65\x03\x04\x02\x01"sv,
                           kOidSha384 = "\x60\x86\x48\x01\x65\x03\x04\x02\x02"sv, kOidUnit = "\x55\x04\x0b"sv;

// An AlgorithmIdentifier's digest as a code directory's hash type; 0: not one of these.
int digest_of(const Der& algorithm) {
    const auto parts = der_children(algorithm);
    if (parts.empty()) return 0;
    if (der_is(parts[0], kOidSha1) || der_is(parts[0], kOidSha1Rsa)) return 1;
    if (der_is(parts[0], kOidSha256) || der_is(parts[0], kOidSha256Rsa)) return 2;
    if (der_is(parts[0], kOidSha384) || der_is(parts[0], kOidSha384Rsa)) return 4;
    return 0;
}

struct Certificate {
    Bytes der;      // owns what the rest points into
    Der tbs, serial, issuer, subject, signature_algorithm, signature;
    Bytes modulus, exponent;
    std::string unit;  // the organisational unit: Apple puts the team there
};
std::unique_ptr<Certificate> read_certificate(const Bytes& der) {
    auto c = std::make_unique<Certificate>();
    c->der = der;
    const Der top = der_read(c->der.data(), c->der.data() + c->der.size());
    const auto parts = der_children(top);
    if (parts.size() < 3) return nullptr;
    c->tbs = parts[0];
    c->signature_algorithm = parts[1];
    c->signature = parts[2];
    auto f = der_children(c->tbs);
    if (!f.empty() && f[0].tag == 0xa0) f.erase(f.begin());  // the version
    if (f.size() < 6) return nullptr;
    c->serial = f[0];
    c->issuer = f[2];
    c->subject = f[4];
    for (const Der& set : der_children(c->subject)) {
        for (const Der& pair : der_children(set)) {
            const auto kv = der_children(pair);
            if (kv.size() == 2 && der_is(kv[0], kOidUnit)) c->unit.assign(reinterpret_cast<const char*>(kv[1].data), kv[1].size);
        }
    }
    const auto key = der_children(f[5]);
    if (key.size() == 2 && key[1].tag == 0x03 && key[1].size > 1) {
        const auto alg = der_children(key[0]);
        if (!alg.empty() && der_is(alg[0], kOidRsa)) {
            const auto numbers = der_children(der_read(key[1].data + 1, key[1].data + key[1].size));
            if (numbers.size() == 2) c->modulus = numbers[0].contents(), c->exponent = numbers[1].contents();
        }
    }
    return c;
}

// =====================================================================================================================
// RSA: signature ^ exponent mod modulus, the exponent small as all in use are
// =====================================================================================================================
class Montgomery {
public:
    explicit Montgomery(const Bytes& modulus) {
        n_ = limbs(modulus, (modulus.size() + 3) / 4);
        while (n_.size() > 1 && n_.back() == 0) n_.pop_back();
        uint32_t inv = 1;  // -n^-1 mod 2^32 by Newton's steps
        for (int i = 0; i < 5; ++i) inv *= 2 - n_[0] * inv;
        n0_ = ~inv + 1;
    }
    size_t size() const { return n_.size(); }
    static std::vector<uint32_t> limbs(const Bytes& b, size_t count) {
        std::vector<uint32_t> out(count, 0);
        for (size_t i = 0; i < b.size(); ++i) {
            const size_t k = b.size() - 1 - i;  // from the least significant byte
            if (i / 4 < count) out[i / 4] |= uint32_t(b[k]) << (i % 4 * 8);
        }
        return out;
    }
    bool below(const std::vector<uint32_t>& a) const {
        for (size_t i = n_.size(); i-- > 0;) {
            if (a[i] != n_[i]) return a[i] < n_[i];
        }
        return false;
    }
    // a * b / 2^(32 * size) mod n
    std::vector<uint32_t> multiply(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) const {
        const size_t k = n_.size();
        std::vector<uint32_t> t(k + 2, 0);
        for (size_t i = 0; i < k; ++i) {
            uint64_t carry = 0;
            for (size_t j = 0; j < k; ++j) {
                carry += uint64_t(a[j]) * b[i] + t[j];
                t[j] = static_cast<uint32_t>(carry);
                carry >>= 32;
            }
            carry += t[k];
            t[k] = static_cast<uint32_t>(carry);
            t[k + 1] = static_cast<uint32_t>(carry >> 32);
            const uint32_t m = t[0] * n0_;
            carry = (uint64_t(m) * n_[0] + t[0]) >> 32;
            for (size_t j = 1; j < k; ++j) {
                carry += uint64_t(m) * n_[j] + t[j];
                t[j - 1] = static_cast<uint32_t>(carry);
                carry >>= 32;
            }
            carry += t[k];
            t[k - 1] = static_cast<uint32_t>(carry);
            t[k] = t[k + 1] + static_cast<uint32_t>(carry >> 32);
        }
        const bool over = t[k] != 0;
        t.resize(k);
        if (over || !below(t)) subtract(t);
        return t;
    }
    // 2^(64 * size) mod n: takes a number into the form multiply() works in.
    std::vector<uint32_t> r_squared() const {
        std::vector<uint32_t> v(n_.size(), 0);
        v[0] = 1;
        for (size_t i = 0; i < n_.size() * 64; ++i) {
            uint32_t carry = 0;
            for (uint32_t& w : v) {
                const uint32_t top = w >> 31;
                w = w << 1 | carry;
                carry = top;
            }
            if (carry || !below(v)) subtract(v);
        }
        return v;
    }

private:
    void subtract(std::vector<uint32_t>& a) const {
        uint64_t borrow = 0;
        for (size_t i = 0; i < n_.size(); ++i) {
            const uint64_t d = uint64_t(a[i]) - n_[i] - borrow;
            a[i] = static_cast<uint32_t>(d);
            borrow = d >> 63;
        }
    }
    std::vector<uint32_t> n_;
    uint32_t n0_ = 0;
};

}  // namespace

bool rsa_verify(const Bytes& modulus_in, const Bytes& exponent, const Bytes& signature, int hash_type, const Bytes& digest) {
    Bytes modulus = modulus_in;
    while (!modulus.empty() && modulus[0] == 0) modulus.erase(modulus.begin());
    uint64_t e = 0;
    if (exponent.size() > 5) return false;
    for (const uint8_t b : exponent) e = e << 8 | b;
    if (modulus.size() < 128 || modulus.size() > 1024 || !(modulus.back() & 1) || e < 3 || !(e & 1)) return false;
    if (signature.size() != modulus.size()) return false;
    const Montgomery m(modulus);
    std::vector<uint32_t> s = Montgomery::limbs(signature, m.size());
    if (!m.below(s)) return false;
    const std::vector<uint32_t> base = m.multiply(s, m.r_squared());
    std::vector<uint32_t> v = base;
    int top = 63;
    while (!(e >> top & 1)) --top;
    for (int i = top - 1; i >= 0; --i) {
        v = m.multiply(v, v);
        if (e >> i & 1) v = m.multiply(v, base);
    }
    std::vector<uint32_t> one(m.size(), 0);
    one[0] = 1;
    v = m.multiply(v, one);
    Bytes em(modulus.size());
    for (size_t i = 0; i < em.size(); ++i) em[em.size() - 1 - i] = static_cast<uint8_t>(v[i / 4] >> (i % 4 * 8));
    // 00 01 FF ... FF 00 <DigestInfo>
    std::string_view prefix;
    if (hash_type == 1) prefix = "\x30\x21\x30\x09\x06\x05\x2b\x0e\x03\x02\x1a\x05\x00\x04\x14"sv;
    else if (hash_type == 2) prefix = "\x30\x31\x30\x0d\x06\x09\x60\x86\x48\x01\x65\x03\x04\x02\x01\x05\x00\x04\x20"sv;
    else if (hash_type == 4) prefix = "\x30\x41\x30\x0d\x06\x09\x60\x86\x48\x01\x65\x03\x04\x02\x02\x05\x00\x04\x30"sv;
    else return false;
    const size_t tail = prefix.size() + digest.size();
    if (em.size() < tail + 11) return false;
    Bytes want(em.size(), 0xff);
    want[0] = 0;
    want[1] = 1;
    want[em.size() - tail - 1] = 0;
    std::copy(prefix.begin(), prefix.end(), want.end() - static_cast<ptrdiff_t>(tail));
    std::copy(digest.begin(), digest.end(), want.end() - static_cast<ptrdiff_t>(digest.size()));
    return em == want;
}

namespace {
bool signed_by(const Certificate& signer, const Der& algorithm, const Bytes& data, Bytes signature) {
    const int type = digest_of(algorithm);
    return type && rsa_verify(signer.modulus, signer.exponent, signature, type, digest(type, data.data(), data.size()));
}

struct Cms {
    Bytes bytes;  // owns
    std::vector<Der> certificates;
    Der issuer, serial, attributes, signature;
    int digest_type = 0;
};
bool read_cms(const Bytes& bytes, Cms* out) {
    out->bytes = bytes;
    const auto info = der_children(der_read(out->bytes.data(), out->bytes.data() + out->bytes.size()));
    if (info.size() < 2 || !der_is(info[0], kOidSignedData)) return false;
    const auto wrapped = der_children(info[1]);
    if (wrapped.empty()) return false;
    Der signers;
    for (const Der& d : der_children(wrapped[0])) {
        if (d.tag == 0xa0) out->certificates = der_children(d);
        if (d.tag == 0x31) signers = d;  // the last SET; the first one lists the digests
    }
    const auto list = der_children(signers);
    if (list.size() != 1) return false;
    const auto f = der_children(list[0]);
    if (f.size() < 6 || f[3].tag != 0xa0) return false;
    const auto who = der_children(f[1]);
    if (who.size() != 2) return false;
    out->issuer = who[0];
    out->serial = who[1];
    out->digest_type = digest_of(f[2]);
    out->attributes = f[3];
    out->signature = f[5];
    return out->digest_type != 0;
}

// The certificate that made the signature, after checking that signature over the main code directory.
std::unique_ptr<Certificate> check_cms(const Code& code, std::string* why) {
    if (code.cms.empty()) return *why = "signed without a certificate", nullptr;
    Cms cms;
    if (!read_cms(code.cms, &cms)) return *why = "the signature has an unknown form", nullptr;
    std::unique_ptr<Certificate> leaf;
    for (const Der& c : cms.certificates) {
        auto cert = read_certificate(c.whole());
        if (cert && der_equal(cert->issuer, cms.issuer) && der_equal(cert->serial, cms.serial)) leaf = std::move(cert);
    }
    if (!leaf) return *why = "the signature does not hold its certificate", nullptr;
    bool same = false;
    for (const Der& a : der_children(cms.attributes)) {
        const auto kv = der_children(a);
        if (kv.size() != 2 || !der_is(kv[0], kOidMessageDigest)) continue;
        const auto values = der_children(kv[1]);
        const Bytes& cd = code.directories[0].bytes;
        same = values.size() == 1 && values[0].contents() == digest(cms.digest_type, cd.data(), cd.size());
    }
    if (!same) return *why = "the signature was made for other code", nullptr;
    Bytes attributes = cms.attributes.whole();
    attributes[0] = 0x31;  // signed as the SET it is, not under the tag it is stored with
    const Bytes hash = digest(cms.digest_type, attributes.data(), attributes.size());
    if (!rsa_verify(leaf->modulus, leaf->exponent, cms.signature.contents(), cms.digest_type, hash)) {
        return *why = "the signature is not genuine", nullptr;
    }
    return leaf;
}

bool check_pages(std::FILE* f, const Code& code, const CodeDirectory& d, std::string* why) {
    const uint64_t page = d.page_shift ? uint64_t{1} << d.page_shift : std::max<uint64_t>(1, d.code_limit);
    if ((d.code_limit + page - 1) / page != d.code_slots) return *why = "damaged code directory", false;
    if (::fseeko(f, static_cast<off_t>(code.slice), SEEK_SET) != 0) return *why = "cannot read the program", false;
    std::vector<uint8_t> buf(static_cast<size_t>(std::min<uint64_t>(page, 1u << 20)));
    uint64_t left = d.code_limit;
    for (uint32_t i = 0; i < d.code_slots; ++i) {
        Hasher h(d.hash_type);
        uint64_t part = std::min(page, left);
        left -= part;
        while (part > 0) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(part, buf.size()));
            if (std::fread(buf.data(), 1, n, f) != n) return *why = "the program is cut short", false;
            h.update(buf.data(), n);
            part -= n;
        }
        const Bytes got = h.finish();
        if (std::memcmp(got.data(), &d.bytes[d.hash_offset + size_t(i) * d.hash_size], d.hash_size) != 0) {
            return *why = "the program was changed after it was signed (page " + std::to_string(i) + ")", false;
        }
    }
    return true;
}
// Slot 1 is Info.plist, 3 _CodeSignature/CodeResources; an all-zero slot: there is none.
bool check_special(const CodeDirectory& d, uint32_t slot, const std::string& file, std::string* why) {
    if (slot > d.special_slots) return true;
    const uint8_t* want = &d.bytes[d.hash_offset - size_t(slot) * d.hash_size];
    if (std::all_of(want, want + d.hash_size, [](uint8_t b) { return b == 0; })) return true;
    Bytes bytes;
    if (!read_file(file, &bytes)) return *why = "missing: " + file, false;
    const Bytes got = digest(d.hash_type, bytes.data(), bytes.size());
    if (std::memcmp(got.data(), want, d.hash_size) != 0) return *why = "changed after it was signed: " + file, false;
    return true;
}

// --- _CodeSignature/CodeResources: an XML property list that names every sealed file --------------------------------
class SealReader {
public:
    explicit SealReader(const std::string& text) : s_(text) {}
    struct Entry {
        std::string name;
        Bytes hash, code_hash;  // SHA-256 of the file; cdhash of a program or bundle inside
        std::string link;       // a symbolic link's target
        bool optional = false;
    };
    // The entries of "files2" (a file of its own rule set, SHA-256).
    std::vector<Entry> read() {
        std::vector<Entry> out;
        size_t at = s_.find("<key>files2</key>");
        if (at == std::string::npos) return out;
        p_ = at + 17;
        std::string tag, text;
        if (!element(tag, text) || tag != "dict") return out;
        while (element(tag, text) && tag == "key") {
            Entry e;
            e.name = text;
            if (!element(tag, text)) break;
            if (tag == "data") {
                e.hash = base64(text);  // the short form
            } else if (tag == "dict") {
                while (element(tag, text) && tag == "key") {
                    const std::string key = text;
                    if (!element(tag, text)) break;
                    if (key == "hash2") e.hash = base64(text);
                    else if (key == "cdhash") e.code_hash = base64(text);
                    else if (key == "symlink") e.link = text;
                    else if (key == "optional") e.optional = tag == "true";
                }
            }
            out.push_back(std::move(e));
        }
        return out;
    }

private:
    // The next element: its name and text. A <dict> opens (its elements follow); "/dict" closes one.
    bool element(std::string& tag, std::string& text) {
        for (;;) {
            const size_t open = s_.find('<', p_);
            const size_t close = open == std::string::npos ? open : s_.find('>', open);
            if (close == std::string::npos) return false;
            p_ = close + 1;
            tag = s_.substr(open + 1, close - open - 1);
            text.clear();
            if (tag.empty() || tag[0] == '!' || tag[0] == '?') continue;
            if (tag.back() == '/') {
                tag.pop_back();
                return true;
            }
            if (tag[0] == '/' || tag == "dict" || tag == "array") return true;
            const size_t end = s_.find("</", p_);
            if (end == std::string::npos) return false;
            text = unescape(s_.substr(p_, end - p_));
            p_ = s_.find('>', end);
            if (p_ == std::string::npos) return false;
            ++p_;
            return true;
        }
    }
    static std::string unescape(const std::string& t) {
        if (t.find('&') == std::string::npos) return t;
        std::string out;
        for (size_t i = 0; i < t.size();) {
            static constexpr std::pair<std::string_view, char> kNames[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
            bool hit = false;
            for (const auto& [name, c] : kNames) {
                if (t.compare(i, name.size(), name) == 0) {
                    out += c;
                    i += name.size();
                    hit = true;
                    break;
                }
            }
            if (!hit) out += t[i++];
        }
        return out;
    }
    static Bytes base64(const std::string& t) {
        Bytes out;
        uint32_t bits = 0;
        int n = 0;
        for (const char c : t) {
            const int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
                          : c == '+' ? 62 : c == '/' ? 63 : -1;
            if (v < 0) continue;
            bits = bits << 6 | static_cast<uint32_t>(v);
            if (++n % 4 != 1) out.push_back(static_cast<uint8_t>(bits >> ((4 - n % 4) % 4 * 2)));
        }
        return out;
    }
    const std::string& s_;
    size_t p_ = 0;
};
bool check_resources(const Code& code, std::string* why) {
    Bytes bytes;
    if (!read_file(code.contents + "/_CodeSignature/CodeResources", &bytes)) return true;  // checked by its slot
    const std::string text(bytes.begin(), bytes.end());
    for (const SealReader::Entry& e : SealReader(text).read()) {
        const std::string file = code.contents + "/" + e.name;
        if (!e.code_hash.empty()) {  // a library, a helper or a framework: signed by itself, named here by its cdhash
            Code inner;
            std::string inner_why;
            // A bundle inside would need its own layout looked up; its program is enough to tell it was not replaced.
            if (!read_code(file, nullptr, &inner, &inner_why)) {
                if (exists(file)) return *why = "changed after it was signed: " + file + " (" + inner_why + ")", false;
                continue;
            }
            bool same = false;
            for (const CodeDirectory& d : inner.directories) {
                Bytes h = digest(d.hash_type, d.bytes.data(), d.bytes.size());
                h.resize(std::min<size_t>(h.size(), 20));
                same |= h == e.code_hash;
            }
            if (!same) return *why = "changed after it was signed: " + file, false;
            File f(std::fopen(inner.program.c_str(), "rb"));
            for (const CodeDirectory& d : inner.directories) {
                if (!f || !check_pages(f.get(), inner, d, why)) return *why = file + ": " + *why, false;
            }
            continue;
        }
        if (e.hash.empty()) continue;  // a link
        File f(std::fopen(file.c_str(), "rb"));
        if (!f) {
            if (e.optional) continue;
            return *why = "missing: " + file, false;
        }
        Hasher h(2);
        uint8_t buf[65536];
        size_t n = 0;
        while ((n = std::fread(buf, 1, sizeof(buf), f.get())) > 0) h.update(buf, n);
        if (h.finish() != e.hash) return *why = "changed after it was signed: " + file, false;
    }
    return true;
}
}  // namespace

bool read_code(const std::string& path, std::string (*program_of_bundle)(const std::string& contents), Code* out, std::string* why) {
    *out = Code{};
    out->path = path;
    std::string app = path;
    while (app.size() > 1 && app.back() == '/') app.pop_back();
    const std::string contents = app + "/Contents";
    out->program = program_of_bundle ? program_of_bundle(contents) : std::string();
    if (out->program.empty()) {
        out->program = app;  // a program of its own
    } else {
        out->contents = contents;
    }
    if (!read_signature(out->program, out, why)) return false;
    if (Cms cms; !out->cms.empty() && read_cms(out->cms, &cms)) {
        for (const Der& c : cms.certificates) out->certificates.push_back(c.whole());
    }
    return true;
}

bool verify(const Code& code, const Code& signer, std::string* why, Checks checks) {
    if (code.directories.empty() || signer.directories.empty()) return *why = "not signed", false;
    if (code.identifier() != signer.identifier()) return *why = "another program: '" + code.identifier() + "'", false;
    if (signer.team().empty() || code.team() != signer.team()) return *why = "signed by another team", false;
    const auto leaf = check_cms(code, why);
    if (!leaf) return false;
    std::string signer_why;
    const auto known = check_cms(signer, &signer_why);
    if (!known) return *why = "this program's own signature: " + signer_why, false;
    if (leaf->der != known->der) {
        // The same certificate as the signer's needs no more: identifier and team are the code directories', compared
        // above. A Mac App Store build is signed with Apple's certificate, whose unit is not the developer's team (Lies of
        // P: checked against itself, it was "another team" until 0.4.1).
        if (leaf->unit != code.team()) return *why = "the certificate belongs to another team (" + leaf->unit + ")", false;
        // Another certificate of the team: good when the authority that issued ours issued it too.
        bool issued = false;
        for (const Bytes& c : signer.certificates) {
            const auto authority = read_certificate(c);
            if (!authority || authority->modulus.empty() || !der_equal(authority->subject, known->issuer)) continue;
            if (!der_equal(authority->subject, leaf->issuer) || leaf->signature.size < 2) continue;
            const auto genuine = [&](const Certificate& cert) {
                return signed_by(*authority, cert.signature_algorithm, cert.tbs.whole(),
                                 Bytes(cert.signature.data + 1, cert.signature.data + cert.signature.size));
            };
            issued |= genuine(*known) && genuine(*leaf);
        }
        if (!issued) return *why = "the certificate was not issued by the authority that issued this program's", false;
    }
    if (checks.executable) {
        File f(std::fopen(code.program.c_str(), "rb"));
        if (!f) return *why = "cannot open " + code.program, false;
        for (const CodeDirectory& d : code.directories) {
            if (!check_pages(f.get(), code, d, why)) return false;
        }
    }
    if (code.contents.empty()) return true;
    for (const CodeDirectory& d : code.directories) {
        if (!check_special(d, 1, code.contents + "/Info.plist", why)) return false;
        if (!check_special(d, 3, code.contents + "/_CodeSignature/CodeResources", why)) return false;
    }
    return !checks.resources || check_resources(code, why);
}

}  // namespace machlator::frameworks::codesign
