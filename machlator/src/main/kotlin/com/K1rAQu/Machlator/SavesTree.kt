package com.K1rAQu.Machlator

import java.io.File

/**
 * What [SavesDocumentsProvider] shows the system's Files app (2026-12-08), without Android classes so that the PC
 * test (tests/test_library/run_save_archive_test.py) covers it.
 *
 * Document ids: [ROOT_ID] is the root ("Machlator"); "<key>" is a game's folder, where key is
 * [GameLibrary.safeId] of its bundle id and the folder is files/games/<key>/data/home (the game's HOME); "<key>/<rel>"
 * is a file or folder under that HOME. Nothing outside a HOME can be named: ids are checked segment by segment, and
 * the resolved file must stay inside the canonical HOME (a link pointing out of it is refused).
 *
 * Hidden and untouchable: everything [SaveArchive.isExcluded] leaves out of an export (caches, logs, crash reports,
 * tmp, the keychain, cookies, files with tokens / credentials / passwords in the name, lock files).
 */
object SavesTree {
    const val ROOT_ID = "@"

    /** A resolved document inside a game's HOME; [rel] is "" for the game's folder itself. */
    data class Node(val key: String, val rel: String, val home: File, val file: File) {
        val id: String get() = if (rel.isEmpty()) key else "$key/$rel"
        val isGameFolder: Boolean get() = rel.isEmpty()
    }

    fun homeOf(gamesDir: File, key: String): File = File(File(File(gamesDir, key), "data"), "home")

    /** A game key as [GameLibrary.safeId] makes them: letters, digits, '.', '-', '_'; never "." or "..". */
    fun validKey(key: String): Boolean =
        key.isNotEmpty() && key != "." && key != ".." && key.all { it.isLetterOrDigit() || it == '.' || it == '-' || it == '_' }

    /** One file or folder name as the Files app may give it: no separators, NUL, "." or "..". */
    fun validName(name: String): Boolean =
        name.isNotEmpty() && name.length <= 255 && name != "." && name != ".." &&
            name.none { it == '/' || it == '\\' || it == '\u0000' }

    /** A '/'-separated path relative to a HOME made only of [validName] segments. "" is the HOME itself. */
    fun validRel(rel: String): Boolean = rel.isEmpty() || rel.split('/').all { validName(it) }

    /** True when [rel] is hidden: excluded from the saves, or inside an excluded folder. */
    fun isHidden(rel: String, isDir: Boolean): Boolean {
        if (rel.isEmpty()) return false
        return SaveArchive.isExcluded(rel) || (isDir && SaveArchive.isExcluded("$rel/x"))
    }

    /**
     * The node of a document id, or null when the id is the root, malformed, hidden, a link, or resolves outside
     * the game's HOME. The file need not exist (a document about to be created is checked the same way).
     */
    fun resolve(gamesDir: File, docId: String): Node? {
        if (docId == ROOT_ID || docId.isEmpty()) return null
        val key = docId.substringBefore('/')
        val rel = if (docId.contains('/')) docId.substringAfter('/') else ""
        if (!validKey(key) || !validRel(rel)) return null
        if (docId.contains('/') && rel.isEmpty()) return null
        val home = homeOf(gamesDir, key)
        val file = if (rel.isEmpty()) home else File(home, rel)
        if (rel.isNotEmpty() && isHidden(rel, file.isDirectory)) return null
        if (!inside(home, file)) return null
        return Node(key, rel, home, file)
    }

    /**
     * [file] is [home] or below it, no step of the path from [home] to it is a link, and once resolved it still is
     * below [home] (both checks: Java's canonical path resolves links on Android but not on Windows).
     */
    fun inside(home: File, file: File): Boolean = runCatching {
        var f: File? = file
        while (f != null && f != home) {
            if (isSymlink(f)) return false
            f = f.parentFile
        }
        if (f == null) return false
        val h = home.canonicalFile
        val c = file.canonicalFile
        c == h || c.path.startsWith(h.path + File.separator)
    }.getOrDefault(false)

    fun childId(parentId: String, name: String): String = if (parentId == ROOT_ID) name else "$parentId/$name"

    fun parentId(docId: String): String = if (docId.contains('/')) docId.substringBeforeLast('/') else ROOT_ID

    fun isChild(parentId: String, childId: String): Boolean {
        if (childId == ROOT_ID || childId.isEmpty()) return false
        // The child id must be well-formed itself (key and every path segment, so no "..", "." or empty segment):
        // until 2026-12-09 a string prefix was enough. Hidden entries are refused where the id is resolved.
        val key = childId.substringBefore('/')
        val rel = if (childId.contains('/')) childId.substringAfter('/') else ""
        if (!validKey(key) || !validRel(rel) || (childId.contains('/') && rel.isEmpty())) return false
        return parentId == ROOT_ID || childId.startsWith("$parentId/")
    }

    /** The visible entries of a folder node: no links, nothing hidden, sorted folders first then by name. */
    fun children(node: Node): List<Node> {
        val list = node.file.listFiles() ?: return emptyList()
        return list.filter { !isSymlink(it) }
            .map { f -> Node(node.key, if (node.rel.isEmpty()) f.name else "${node.rel}/${f.name}", node.home, f) }
            .filter { !isHidden(it.rel, it.file.isDirectory) }
            .sortedWith(compareBy<Node>({ !it.file.isDirectory }, { it.file.name.lowercase() }))
    }

    /** True when a folder holds anything hidden (anywhere below it): such a folder is not renamed. */
    fun containsHidden(node: Node): Boolean {
        fun walk(dir: File, rel: String): Boolean {
            for (f in dir.listFiles() ?: return false) {
                val r = "$rel/${f.name}"
                if (isSymlink(f)) return true
                if (isHidden(r, f.isDirectory)) return true
                if (f.isDirectory && walk(f, r)) return true
            }
            return false
        }
        return node.file.isDirectory && walk(node.file, node.rel)
    }

    /**
     * Deletes a file, or a folder's visible contents: hidden entries (and links) stay, and a folder is removed only
     * once it is empty. True when the node itself is gone.
     */
    fun deleteVisible(node: Node): Boolean {
        fun walk(dir: File, rel: String) {
            for (f in dir.listFiles() ?: return) {
                val r = "$rel/${f.name}"
                if (isSymlink(f) || isHidden(r, f.isDirectory)) continue
                if (f.isDirectory) {
                    walk(f, r)
                    f.delete()  // only succeeds when empty
                } else {
                    f.delete()
                }
            }
        }
        if (node.isGameFolder) return false
        if (node.file.isDirectory) walk(node.file, node.rel)
        node.file.delete()
        return !node.file.exists()
    }

    /** A free name for a new entry in [dir]: [name], then "name (1).ext", "name (2).ext", ... */
    fun freeName(dir: File, name: String): String {
        if (!File(dir, name).exists()) return name
        val dot = name.lastIndexOf('.').takeIf { it > 0 } ?: name.length
        val base = name.substring(0, dot)
        val ext = name.substring(dot)
        for (i in 1..9999) {
            val n = "$base ($i)$ext"
            if (!File(dir, n).exists()) return n
        }
        return "$base (${System.nanoTime()})$ext"
    }

    private fun isSymlink(f: File): Boolean = runCatching { java.nio.file.Files.isSymbolicLink(f.toPath()) }.getOrDefault(false)
}
