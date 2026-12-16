#pragma once

// Pure helpers of the network layer the game gets through Foundation and Security (frameworks_net.inl): reading a
// certificate's public key, HTTP header names as Foundation spells them, URLs as the log shows them, and the file the
// game's keychain items are kept in. No system calls, no Android: tested on the PC
// (tests/test_darwin/run_host_net_test.py).

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace machlator::frameworks::net {

enum class KeyAlg : uint8_t { kUnknown, kRsa, kEc };

// The public key of an X.509 certificate (DER).
struct CertKey {
    KeyAlg alg = KeyAlg::kUnknown;
    int bits = 0;                        // RSA: modulus bits; EC: the curve's size (256 / 384 / 521)
    std::vector<uint8_t> spki;           // the whole SubjectPublicKeyInfo (DER)
    std::vector<uint8_t> key;            // its BIT STRING: RSA = PKCS#1 RSAPublicKey, EC = 04 || X || Y
};
// nullopt when the bytes are not a certificate this reader understands.
std::optional<CertKey> certificate_key(const uint8_t* der, size_t n);

// The validity period of an X.509 certificate (DER) as CFAbsoluteTime (seconds since 2001-01-01 00:00:00 UTC), what
// SecCertificateCopyValues gives for kSecOIDX509V1ValidityNotBefore / NotAfter. false when it cannot be read.
bool certificate_validity(const uint8_t* der, size_t n, double& not_before, double& not_after);

// The issuer and subject Names of an X.509 certificate (DER): each attribute as (dotted OID, text), in order, as
// SecCertificateCopyValues gives kSecOIDX509V1IssuerName / SubjectName. String types UTF8 / Printable / IA5 / Teletex /
// Universal / BMP are turned into UTF-8; other values into hex. false when the certificate cannot be read.
using NameAttrs = std::vector<std::pair<std::string, std::string>>;
bool certificate_names(const uint8_t* der, size_t n, NameAttrs& issuer, NameAttrs& subject);

// "content-type" -> "Content-Type" (HTTP/2 servers send lower case; NSHTTPURLResponse's allHeaderFields keys are
// capitalised at the start and after each '-').
std::string canonical_header_name(std::string_view name);
bool header_name_equal(std::string_view a, std::string_view b);  // case-insensitive

// scheme://host[:port]/path of a URL, without user info, query and fragment (those may carry tokens): what the log
// shows of a request.
std::string url_for_log(std::string_view url);
// The host of an http(s) URL, lower case ("" when there is none).
std::string url_host(std::string_view url);

// The game's keychain: generic passwords (service + account -> data), kept in one file per game.
struct KeychainItem {
    std::string service;
    std::string account;
    std::string label;
    std::vector<uint8_t> data;
};
std::vector<uint8_t> encode_keychain(const std::vector<KeychainItem>& items);
// false when the bytes are not a keychain file of this format (then `out` is empty).
bool decode_keychain(const std::vector<uint8_t>& bytes, std::vector<KeychainItem>& out);

// The certificates (DER) of every "-----BEGIN CERTIFICATE-----" block in a PEM text (Android's root store files hold
// one block plus a text dump of it). Blocks whose base64 does not decode are skipped.
std::vector<std::vector<uint8_t>> pem_certificates(std::string_view text);

}  // namespace machlator::frameworks::net
