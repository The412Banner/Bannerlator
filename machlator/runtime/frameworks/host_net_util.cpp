#include "frameworks/host_net_util.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace machlator::frameworks::net {
namespace {

// One DER element: tag, and where its contents lie.
struct Tlv {
    uint8_t tag = 0;
    size_t start = 0;  // offset of the element's first byte (its tag)
    size_t body = 0;   // offset of its contents
    size_t len = 0;    // length of the contents
    size_t end() const { return body + len; }
};

// Reads the element at `at` (inside [0, limit)). Definite lengths only, as DER has.
bool read_tlv(const uint8_t* p, size_t limit, size_t at, Tlv& t) {
    if (at + 2 > limit) return false;
    t.start = at;
    t.tag = p[at];
    if ((t.tag & 0x1f) == 0x1f) return false;  // high tag numbers: not in a certificate's structure
    size_t i = at + 1;
    size_t len = p[i++];
    if (len & 0x80) {
        const size_t nb = len & 0x7f;
        if (nb == 0 || nb > 4 || i + nb > limit) return false;
        len = 0;
        for (size_t k = 0; k < nb; ++k) len = (len << 8) | p[i++];
    }
    if (len > limit - i) return false;
    t.body = i;
    t.len = len;
    return true;
}

bool same(const uint8_t* p, const Tlv& t, std::initializer_list<uint8_t> oid) {
    return t.tag == 0x06 && t.len == oid.size() && std::equal(oid.begin(), oid.end(), p + t.body);
}

}  // namespace

std::optional<CertKey> certificate_key(const uint8_t* der, size_t n) {
    if (!der || n < 16) return std::nullopt;
    Tlv cert, tbs, e;
    if (!read_tlv(der, n, 0, cert) || cert.tag != 0x30) return std::nullopt;
    if (!read_tlv(der, cert.end(), cert.body, tbs) || tbs.tag != 0x30) return std::nullopt;
    size_t at = tbs.body;
    // [0] version (optional), serialNumber, signature, issuer, validity, subject, then subjectPublicKeyInfo.
    if (!read_tlv(der, tbs.end(), at, e)) return std::nullopt;
    if (e.tag == 0xa0) at = e.end();
    for (int skip = 0; skip < 5; ++skip) {
        if (!read_tlv(der, tbs.end(), at, e)) return std::nullopt;
        at = e.end();
    }
    Tlv spki, alg, oid, bits;
    if (!read_tlv(der, tbs.end(), at, spki) || spki.tag != 0x30) return std::nullopt;
    if (!read_tlv(der, spki.end(), spki.body, alg) || alg.tag != 0x30) return std::nullopt;
    if (!read_tlv(der, alg.end(), alg.body, oid)) return std::nullopt;
    if (!read_tlv(der, spki.end(), alg.end(), bits) || bits.tag != 0x03 || bits.len < 2 || der[bits.body] != 0) {
        return std::nullopt;
    }
    CertKey k;
    k.spki.assign(der + spki.start, der + spki.end());
    k.key.assign(der + bits.body + 1, der + bits.end());
    if (same(der, oid, {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01})) {
        k.alg = KeyAlg::kRsa;
        // RSAPublicKey ::= SEQUENCE { modulus INTEGER, publicExponent INTEGER }
        Tlv seq, mod;
        const uint8_t* kp = k.key.data();
        if (read_tlv(kp, k.key.size(), 0, seq) && seq.tag == 0x30 && read_tlv(kp, seq.end(), seq.body, mod) &&
            mod.tag == 0x02) {
            size_t i = mod.body, end = mod.end();
            while (i < end && kp[i] == 0) ++i;
            if (i < end) {
                int top = 0;
                for (uint8_t b = kp[i]; b; b >>= 1) ++top;
                k.bits = static_cast<int>((end - i - 1) * 8) + top;
            }
        }
    } else if (same(der, oid, {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01})) {
        k.alg = KeyAlg::kEc;
        Tlv curve;
        if (read_tlv(der, alg.end(), oid.end(), curve)) {
            if (same(der, curve, {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07})) k.bits = 256;
            else if (same(der, curve, {0x2b, 0x81, 0x04, 0x00, 0x22})) k.bits = 384;
            else if (same(der, curve, {0x2b, 0x81, 0x04, 0x00, 0x23})) k.bits = 521;
        }
    }
    return k;
}

