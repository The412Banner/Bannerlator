package com.winlator.star.steamclient

import android.system.Os
import com.winlator.star.contents.Downloader
import com.winlator.star.linux.LinuxRuntimeInstaller
import org.json.JSONObject
import org.tukaani.xz.LZMAInputStream
import java.io.BufferedInputStream
import java.io.File
import java.io.FileInputStream
import java.io.RandomAccessFile
import java.net.HttpURLConnection
import java.net.URL
import org.apache.commons.compress.archivers.zip.ZipFile

/**
 * Fetches Valve's Linux arm64 Steam client from Valve's own update servers, for [SteamRuntime].
 *
 * Only the parts the in-app Steam screen opens are fetched (measured on a device with a file-access
 * log through sign-in, home, library, store and settings): the client programs, its interface
 * files, codecs and resources. Steam's own browser, its Linux runtimes and the Windows, Android
 * and SDK parts are never opened in this mode and are left out, which is most of the download.
 * Steam is told not to update itself (Valve's steam.cfg switch), or it would fetch all of those
 * again; this class does the updating instead, one changed package at a time.
 *
 * Nothing from Valve is stored anywhere but the user's device, and no file of theirs is changed.
 */
object SteamInstaller {
    /** Valve's update hosts, in the order the client itself prefers them. */
    private val HOSTS = listOf("https://client-update.fastly.steamstatic.com/", "https://client-update.akamai.steamstatic.com/", "https://client-update.steamstatic.com/")
    private const val MANIFEST = "steam_client_publicbeta_linuxarm64"
    private const val STAMP = "package/bannerlator-installed"
    private const val CHECK_EVERY_MS = 24L * 3600 * 1000

    /** The packages of the client this screen uses. A name Valve adds later is not fetched. */
    private val WANTED = setOf(
        "bins_linuxarm64_linuxarm64", "sdl3_linuxarm64_linuxarm64", "codecs_linuxarm64_linuxarm64",
        "resource_linuxarm64_linuxarm64", "steamui_websrc_all", "steamui_websrc_sounds_all",
        "steamui_websrc_movies_all", "public_all", "resources_all", "resources_hidpi_all",
        "resources_misc_all", "strings_all", "strings_en_all", "bins_hardware_all", "tenfoot_images_all",
    )

    private class Part(val name: String, val file: String, val sha: String, val vz: String?, val shaVz: String?, val size: Long)

    fun steamRoot(guestRoot: File) = File(guestRoot, "root/.local/share/Steam")

    fun isInstalled(guestRoot: File): Boolean {
        val root = steamRoot(guestRoot)
        return File(root, "steamrtarm64/steam").isFile && File(root, STAMP).isFile
    }

    /**
     * Installs the client, or brings an installed one up to Valve's current build (looked up at most
     * once a day). Blocking. Returns null when Steam is ready to start, or what went wrong. A failed
     * update check with a client already in place is not an error: the installed build runs.
     */
    fun ensure(guestRoot: File, cacheDir: File, status: (String) -> Unit): String? {
        val root = steamRoot(guestRoot)
        val stampFile = File(root, STAMP)
        val installed = isInstalled(guestRoot)
        val stamp = try { JSONObject(stampFile.readText()) } catch (e: Exception) { JSONObject() }
        if (installed && System.currentTimeMillis() - stamp.optLong("checked") in 0 until CHECK_EVERY_MS) {
            writeSetup(guestRoot); return null
        }
        val text = try { fetchText(MANIFEST) } catch (e: Exception) {
            if (installed) { writeSetup(guestRoot); return null }
            return "Could not reach Valve's download servers (${e.message})."
        }
        val version = Regex("\"version\"\\s+\"(\\d+)\"").find(text)?.groupValues?.get(1) ?: ""
        val parts = parse(text).filter { it.name in WANTED }
        if (parts.isEmpty() || parts.none { it.name == "bins_linuxarm64_linuxarm64" }) {
            return if (installed) { writeSetup(guestRoot); null } else "Valve's download list has no Steam client for this device."
        }
        val have = stamp.optJSONObject("packages") ?: JSONObject()
        val todo = parts.filter { !installed || have.optString(it.name) != it.file }
        val total = todo.sumOf { it.size }.coerceAtLeast(1)
        var done = 0L
        root.mkdirs()
        val work = File(cacheDir, "steam-fetch").apply { deleteRecursively(); mkdirs() }
        try {
            for ((i, part) in todo.withIndex()) {
                val label = (if (installed) "Updating Steam" else "Getting Steam from Valve") + " (${i + 1}/${todo.size})"
                val zip = File(work, "part.zip")
                val got = fetchPart(part, work, zip) { f -> status("$label ${((done + f * part.size) * 100 / total).toInt()}%") }
                if (!got) return "A Steam download failed (${part.name}). Check the connection and try again."
                status("$label ${((done + part.size) * 100 / total).toInt()}%")
                unzip(zip, root)
                zip.delete()
                done += part.size
                // Stamped after each part, so a stopped install resumes where it was.
                have.put(part.name, part.file)
                if (installed) stampFile.writeText(stamp.put("packages", have).toString())
            }
        } catch (e: Exception) {
            return "Installing Steam failed: ${e.message}"
        } finally {
            work.deleteRecursively()
        }
        File(root, "package").mkdirs()
        stampFile.writeText(JSONObject().put("version", version).put("checked", System.currentTimeMillis()).put("packages", have).toString())
        writeSetup(guestRoot)
        return null
    }

