package com.K1rAQu.Machlator

import java.io.File
import java.io.InputStream
import java.security.MessageDigest
import java.util.zip.ZipInputStream

/**
 * Valve's Steam client for Android (arm64), as Valve publishes it for its own clients: the package
 * "bins_androidarm64_linuxarm64" of the client manifest "steam_client_linuxarm64" on client-update.steamstatic.com.
 * The package is downloaded by the player from Valve's server on their phone; it is never part of the APK or the
 * repository. Android-free: the PC test (tests/test_library/run_store_logic_test.py) checks the manifest reading, the
 * checksum and the unpacking rules.
 *
 * The package holds androidarm64/libsteamclient.so, libsteamnetworkingsockets.so, libtier0_s.so, libvstdlib_s.so and
 * steamservice.so (client version 1794536281 of 2026-11: 18 MB, 9 MB as the .vz the desktop client takes).
 */
object SteamRuntimePackage {
    const val CDN = "https://client-update.steamstatic.com/"
    const val MANIFEST = "steam_client_linuxarm64"
    const val PACKAGE = "bins_androidarm64_linuxarm64"
    const val FOLDER = "androidarm64/"
    /** The libraries the host and the game bridge load; a package without any of them is refused. */
    val REQUIRED = listOf("libsteamclient.so", "libtier0_s.so", "libvstdlib_s.so", "libsteamnetworkingsockets.so", "steamservice.so")

    class Package(val version: String, val file: String, val size: Long, val sha256: String) {
        val url: String get() = CDN + file
    }

    /**
     * The Android package in the manifest's text (Valve's KeyValues text), or null when it is not there or looks wrong
     * (a file name with a path in it, a checksum that is not 64 hex digits, no size).
     */
    fun parse(manifest: String): Package? {
        val version = Regex("\"version\"\\s*\"(\\d+)\"").find(manifest)?.groupValues?.get(1) ?: return null
        val at = manifest.indexOf("\"$PACKAGE\"")
        if (at < 0) return null
        val open = manifest.indexOf('{', at)
        val close = manifest.indexOf('}', open + 1)
        if (open < 0 || close < 0) return null
        val block = manifest.substring(open, close)
        fun key(k: String) = Regex("\"$k\"\\s*\"([^\"]*)\"").find(block)?.groupValues?.get(1)
        val file = key("file") ?: return null
        val size = key("size")?.toLongOrNull() ?: return null
        val sha = key("sha2")?.lowercase() ?: return null
        if (!Regex("[A-Za-z0-9_.\\-]+").matches(file) || file.startsWith(".")) return null
        if (!Regex("[0-9a-f]{64}").matches(sha) || size <= 0 || size > 512L shl 20) return null
        return Package(version, file, size, sha)
    }

    /**
     * The "sub" of a Steam refresh token (a JWT): the account's SteamID64, which the client's logon takes. Only the
     * token's public middle part is read; null when it is not a JWT.
     */
    fun jwtSubject(token: String): String? {
        val parts = token.split('.')
        if (parts.size != 3) return null
        val json = runCatching { String(java.util.Base64.getUrlDecoder().decode(parts[1].trimEnd('='))) }.getOrNull() ?: return null
        return Regex("\"sub\"\\s*:\\s*\"(\\d+)\"").find(json)?.groupValues?.get(1)
    }

    fun sha256(f: File): String = f.inputStream().use { sha256(it) }

    fun sha256(input: InputStream): String {
        val md = MessageDigest.getInstance("SHA-256")
        val buf = ByteArray(1 shl 16)
        while (true) {
            val n = input.read(buf)
            if (n <= 0) break
            md.update(buf, 0, n)
        }
        return md.digest().joinToString("") { "%02x".format(it) }
    }

    /** Whether the downloaded file is the package the manifest names: its length and its SHA-256. */
    fun verify(f: File, p: Package): Boolean = f.isFile && f.length() == p.size && sha256(f) == p.sha256

    /** The name a zip entry is unpacked as, or null when it is not one of the package's libraries (no paths, no "..". */
    fun entryName(entry: String): String? {
        if (!entry.startsWith(FOLDER)) return null
        val name = entry.removePrefix(FOLDER)
        if (name.isEmpty() || name.contains('/') || name.contains('\\') || name.startsWith(".")) return null
        return if (name.endsWith(".so")) name else null
    }

    /**
     * Unpacks the package's libraries into [dest] (made empty first). Returns the names unpacked; throws when one of
     * [REQUIRED] is missing (then [dest] is removed again).
     */
    fun unpack(zip: File, dest: File): List<String> {
        dest.deleteRecursively()
        dest.mkdirs()
        val out = ArrayList<String>()
        try {
            val skip = localHeaderStart(zip)
            // skip() may return 0 before the end; a read() of -1 is the end (a short file): never an endless loop.
            ZipInputStream(zip.inputStream().buffered().also { s ->
                var left = skip
                while (left > 0) {
                    val n = s.skip(left)
                    if (n > 0) left -= n
                    else if (s.read() < 0) throw java.io.EOFException("${zip.name}: shorter than its own header offset")
                    else left--
                }
            }).use { z ->
                while (true) {
                    val e = z.nextEntry ?: break
                    val name = if (e.isDirectory) null else entryName(e.name)
                    if (name != null) {
                        val tmp = File(dest, "$name.part")
                        tmp.outputStream().use { o -> z.copyTo(o) }
                        if (!tmp.renameTo(File(dest, name))) throw IllegalStateException("could not write $name")
                        out += name
                    }
                    z.closeEntry()
                }
            }
            val missing = REQUIRED.filter { it !in out }
            if (missing.isNotEmpty()) throw IllegalStateException("the package has no ${missing.joinToString()}")
        } catch (e: Throwable) {
            dest.deleteRecursively()
            throw e
        }
        return out
    }

    /**
     * Where the zip's first local file header starts. Valve's packages carry a 20-byte header of their own before it
     * (client 1794536281: the central directory gives the first entry offset 20; the file does not start with "PK").
     * ZipInputStream reads from the first byte and gives no entry at all for such a file, so up to 0.2.36 every
     * download ended in "the package has no libsteamclient.so, ..." (user, 2026-12-08). 0 for a plain zip.
     */
    fun localHeaderStart(zip: File): Long {
        val head = ByteArray(4096)
        val n = zip.inputStream().use { it.read(head) }
        for (i in 0..n - 4) {
            if (head[i] == 0x50.toByte() && head[i + 1] == 0x4b.toByte() && head[i + 2] == 0x03.toByte() && head[i + 3] == 0x04.toByte()) {
                return i.toLong()
            }
        }
        return 0L
    }
}
