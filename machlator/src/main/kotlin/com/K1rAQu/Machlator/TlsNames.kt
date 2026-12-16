package com.K1rAQu.Machlator

import java.security.cert.X509Certificate

/**
 * Whether a server certificate is for a host name (RFC 6125): its subjectAltName DNS names, a wildcard standing for
 * exactly one whole left-most label ("*.epicgames.dev" is "api.epicgames.dev", not "epicgames.dev" nor "a.b.epicgames.dev"),
 * or its IP addresses for a literal address. The common name counts only when the certificate has no
 * subjectAltName at all. Used by [HostNet.verifyChain] for the game's SecTrust checks; Android-free, tested on the PC
 * (tests/test_library/run_store_logic_test.py).
 */
object TlsNames {
    fun patternMatches(pattern: String, host: String): Boolean {
        val p = pattern.trimEnd('.').lowercase()
        val h = host.trimEnd('.').lowercase()
        if (p.isEmpty() || h.isEmpty()) return false
        if (!p.startsWith("*.")) return p == h
        val suffix = p.substring(1)  // ".epicgames.dev"
        if (suffix.count { it == '.' } < 2) return false  // "*.com": too wide
        if (!h.endsWith(suffix)) return false
        val label = h.substring(0, h.length - suffix.length)
        return label.isNotEmpty() && !label.contains('.')
    }

    private fun isIpLiteral(host: String) = host.contains(':') || host.matches(Regex("""\d{1,3}(\.\d{1,3}){3}"""))

    fun certificateMatches(cert: X509Certificate, host: String): Boolean {
        val sans = runCatching { cert.subjectAlternativeNames }.getOrNull()
        if (isIpLiteral(host)) {
            val want = runCatching { java.net.InetAddress.getByName(host) }.getOrNull() ?: return false
            return sans?.any { it.size >= 2 && it[0] == 7 && runCatching { java.net.InetAddress.getByName(it[1] as String) }.getOrNull() == want } == true
        }
        val dns = sans?.filter { it.size >= 2 && it[0] == 2 }?.map { it[1] as String }
        if (!dns.isNullOrEmpty()) return dns.any { patternMatches(it, host) }
        if (!sans.isNullOrEmpty()) return false
        val cn = Regex("""(?:^|,\s*)CN=([^,]+)""").find(cert.subjectX500Principal.name)?.groupValues?.get(1) ?: return false
        return patternMatches(cn, host)
    }

    // Official Apple macOS SystemRootCertificates.keychain Root CAs (absent from Android's WebPKI store).
    private val APPLE_ROOT_SHA256 = mapOf(
        "b0b1730ecbc7ff4505142c49f1295e6eda6bcaed7e2c68c5be91b5a11001f024" to "Apple Inc. Root Certificate",
        "c2b9b042dd57830e7d117dac55ac8ae19407d38e41d88f3215bc3a890444a050" to "Apple Root CA - G2",
        "63343abfb89a6a03ebb57e9b3f5fa7be7c4f5c756f3017b3a8c488c3653e9179" to "Apple Root CA - G3",
    )

    fun appleRootTrustName(der: ByteArray): String? {
        if (der.isEmpty()) return null
        val digest = java.security.MessageDigest.getInstance("SHA-256").digest(der)
        val hex = digest.joinToString("") { "%02x".format(it) }
        return APPLE_ROOT_SHA256[hex]
    }
}
