package com.K1rAQu.Machlator

import java.io.File
import java.io.InputStream
import java.io.OutputStream
import java.security.MessageDigest
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream

/**
 * Export and import of a game's saves (2026-12-08, the user's request: the runtime keeps them in the app's private
 * folder, files/games/<id>/data/home, which the player cannot reach). No Android classes: tested on the PC by
 * tests/test_library/run_save_archive_test.py.
 *
 * What goes in: everything under the game's HOME (macOS ~): Library/Application Support (Unreal's
 * Epic/<Project>/Saved/SaveGames and Saved/Config, Unity's <company>/<product>), Library/Preferences (NSUserDefaults,
 * Unity's PlayerPrefs), Documents and the like, except [isExcluded]: caches, logs, crash reports, temporary files and
 * every credential store (our keychain, cookies, web storage, files named like tokens). One rule for every engine, so a
 * game that keeps its saves somewhere unusual is still covered.
 *
 * The zip: home/<relative path> for each file and manifest.json (bundle id, versions, date, every file with its size
 * and SHA-256). Import replaces the saves part of HOME (what [isExcluded] leaves) with the zip's files, after checking
 * every name (no path may leave HOME), every size and checksum; the caller backs the current saves up first
 * ([backup]), so "restore previous saves" is an import of the newest backup.
 */
object SaveArchive {
    const val MANIFEST = "manifest.json"
    const val PREFIX = "home/"
    const val KEEP_BACKUPS = 3
    private const val MAX_ENTRIES = 200_000
    private const val MAX_TOTAL = 64L shl 30  // 64 GiB: far above any save, below a zip bomb's claim

    // Whole folders (any path segment, case-insensitive) that are not saves.
    private val EXCLUDED_DIRS = setOf(
        "caches", "logs", "crashes", "crashreportclient", "tmp", "temp", "cookies", "httpstorages", "webkit",
        "keychains", "deriveddatacache", "intermediate", "savedstate", "saved application state",
    )
    // Folder name prefixes: shader / pipeline / web caches.
    private val EXCLUDED_DIR_PREFIXES = listOf("shadercache", "pipelinecache", "webcache", "gpucache", "metalcache")
    // File names that hold credentials (never exported) or are lock / temporary files.
    private val CREDENTIAL_WORDS = listOf("token", "credential", "password", "keychain", "cookie")

    /** True when [rel] (a path relative to HOME, '/' separated) is not part of the saves. */
    fun isExcluded(rel: String): Boolean {
        val parts = rel.split('/').filter { it.isNotEmpty() }
        if (parts.isEmpty()) return true
        for (dir in parts.dropLast(1)) {
            val d = dir.lowercase(Locale.ROOT)
            if (d in EXCLUDED_DIRS || EXCLUDED_DIR_PREFIXES.any { d.startsWith(it) }) return true
        }
        val name = parts.last().lowercase(Locale.ROOT)
        if (CREDENTIAL_WORDS.any { name.contains(it) }) return true
        if (name == ".ds_store" || name.endsWith(".lock") || name.endsWith(".tmp")) return true
        return false
    }

    /**
     * A zip entry name as a safe path relative to HOME, or null: absolute paths, drive letters, backslashes, "." /
     * ".." segments and empty names are refused (zip slip).
     */
    fun safeRelative(entryName: String): String? {
        if (!entryName.startsWith(PREFIX)) return null
        val rel = entryName.substring(PREFIX.length)
        if (rel.isEmpty() || rel.startsWith("/") || rel.contains('\\') || rel.contains('\u0000')) return null
        if (rel.length >= 2 && rel[1] == ':') return null
        val parts = rel.split('/')
        if (parts.any { it.isEmpty() || it == "." || it == ".." }) return null
        return rel
    }

    data class Item(val rel: String, val file: File, val size: Long)