namespace {
// UTCTime (YYMMDDHHMM[SS]Z; years 50..99 are 19xx) or GeneralizedTime (YYYYMMDDHHMM[SS]Z) -> CFAbsoluteTime.
bool der_time(const uint8_t* p, const Tlv& t, double& out) {
    if (t.tag != 0x17 && t.tag != 0x18) return false;
    const char* s = reinterpret_cast<const char*>(p + t.body);
    const size_t n = t.len;
    size_t i = 0;
    auto num = [&](int digits, int& v) {
        v = 0;
        for (int k = 0; k < digits; ++k, ++i) {
            if (i >= n || s[i] < '0' || s[i] > '9') return false;
            v = v * 10 + (s[i] - '0');
        }
        return true;
    };
    int year = 0, mon = 0, day = 0, hour = 0, min = 0, sec = 0;
    if (t.tag == 0x17) {
        if (!num(2, year)) return false;
        year += year < 50 ? 2000 : 1900;
    } else if (!num(4, year)) {
        return false;
    }
    if (!num(2, mon) || !num(2, day) || !num(2, hour) || !num(2, min)) return false;
    if (i < n && s[i] >= '0' && s[i] <= '9' && !num(2, sec)) return false;
    if (i >= n || s[i] != 'Z' || mon < 1 || mon > 12 || day < 1 || day > 31) return false;
    // Days since 1970-01-01 (civil-from-days inverse, proleptic Gregorian).
    const int y = year - (mon <= 2 ? 1 : 0);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const int yoe = y - era * 400;
    const int doy = (153 * (mon + (mon > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const int64_t days = static_cast<int64_t>(era) * 146097 + doe - 719468;
    const int64_t unix_s = days * 86400 + hour * 3600 + min * 60 + sec;
    out = static_cast<double>(unix_s - 978307200);  // 2001-01-01 in Unix time
    return true;
}
}  // namespace

bool certificate_validity(const uint8_t* der, size_t n, double& not_before, double& not_after) {
    if (!der || n < 16) return false;
    Tlv cert, tbs, e;
    if (!read_tlv(der, n, 0, cert) || cert.tag != 0x30) return false;
    if (!read_tlv(der, cert.end(), cert.body, tbs) || tbs.tag != 0x30) return false;
    size_t at = tbs.body;
    // [0] version (optional), serialNumber, signature, issuer, then validity.
    if (!read_tlv(der, tbs.end(), at, e)) return false;
    if (e.tag == 0xa0) at = e.end();
    for (int skip = 0; skip < 3; ++skip) {
        if (!read_tlv(der, tbs.end(), at, e)) return false;
        at = e.end();
    }
    Tlv validity, nb, na;
    if (!read_tlv(der, tbs.end(), at, validity) || validity.tag != 0x30) return false;
    if (!read_tlv(der, validity.end(), validity.body, nb) || !read_tlv(der, validity.end(), nb.end(), na)) return false;
    return der_time(der, nb, not_before) && der_time(der, na, not_after);
}

namespace {
std::string oid_text(const uint8_t* p, size_t n) {
    std::string out;
    uint64_t v = 0;
    bool first = true;
    for (size_t i = 0; i < n; ++i) {
        v = (v << 7) | (p[i] & 0x7f);
        if (p[i] & 0x80) continue;
        if (first) {
            const uint64_t a = v < 40 ? 0 : (v < 80 ? 1 : 2);
            out = std::to_string(a) + "." + std::to_string(v - a * 40);
            first = false;
        } else {
            out += "." + std::to_string(v);
        }
        v = 0;
    }
    return out;
}
void put_utf8(std::string& s, uint32_t cp) {
    if (cp < 0x80) {
        s += static_cast<char>(cp);
    } else if (cp < 0x800) {
        s += static_cast<char>(0xC0 | (cp >> 6));
        s += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        s += static_cast<char>(0xE0 | (cp >> 12));
        s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        s += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        s += static_cast<char>(0xF0 | (cp >> 18));
        s += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        s += static_cast<char>(0x80 | (cp & 0x3F));
    }
}
std::string value_text(const uint8_t* p, const Tlv& t) {
    const uint8_t* b = p + t.body;
    std::string s;
    switch (t.tag) {
        case 0x0c: case 0x13: case 0x16: case 0x12:  // UTF8, Printable, IA5, Numeric
            return std::string(reinterpret_cast<const char*>(b), t.len);
        case 0x14:  // Teletex: taken as Latin-1
            for (size_t i = 0; i < t.len; ++i) put_utf8(s, b[i]);
            return s;
        case 0x1e:  // BMP: UTF-16BE
            for (size_t i = 0; i + 1 < t.len; i += 2) put_utf8(s, (static_cast<uint32_t>(b[i]) << 8) | b[i + 1]);
            return s;
        case 0x1c:  // Universal: UTF-32BE
            for (size_t i = 0; i + 3 < t.len; i += 4) {
                put_utf8(s, (static_cast<uint32_t>(b[i]) << 24) | (b[i + 1] << 16) | (b[i + 2] << 8) | b[i + 3]);
            }
            return s;
        default: {
            static const char* kHex = "0123456789ABCDEF";
            for (size_t i = 0; i < t.len; ++i) {
                s += kHex[b[i] >> 4];
                s += kHex[b[i] & 15];
            }
            return s;
        }
    }
}
// Name ::= SEQUENCE OF SET OF SEQUENCE { type OID, value ANY }
bool read_name(const uint8_t* p, const Tlv& name, NameAttrs& out) {
    if (name.tag != 0x30) return false;
    for (size_t at = name.body; at < name.end();) {
        Tlv set;
        if (!read_tlv(p, name.end(), at, set) || set.tag != 0x31) return false;
        for (size_t a2 = set.body; a2 < set.end();) {
            Tlv atv, oid, val;
            if (!read_tlv(p, set.end(), a2, atv) || atv.tag != 0x30) return false;
            if (!read_tlv(p, atv.end(), atv.body, oid) || oid.tag != 0x06) return false;
            if (!read_tlv(p, atv.end(), oid.end(), val)) return false;
            out.emplace_back(oid_text(p + oid.body, oid.len), value_text(p, val));
            a2 = atv.end();
        }
        at = set.end();
    }
    return true;
}
}  // namespace

bool certificate_names(const uint8_t* der, size_t n, NameAttrs& issuer, NameAttrs& subject) {
    issuer.clear();
    subject.clear();
    if (!der || n < 16) return false;
    Tlv cert, tbs, e;
    if (!read_tlv(der, n, 0, cert) || cert.tag != 0x30) return false;
    if (!read_tlv(der, cert.end(), cert.body, tbs) || tbs.tag != 0x30) return false;
    size_t at = tbs.body;
    if (!read_tlv(der, tbs.end(), at, e)) return false;
    if (e.tag == 0xa0) at = e.end();
    for (int skip = 0; skip < 2; ++skip) {  // serialNumber, signature
        if (!read_tlv(der, tbs.end(), at, e)) return false;
        at = e.end();
    }
    Tlv iss, validity, subj;
    if (!read_tlv(der, tbs.end(), at, iss) || !read_name(der, iss, issuer)) return false;
    if (!read_tlv(der, tbs.end(), iss.end(), validity)) return false;
    if (!read_tlv(der, tbs.end(), validity.end(), subj) || !read_name(der, subj, subject)) return false;
    return true;
}

std::string canonical_header_name(std::string_view name) {
    std::string out(name);
    bool up = true;
    for (char& c : out) {
        const auto u = static_cast<unsigned char>(c);
        c = static_cast<char>(up ? std::toupper(u) : std::tolower(u));
        up = (c == '-');
    }
    return out;
}

bool header_name_equal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

namespace {
// [scheme://][userinfo@]host[:port] and the rest.
struct UrlParts {
    std::string_view scheme;
    std::string_view authority;  // without user info
    std::string_view path;       // without query and fragment
};
UrlParts split_url(std::string_view url) {
    UrlParts u;
    const size_t sep = url.find("://");
    if (sep == std::string_view::npos) {
        u.path = url.substr(0, url.find_first_of("?#"));
        return u;
    }
    u.scheme = url.substr(0, sep);
    std::string_view rest = url.substr(sep + 3);
    const size_t auth_end = rest.find_first_of("/?#");
    std::string_view auth = rest.substr(0, auth_end);
    const size_t at = auth.rfind('@');
    if (at != std::string_view::npos) auth = auth.substr(at + 1);
    u.authority = auth;
    if (auth_end != std::string_view::npos) {
        std::string_view tail = rest.substr(auth_end);
        u.path = tail.substr(0, tail.find_first_of("?#"));
    }
    return u;
}
}  // namespace

std::string url_for_log(std::string_view url) {
    const UrlParts u = split_url(url);
    if (u.scheme.empty()) return std::string(u.path);
    std::string out(u.scheme);
    out += "://";
    out += u.authority;
    out += u.path;
    return out;
}

std::string url_host(std::string_view url) {
    const UrlParts u = split_url(url);
    std::string_view a = u.authority;
    if (a.empty()) return {};
    if (a.front() == '[') {  // [IPv6]:port
        const size_t close = a.find(']');
        a = close == std::string_view::npos ? a.substr(1) : a.substr(1, close - 1);
    } else {
        a = a.substr(0, a.find(':'));
    }
    std::string out(a);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

namespace {
constexpr char kKeychainMagic[] = "MLRKEYCHAIN1\n";
void put_u32(std::vector<uint8_t>& o, uint32_t v) {
    for (int i = 0; i < 4; ++i) o.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void put_blob(std::vector<uint8_t>& o, const void* p, size_t n) {
    put_u32(o, static_cast<uint32_t>(n));
    const auto* b = static_cast<const uint8_t*>(p);
    o.insert(o.end(), b, b + n);
}
bool get_u32(const std::vector<uint8_t>& b, size_t& at, uint32_t& v) {
    if (at > b.size() || b.size() - at < 4) return false;
    v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(b[at + i]) << (8 * i);
    at += 4;
    return true;
}
bool get_blob(const std::vector<uint8_t>& b, size_t& at, std::vector<uint8_t>& out) {
    uint32_t n = 0;
    if (!get_u32(b, at, n) || n > b.size() - at) return false;
    out.assign(b.begin() + static_cast<long>(at), b.begin() + static_cast<long>(at + n));
    at += n;
    return true;
}
bool get_text(const std::vector<uint8_t>& b, size_t& at, std::string& out) {
    std::vector<uint8_t> v;
    if (!get_blob(b, at, v)) return false;
    out.assign(v.begin(), v.end());
    return true;
}
}  // namespace

std::vector<uint8_t> encode_keychain(const std::vector<KeychainItem>& items) {
    std::vector<uint8_t> o(kKeychainMagic, kKeychainMagic + sizeof(kKeychainMagic) - 1);
    put_u32(o, static_cast<uint32_t>(items.size()));
    for (const auto& it : items) {
        put_blob(o, it.service.data(), it.service.size());
        put_blob(o, it.account.data(), it.account.size());
        put_blob(o, it.label.data(), it.label.size());
        put_blob(o, it.data.data(), it.data.size());
    }
    return o;
}

bool decode_keychain(const std::vector<uint8_t>& bytes, std::vector<KeychainItem>& out) {
    out.clear();
    const size_t m = sizeof(kKeychainMagic) - 1;
    if (bytes.size() < m + 4 || std::memcmp(bytes.data(), kKeychainMagic, m) != 0) return false;
    size_t at = m;
    uint32_t count = 0;
    if (!get_u32(bytes, at, count) || count > 4096) return false;
    std::vector<KeychainItem> items(count);
    for (auto& it : items) {
        if (!get_text(bytes, at, it.service) || !get_text(bytes, at, it.account) || !get_text(bytes, at, it.label) ||
            !get_blob(bytes, at, it.data)) {
            return false;
        }
    }
    if (at != bytes.size()) return false;
    out = std::move(items);
    return true;
}

std::vector<std::vector<uint8_t>> pem_certificates(std::string_view text) {
    constexpr std::string_view kBegin = "-----BEGIN CERTIFICATE-----";
    constexpr std::string_view kEnd = "-----END CERTIFICATE-----";
    std::vector<std::vector<uint8_t>> out;
    size_t at = 0;
    for (;;) {
        const size_t b = text.find(kBegin, at);
        if (b == std::string_view::npos) break;
        const size_t e = text.find(kEnd, b + kBegin.size());
        if (e == std::string_view::npos) break;
        at = e + kEnd.size();
        std::vector<uint8_t> der;
        uint32_t acc = 0;
        int bits = 0;
        bool bad = false, done = false;
        for (char c : text.substr(b + kBegin.size(), e - b - kBegin.size())) {
            int v = -1;
            if (c >= 'A' && c <= 'Z') v = c - 'A';
            else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
            else if (c >= '0' && c <= '9') v = c - '0' + 52;
            else if (c == '+') v = 62;
            else if (c == '/') v = 63;
            else if (c == '=') { done = true; continue; }
            else if (c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
            else { bad = true; break; }
            if (done) { bad = true; break; }  // data after the padding
            acc = (acc << 6) | static_cast<uint32_t>(v);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                der.push_back(static_cast<uint8_t>(acc >> bits));
                acc &= (1u << bits) - 1;
            }
        }
        if (!bad && !der.empty()) out.push_back(std::move(der));
    }
    return out;
}

}  // namespace machlator::frameworks::net