    /** What Valve's start script sets up around the client, and the switch that leaves updating to this class. */
    private fun writeSetup(guestRoot: File) {
        val root = steamRoot(guestRoot)
        File(root, "package").mkdirs()
        File(root, "package/beta").writeText("publicbeta\n")
        File(root, "steam.cfg").writeText("BootStrapperInhibitAll=enable\nBootStrapperForceSelfUpdate=disable\n")
        File(root, "steamrtarm64").walkTopDown().maxDepth(1).forEach { if (it.isFile) it.setExecutable(true, false) }
        val guest = "/root/.local/share/Steam"
        link("$guest/steamrtarm64", File(root, "steamrtarm32"))
        val dot = File(guestRoot, "root/.steam").apply { mkdirs() }
        link(guest, File(dot, "root")); link(guest, File(dot, "steam"))
        link("$guest/steamrtarm64", File(dot, "bin64")); link("$guest/steamrtarm64", File(dot, "binarm64"))
        link("$guest/linuxarm64", File(dot, "sdk64")); link("$guest/linuxarm64", File(dot, "sdkarm64"))
    }

    private fun link(target: String, at: File) {
        try {
            if (try { Os.readlink(at.path) == target } catch (e: Exception) { false }) return
            at.delete()
            Os.symlink(target, at.path)
        } catch (e: Exception) { }
    }

    private fun parse(manifest: String): List<Part> {
        val out = ArrayList<Part>()
        var name: String? = null
        var fields = HashMap<String, String>()
        fun flush() {
            val n = name ?: return
            val file = fields["file"] ?: return
            val sha = fields["sha2"] ?: return
            val vz = fields["zipvz"]
            val vzSize = vz?.substringAfterLast('_')?.toLongOrNull()
            out.add(Part(n, file, sha, vz.takeIf { vzSize != null && fields["sha2vz"] != null }, fields["sha2vz"], vzSize ?: fields["size"]?.toLongOrNull() ?: 0L))
        }
        for (line in manifest.lineSequence()) {
            val block = Regex("^\\t\"([^\"]+)\"\\s*$").find(line)
            if (block != null) { flush(); name = block.groupValues[1]; fields = HashMap(); continue }
            val kv = Regex("^\\t\\t\"([^\"]+)\"\\s+\"([^\"]*)\"").find(line) ?: continue
            fields[kv.groupValues[1]] = kv.groupValues[2]
        }
        flush()
        return out
    }