    /** Every save file under [home] (regular files only, links are not followed), sorted by path. */
    fun collect(home: File): List<Item> {
        val out = ArrayList<Item>()
        val root = home.canonicalFile
        fun walk(dir: File, rel: String) {
            val list = dir.listFiles() ?: return
            for (f in list.sortedBy { it.name }) {
                val r = if (rel.isEmpty()) f.name else "$rel/${f.name}"
                if (isSymlink(f)) continue
                if (f.isDirectory) {
                    if (isExcluded("$r/x")) continue
                    walk(f, r)
                } else if (f.isFile && !isExcluded(r)) {
                    out += Item(r, f, f.length())
                }
            }
        }
        if (root.isDirectory) walk(root, "")
        return out
    }

    private fun isSymlink(f: File): Boolean = runCatching {
        java.nio.file.Files.isSymbolicLink(f.toPath())
    }.getOrDefault(false)

    data class Info(val bundleId: String, val gameTitle: String, val gameVersion: String, val appVersion: String)

    data class FileEntry(val rel: String, val size: Long, val sha256: String)

    data class Manifest(val bundleId: String, val gameTitle: String, val gameVersion: String, val appVersion: String,
                        val created: String, val files: List<FileEntry>)

    /** Writes the zip of [home]'s saves to [out] (not closed). Returns the manifest written. */
    fun export(home: File, out: OutputStream, info: Info, now: Date = Date()): Manifest {
        val items = collect(home)
        val entries = ArrayList<FileEntry>()
        val zip = ZipOutputStream(out)
        val buf = ByteArray(1 shl 16)
        for (it in items) {
            val md = MessageDigest.getInstance("SHA-256")
            var n = 0L
            zip.putNextEntry(ZipEntry(PREFIX + it.rel).apply { time = it.file.lastModified() })
            it.file.inputStream().use { input ->
                while (true) {
                    val r = input.read(buf)
                    if (r < 0) break
                    md.update(buf, 0, r)
                    zip.write(buf, 0, r)
                    n += r
                }
            }
            zip.closeEntry()
            entries += FileEntry(it.rel, n, hex(md.digest()))
        }
        val manifest = Manifest(info.bundleId, info.gameTitle, info.gameVersion, info.appVersion, stamp(now), entries)
        zip.putNextEntry(ZipEntry(MANIFEST))
        zip.write(manifestJson(manifest).toByteArray(Charsets.UTF_8))
        zip.closeEntry()
        zip.finish()
        zip.flush()
        return manifest
    }

    fun stamp(d: Date): String = SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss", Locale.ROOT).format(d)

    /** "<Game>_saves_<yyyyMMdd_HHmm>.zip" with characters file pickers dislike replaced. */
    fun defaultName(title: String, now: Date = Date()): String {
        val t = title.trim().ifEmpty { "Game" }.replace(Regex("[\\\\/:*?\"<>|\\s]+"), "_").take(60)
        return "${t}_saves_${SimpleDateFormat("yyyyMMdd_HHmm", Locale.ROOT).format(now)}.zip"
    }

    private fun hex(b: ByteArray) = b.joinToString("") { "%02x".format(it) }

    private fun esc(s: String): String {
        val sb = StringBuilder()
        for (c in s) {
            when {
                c == '"' -> sb.append("\\\"")
                c == '\\' -> sb.append("\\\\")
                c == '\n' -> sb.append("\\n")
                c == '\r' -> sb.append("\\r")
                c == '\t' -> sb.append("\\t")
                c < ' ' -> sb.append("\\u%04x".format(c.code))
                else -> sb.append(c)
            }
        }
        return sb.toString()
    }

    fun manifestJson(m: Manifest): String {
        val sb = StringBuilder()
        sb.append("{\n  \"format\": \"machlator-saves-1\",\n")
        sb.append("  \"bundleId\": \"").append(esc(m.bundleId)).append("\",\n")
        sb.append("  \"gameTitle\": \"").append(esc(m.gameTitle)).append("\",\n")
        sb.append("  \"gameVersion\": \"").append(esc(m.gameVersion)).append("\",\n")
        sb.append("  \"machlatorVersion\": \"").append(esc(m.appVersion)).append("\",\n")
        sb.append("  \"created\": \"").append(esc(m.created)).append("\",\n")
        sb.append("  \"files\": [")
        m.files.forEachIndexed { i, f ->
            sb.append(if (i == 0) "\n" else ",\n")
            sb.append("    {\"path\": \"").append(esc(f.rel)).append("\", \"size\": ").append(f.size)
                .append(", \"sha256\": \"").append(f.sha256).append("\"}")
        }
        sb.append(if (m.files.isEmpty()) "]\n}\n" else "\n  ]\n}\n")
        return sb.toString()
    }

