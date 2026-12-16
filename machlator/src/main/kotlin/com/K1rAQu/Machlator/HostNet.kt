package com.K1rAQu.Machlator

import android.net.http.X509TrustManagerExtensions
import android.os.SystemClock
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.io.InputStream
import java.net.ConnectException
import java.net.HttpURLConnection
import java.net.SocketTimeoutException
import java.net.URL
import java.net.UnknownHostException
import java.security.KeyStore
import java.security.cert.CertificateException
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import javax.net.ssl.SSLException
import javax.net.ssl.SSLHandshakeException
import javax.net.ssl.SSLPeerUnverifiedException
import javax.net.ssl.TrustManagerFactory
import javax.net.ssl.X509TrustManager

/**
 * The network of the game's Foundation and Security (runtime/frameworks/host_net.hpp), called by the runtime from
 * jni_bridge.cpp in the ":game" process: an HTTP(S) request of NSURLConnection or libcurl, and the check of a TLS chain for
 * SecTrust. Both use Android's own stack: its HTTP client, the phone's TLS and the certificate authorities the phone
 * trusts. Nothing is logged here (the runtime logs each request's method, host and path, never its query, headers or
 * body), and nothing is kept.
 */
object HostNet {
    class Result(
        @JvmField val status: Int,
        @JvmField val url: String,
        @JvmField val names: Array<String>,
        @JvmField val values: Array<String>,
        @JvmField val body: ByteArray,
        @JvmField val error: Int,
        @JvmField val message: String,
    )

    private const val MAX_BODY = 256 shl 20
    // Headers the HTTP client sets itself (length, connection, host) or handles itself: it asks for gzip and
    // decompresses, as Foundation does; a game's own Accept-Encoding would hand it compressed bytes Foundation never
    // gives a delegate.
    private val CLIENT_HEADERS = setOf("accept-encoding", "content-length", "connection", "host", "transfer-encoding")
    private val NO_BODY = setOf("GET", "HEAD")

    private fun fail(code: Int, message: String) = Result(0, "", emptyArray(), emptyArray(), ByteArray(0), code, message)

    /**
     * The whole body. [progress] != 0: the runtime's counter for this request (HostHttpProgress), told how far the read
     * has come every 100 ms, so that a game sees its download move while it runs (libcurl's progress calls).
     */
    private fun readAll(input: InputStream, progress: Long, expected: Long): ByteArray {
        val out = ByteArrayOutputStream(if (expected in 1..(64L shl 20)) expected.toInt() else 32)
        val buf = ByteArray(64 * 1024)
        var told = 0L
        if (progress != 0L) MachlatorJni.nativeHttpProgress(progress, 0, expected)
        while (true) {
            val n = input.read(buf)
            if (n < 0) break
            out.write(buf, 0, n)
            if (out.size() > MAX_BODY) throw IOException("the response is larger than ${MAX_BODY shr 20} MiB")
            if (progress != 0L) {
                val now = SystemClock.elapsedRealtime()
                if (now - told >= 100) {
                    told = now
                    MachlatorJni.nativeHttpProgress(progress, out.size().toLong(), expected)
                }
            }
        }
        if (progress != 0L) MachlatorJni.nativeHttpProgress(progress, out.size().toLong(), expected)
        return out.toByteArray()
    }

    /** NSURLError codes for what went wrong. */
    private fun errorOf(e: Throwable): Result = when (e) {
        is UnknownHostException -> fail(-1003, e.message ?: "host not found")
        is SocketTimeoutException -> fail(-1001, e.message ?: "timed out")
        is ConnectException -> fail(-1004, e.message ?: "cannot connect")
        is SSLPeerUnverifiedException -> fail(-1202, e.message ?: "server certificate not trusted")
        is SSLHandshakeException ->
            if (generateSequence(e.cause) { it.cause }.any { it is CertificateException }) fail(-1202, e.message ?: "server certificate not trusted")
            else fail(-1200, e.message ?: "secure connection failed")
        is SSLException -> fail(-1200, e.message ?: "secure connection failed")
        is IOException ->
            if (e.message?.contains("CLEARTEXT", ignoreCase = true) == true) fail(-1022, e.message ?: "plain HTTP is not allowed")
            else fail(-1005, e.message ?: "connection lost")
        else -> fail(-1, "${e.javaClass.simpleName}: ${e.message}")
    }