    /** Downloads one package as a plain zip at [zip]: Valve's smaller packed form when offered, else the zip itself. */
    private fun fetchPart(part: Part, work: File, zip: File, progress: (Float) -> Unit): Boolean {
        zip.delete()
        if (part.vz != null && part.shaVz != null) {
            val packed = File(work, "part.vz")
            packed.delete()
            for (host in HOSTS) {
                packed.delete()
                if (Downloader.downloadFile(host + part.vz, packed, false) { f -> progress(if (f < 0) 0f else f * 0.9f) } &&
                    part.shaVz.equals(LinuxRuntimeInstaller.sha256(packed), true) && unpackVz(packed, zip)) {
                    packed.delete(); progress(1f); return true
                }
            }
            packed.delete(); zip.delete()
        }
        for (host in HOSTS) {
            zip.delete()
            if (Downloader.downloadFile(host + part.file, zip, false) { f -> progress(if (f < 0) 0f else f) } &&
                part.sha.equals(LinuxRuntimeInstaller.sha256(zip), true)) return true
        }
        return false
    }

    /**
     * Valve's packed form: "VZa", a 4-byte time, the 5 LZMA property bytes, the LZMA data, then a
     * 10-byte tail (checksum, unpacked size, "zv").
     */
    private fun unpackVz(packed: File, out: File): Boolean = try {
        val length = packed.length()
        val head = ByteArray(12); val tail = ByteArray(10)
        RandomAccessFile(packed, "r").use { f -> f.readFully(head); f.seek(length - 10); f.readFully(tail) }
        if (head[0] != 'V'.code.toByte() || head[1] != 'Z'.code.toByte() || tail[8] != 'z'.code.toByte() || tail[9] != 'v'.code.toByte()) false
        else {
            fun le(b: ByteArray, o: Int) = (b[o].toLong() and 0xff) or ((b[o + 1].toLong() and 0xff) shl 8) or ((b[o + 2].toLong() and 0xff) shl 16) or ((b[o + 3].toLong() and 0xff) shl 24)
            val size = le(tail, 4)
            val dict = le(head, 8).toInt()
            FileInputStream(packed).use { raw ->
                raw.skip(12)
                LZMAInputStream(BufferedInputStream(raw, 1 shl 16), size, head[7], dict).use { input ->
                    out.outputStream().use { o ->
                        val buf = ByteArray(1 shl 16); var left = size
                        while (left > 0) { val n = input.read(buf, 0, minOf(buf.size.toLong(), left).toInt()); if (n < 0) break; o.write(buf, 0, n); left -= n }
                    }
                }
            }
            out.length() == size
        }
    } catch (e: Exception) { false }

    private fun unzip(zip: File, root: File) {
        val base = root.canonicalPath + File.separator
        // Valve's zips do not begin with an entry header, which Android's own zip reader refuses.
        ZipFile(zip).use { z ->
            val buf = ByteArray(1 shl 16)
            val entries = z.entries
            while (entries.hasMoreElements()) {
                val entry = entries.nextElement()
                // Some of Valve's zips are written with Windows separators.
                val name = entry.name.replace('\\', '/')
                val out = File(root, name)
                if (!out.canonicalPath.startsWith(base)) continue
                if (entry.isDirectory || name.endsWith("/")) { out.mkdirs(); continue }
                out.parentFile?.mkdirs()
                val tmp = File(out.path + ".bl-new")
                z.getInputStream(entry).use { input -> tmp.outputStream().use { o -> while (true) { val n = input.read(buf); if (n < 0) break; o.write(buf, 0, n) } } }
                if ((entry.unixMode and 73) != 0) tmp.setExecutable(true, false)
                if (!tmp.renameTo(out)) { out.delete(); tmp.renameTo(out) }
            }
        }
    }

    private fun fetchText(name: String): String {
        var last: Exception? = null
        for (round in 0 until 2) for (host in HOSTS) {
            try {
                val c = URL(host + name).openConnection() as HttpURLConnection
                c.connectTimeout = 15000; c.readTimeout = 30000
                try {
                    if (c.responseCode != 200) throw java.io.IOException("HTTP ${c.responseCode}")
                    return c.inputStream.bufferedReader().use { it.readText() }
                } finally { c.disconnect() }
            } catch (e: Exception) { last = e }
        }
        throw last ?: java.io.IOException("no answer")
    }
}