    /** Reads what [manifestJson] writes (a small reader for exactly that shape; unknown keys are ignored). */
    fun parseManifest(text: String): Manifest? {
        fun str(key: String): String? =
            Regex("\"" + Regex.escape(key) + "\"\\s*:\\s*\"((?:[^\"\\\\]|\\\\.)*)\"").find(text)?.groupValues?.get(1)?.let(::unesc)
        if (str("format") != "machlator-saves-1") return null
        val files = ArrayList<FileEntry>()
        val fileRe = Regex("\\{\\s*\"path\"\\s*:\\s*\"((?:[^\"\\\\]|\\\\.)*)\"\\s*,\\s*\"size\"\\s*:\\s*(\\d+)\\s*,\\s*\"sha256\"\\s*:\\s*\"([0-9a-f]{64})\"\\s*\\}")
        for (m in fileRe.findAll(text)) files += FileEntry(unesc(m.groupValues[1]), m.groupValues[2].toLong(), m.groupValues[3])
        return Manifest(str("bundleId") ?: return null, str("gameTitle") ?: "", str("gameVersion") ?: "",
            str("machlatorVersion") ?: "", str("created") ?: "", files)
    }

    private fun unesc(s: String): String {
        val sb = StringBuilder()
        var i = 0
        while (i < s.length) {
            val c = s[i]
            if (c == '\\' && i + 1 < s.length) {
                when (val n = s[i + 1]) {
                    'n' -> sb.append('\n')
                    'r' -> sb.append('\r')
                    't' -> sb.append('\t')
                    'u' -> if (i + 5 < s.length) { sb.append(s.substring(i + 2, i + 6).toInt(16).toChar()); i += 4 }
                    else -> sb.append(n)
                }
                i += 2
            } else {
                sb.append(c); i++
            }
        }
        return sb.toString()
    }

    class BadArchive(message: String) : Exception(message)

    /**
     * Unpacks [input] into [staging] (emptied first) and checks it against its manifest. Throws [BadArchive] with a
     * reason a person can read: not a saves archive, an unsafe name, a missing file, a wrong size or checksum.
     */
    fun unpack(input: InputStream, staging: File): Manifest {
        deleteTree(staging)
        if (!staging.mkdirs() && !staging.isDirectory) throw BadArchive("cannot create ${staging.path}")
        val root = staging.canonicalFile
        val seen = HashMap<String, FileEntry>()
        var manifestText: String? = null
        var total = 0L
        var count = 0
        val buf = ByteArray(1 shl 16)
        ZipInputStream(input).use { zip ->
            while (true) {
                val e = zip.nextEntry ?: break
                if (++count > MAX_ENTRIES) throw BadArchive("too many entries")
                if (e.name == MANIFEST) {
                    manifestText = zip.readBytes().toString(Charsets.UTF_8).also {
                        if (it.length > (64 shl 20)) throw BadArchive("manifest too large")
                    }
                    continue
                }
                if (e.isDirectory) {
                    if (e.name != PREFIX && safeRelative(e.name.trimEnd('/')) == null) throw BadArchive("unsafe name ${e.name}")
                    continue
                }
                val rel = safeRelative(e.name) ?: throw BadArchive("unsafe name ${e.name}")
                if (isExcluded(rel)) continue  // not ours to write (a cache or a credential file)
                val dst = File(root, rel)
                if (!dst.canonicalPath.startsWith(root.path + File.separator)) throw BadArchive("unsafe name ${e.name}")
                dst.parentFile?.mkdirs()
                val md = MessageDigest.getInstance("SHA-256")
                var n = 0L
                dst.outputStream().use { out ->
                    while (true) {
                        val r = zip.read(buf)
                        if (r < 0) break
                        n += r
                        total += r
                        if (total > MAX_TOTAL) throw BadArchive("archive too large")
                        md.update(buf, 0, r)
                        out.write(buf, 0, r)
                    }
                }
                seen[rel] = FileEntry(rel, n, hex(md.digest()))
            }
        }
        val m = parseManifest(manifestText ?: throw BadArchive("no $MANIFEST: not a Machlator saves archive"))
            ?: throw BadArchive("$MANIFEST is not a Machlator saves manifest")
        for (f in m.files) {
            if (isExcluded(f.rel)) continue
            val got = seen[f.rel] ?: throw BadArchive("missing file ${f.rel}")
            if (got.size != f.size || got.sha256 != f.sha256) throw BadArchive("damaged file ${f.rel}")
        }
        for (rel in seen.keys) if (m.files.none { it.rel == rel }) throw BadArchive("file ${rel} is not in the manifest")
        return m
    }