    /** [progress]: the runtime's HostHttpProgress for this request, 0 when it wants none (see [readAll]). */
    @JvmStatic
    fun perform(method: ByteArray, url: ByteArray, names: Array<ByteArray>, values: Array<ByteArray>, body: ByteArray?, timeoutMs: Int,
                followRedirects: Boolean, progress: Long): Result {
        val m = String(method, Charsets.UTF_8).uppercase()
        val u = String(url, Charsets.UTF_8)
        if (!u.startsWith("https://", true) && !u.startsWith("http://", true)) return fail(-1002, "not an http(s) URL")
        return try {
            val conn = URL(u).openConnection() as HttpURLConnection
            val timeout = timeoutMs.coerceIn(1000, 600_000)
            conn.connectTimeout = timeout
            conn.readTimeout = timeout
            conn.instanceFollowRedirects = followRedirects
            conn.useCaches = false
            conn.requestMethod = m
            for (i in names.indices) {
                val n = String(names[i], Charsets.UTF_8)
                if (n.isEmpty() || n.lowercase() in CLIENT_HEADERS) continue
                conn.addRequestProperty(n, String(values.getOrNull(i) ?: ByteArray(0), Charsets.UTF_8))
            }
            if (m !in NO_BODY && (body != null && body.isNotEmpty() || m == "POST" || m == "PUT" || m == "PATCH")) {
                val b = body ?: ByteArray(0)
                conn.doOutput = true
                conn.setFixedLengthStreamingMode(b.size)
                conn.outputStream.use { it.write(b) }
            }
            val code = conn.responseCode
            if (code < 0) return fail(-1011, "not an HTTP response")
            val stream = if (code >= 400) conn.errorStream else runCatching { conn.inputStream }.getOrNull()
            val bytes = if (m == "HEAD") ByteArray(0) else stream?.use { readAll(it, progress, conn.contentLengthLong) } ?: ByteArray(0)
            val hn = ArrayList<String>()
            val hv = ArrayList<String>()
            for ((k, vs) in conn.headerFields) {
                if (k == null || k.startsWith("X-Android-", true)) continue  // the status line, the client's own notes
                for (v in vs) { hn += k; hv += v }
            }
            Result(code, conn.url.toString(), hn.toTypedArray(), hv.toTypedArray(), bytes, 0, "")
        } catch (e: Throwable) {
            errorOf(e)
        }
    }

    private val systemTrust: X509TrustManager by lazy { trustManager(null) }

    private fun trustManager(ks: KeyStore?): X509TrustManager {
        val tmf = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm())
        tmf.init(ks)
        return tmf.trustManagers.filterIsInstance<X509TrustManager>().first()
    }

    private fun anchorTrust(anchors: List<X509Certificate>): X509TrustManager {
        val ks = KeyStore.getInstance(KeyStore.getDefaultType())
        ks.load(null, null)
        anchors.forEachIndexed { i, c -> ks.setCertificateEntry("anchor$i", c) }
        return trustManager(ks)
    }

    /** The verified chain up to its trusted root (as far as the trust manager reports it). Throws when not trusted. */
    private fun check(tm: X509TrustManager, chain: Array<X509Certificate>, authType: String, host: String):
        List<X509Certificate> {
        if (host.isNotEmpty()) return X509TrustManagerExtensions(tm).checkServerTrusted(chain, authType, host)
        tm.checkServerTrusted(chain, authType)
        return chain.toList()
    }

    /**
     * Checks a server's chain (DER, the server's certificate first) for [host] ("" = no name check): against the
     * phone's trusted authorities, or against the game's own [anchors] (only them when [anchorsOnly]). Trusted: "+"
     * followed by the leaf's subject, its issuer and the root (for the log); else why not.
     */
    @JvmStatic
    fun verifyChain(chain: Array<ByteArray>, host: ByteArray, anchors: Array<ByteArray>, anchorsOnly: Boolean): String? {
        return try {
            val cf = CertificateFactory.getInstance("X.509")
            fun parse(b: ByteArray) = cf.generateCertificate(ByteArrayInputStream(b)) as X509Certificate
            if (chain.isEmpty()) return "no certificates"
            val certs = chain.map(::parse).toTypedArray()
            val own = anchors.map(::parse)
            val h = String(host, Charsets.UTF_8)
            if (certs.size == 1 && h.isEmpty() && !anchorsOnly) {
                TlsNames.appleRootTrustName(chain[0])?.let { rootName ->
                    certs[0].checkValidity()
                    return "+" + certs[0].subjectX500Principal.name + " | issued by " +
                        certs[0].issuerX500Principal.name + " | " + rootName
                }
            }
            val authType = if (certs[0].publicKey.algorithm.equals("EC", true)) "ECDHE_ECDSA" else "ECDHE_RSA"
            val trusted = when {
                own.isNotEmpty() && anchorsOnly -> runCatching { check(anchorTrust(own), certs, authType, h) }
                else -> runCatching { check(systemTrust, certs, authType, h) }.recoverCatching {
                    if (own.isEmpty()) throw it
                    check(anchorTrust(own), certs, authType, h)
                }
            }
            trusted.exceptionOrNull()?.let { return it.message ?: it.javaClass.simpleName }
            if (h.isNotEmpty() && !TlsNames.certificateMatches(certs[0], h)) return "the certificate is not for $h"
            // Trusted: "+" and what the log shows of it (names of certificates are public, no keys).
            val path = trusted.getOrNull().orEmpty()
            val root = path.lastOrNull()
            "+" + certs[0].subjectX500Principal.name + " | issued by " + certs[0].issuerX500Principal.name +
                " | root " + (root?.subjectX500Principal?.name ?: "?") + " (" + path.size + " in the verified path)"
        } catch (e: Throwable) {
            e.message ?: e.javaClass.simpleName
        }
    }
}