    /**
     * Replaces the saves part of [home] with the files of [staging] (made by [unpack]): every non-excluded file of
     * [home] goes, then the staged files move in. Excluded files (caches, the keychain) stay. Returns the file count.
     *
     * The current saves are first moved aside (next to [staging]) and deleted only once every staged file is in
     * place; if a move fails, the files moved in so far go and the old ones come back before the error is thrown.
     * Until 2026-12-09 they were deleted first, so an I/O error midway left the player with half a set of saves.
     */
    fun replaceSaves(home: File, staging: File): Int {
        home.mkdirs()
        val aside = File(staging.absoluteFile.parentFile, staging.name + ".old")
        deleteTree(aside)
        val movedAside = ArrayList<Pair<File, File>>()  // original place -> place aside
        val movedIn = ArrayList<File>()
        fun move(src: File, dst: File) {
            dst.parentFile?.mkdirs()
            if (!src.renameTo(dst)) {
                src.copyTo(dst, overwrite = true)
                if (!src.delete()) throw java.io.IOException("cannot remove ${src.path}")
            }
        }
        try {
            for (e in collect(home)) {
                val dst = File(aside, e.rel)
                move(e.file, dst)
                movedAside += e.file to dst
            }
            pruneEmptyDirs(home)
            val root = staging.canonicalFile
            root.walkTopDown().filter { it.isFile }.forEach { f ->
                val rel = f.canonicalPath.substring(root.path.length + 1).replace(File.separatorChar, '/')
                val dst = File(home, rel)
                move(f, dst)
                movedIn += dst
            }
        } catch (t: Throwable) {
            for (f in movedIn) f.delete()
            for ((orig, kept) in movedAside) runCatching { move(kept, orig) }
            throw t
        }
        deleteTree(aside)
        deleteTree(staging)
        return movedIn.size
    }

    /** Writes a backup of [home]'s saves into [dir] as saves_<stamp>.zip and keeps the newest [KEEP_BACKUPS]. */
    fun backup(home: File, dir: File, info: Info, now: Date = Date()): File? {
        if (collect(home).isEmpty()) return null
        dir.mkdirs()
        val f = File(dir, "saves_" + SimpleDateFormat("yyyyMMdd_HHmmss", Locale.ROOT).format(now) + ".zip")
        val tmp = File(dir, f.name + ".part")
        tmp.outputStream().use { export(home, it, info, now) }
        // Null means "there was nothing to back up": a backup that could not be kept stops the import instead.
        if (!tmp.renameTo(f)) { tmp.delete(); throw java.io.IOException("the backup of the current saves could not be written") }
        backups(dir).drop(KEEP_BACKUPS).forEach { it.delete() }
        return f
    }

    /** The backups in [dir], newest first. */
    fun backups(dir: File): List<File> =
        dir.listFiles { f -> f.isFile && f.name.startsWith("saves_") && f.name.endsWith(".zip") }
            ?.sortedByDescending { it.name } ?: emptyList()

    private fun pruneEmptyDirs(dir: File) {
        dir.listFiles()?.forEach { if (it.isDirectory && !isSymlink(it)) { pruneEmptyDirs(it); it.delete() } }
    }

    fun deleteTree(f: File) {
        if (!f.exists() && !isSymlink(f)) return
        if (f.isDirectory && !isSymlink(f)) f.listFiles()?.forEach { deleteTree(it) }
        f.delete()
    }
}
