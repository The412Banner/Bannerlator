package com.K1rAQu.Machlator

import java.util.zip.Inflater

/**
 * The file system inside a disk image, as the installer needs it: the .app bundles it holds, the files of a bundle,
 * where each file's bytes are on the partition, and the contents of files stored compressed. Two readers stand
 * behind it: HFS+ (HfsVolume) and APFS (ApfsVolume). No Android classes.
 */
abstract class ImageFs {
    class Item(
        /** Path relative to the bundle ("Contents/Info.plist"). */
        val path: String,
        val isDir: Boolean,
        val isSymlink: Boolean,
        /** Size of the contents (for a compressed file: unpacked). */
        val size: Long,
        /** Stored with transparent compression: its contents come from [unpack], not from [pieces]. */
        val packed: Boolean,
        val compressionType: Int,
        internal val ref: Any,
        /** A symbolic link's target as stored (relative to the link's folder, or absolute). */
        val linkTarget: String? = null,
        /** A further name of a file that is already listed (a hard link): the bundle-relative path of that file. */
        val aliasOf: String? = null,
    )

    /** "HFS+" or "APFS". */
    abstract val kind: String

    /** Paths on the volume of the .app bundles that are not inside another bundle. */
    abstract fun bundles(): List<String>

    /** Every file and folder under the bundle at [bundlePath]. */
    abstract fun itemsUnder(bundlePath: String): List<Item>

    /** Where a plain file's data is: (byte of the partition, length, offset in the file). Parts not listed are zeros. */
    abstract fun pieces(item: Item): List<Triple<Long, Long, Long>>

    /**
     * The contents of a compressed file, handed to [sink] piece by piece (buffer, offset, length) in file order. Never
     * held whole: a game's image may store a file of hundreds of megabytes this way (Control: one of 308 MiB), more
     * than the launcher's process may hold in memory on a phone.
     */
    abstract fun unpackTo(item: Item, sink: (ByteArray, Int, Int) -> Unit)

    /** The contents of a small compressed file in memory (tests, the bundle's signature list). */
    fun unpack(item: Item): ByteArray {
        if (item.size > MAX_IN_MEMORY) throw DmgFormatException("'${item.path}': ${item.size / (1024 * 1024)} MiB is too large to hold in memory")
        val out = java.io.ByteArrayOutputStream(item.size.toInt().coerceAtLeast(16))
        unpackTo(item) { b, o, n -> out.write(b, o, n) }
        return out.toByteArray()
    }

    companion object {
        private const val MAX_IN_MEMORY = 1024L * 1024 * 1024

        /** Opens the file system of a partition read through [read]; throws [DmgFormatException] for an unknown one. */
        fun open(read: (pos: Long, buf: ByteArray, off: Int, len: Int) -> Unit): ImageFs {
            val probe = ByteArray(2048)
            read(0, probe, 0, 2048)
            val hfs = String(probe, 1024, 2, Charsets.ISO_8859_1)
            return when {
                hfs == "H+" || hfs == "HX" -> HfsFs(HfsVolume(read))
                String(probe, 32, 4, Charsets.ISO_8859_1) == "NXSB" -> ApfsFs(ApfsVolume(read))
                else -> throw DmgFormatException("the image's main partition holds neither an HFS+ nor an APFS volume")
            }
        }
    }
}

private class HfsFs(private val vol: HfsVolume) : ImageFs() {
    override val kind = "HFS+"
    override fun bundles(): List<String> = vol.appBundles().map { vol.path(it) }

    override fun itemsUnder(bundlePath: String): List<Item> {
        val app = vol.appBundles().firstOrNull { vol.path(it) == bundlePath } ?: throw DmgFormatException("the image has no bundle '$bundlePath'")
        val prefix = "$bundlePath/"
        return vol.descendants(app).map { e ->
            val rel = vol.path(e).removePrefix(prefix)
            // An HFS+ hard link is a stub file that names an inode kept elsewhere on the volume: its data is not in
            // the stub. Not read; refused by name rather than installed as an empty file.
            if (e.hardLink) throw DmgFormatException("'$rel' is a hard link (HFS+): not supported")
            var target: String? = null
            if (e.isSymlink) {  // the link's target is the contents of its data fork
                val buf = ByteArray(minOf(e.size, 4096L).toInt())
                if (buf.isNotEmpty()) vol.readFile(e, 0, buf, 0, buf.size)
                target = String(buf, Charsets.UTF_8).substringBefore('\u0000')
            }
            Item(rel, e.isDir, e.isSymlink, if (e.isCompressed) e.contentSize else e.size, e.isCompressed, e.compressionType, e, target)
        }
    }

    override fun pieces(item: Item): List<Triple<Long, Long, Long>> {
        val e = item.ref as HfsVolume.Entry
        val bs = vol.blockSize.toLong()
        val out = ArrayList<Triple<Long, Long, Long>>()
        var off = 0L
        for (x in vol.allExtents(e.id, e.data!!)) {
            if (off >= e.size) break
            val len = minOf(x.blockCount * bs, e.size - off)
            out += Triple(x.startBlock * bs, len, off)
            off += len
        }
        if (off != e.size) throw DmgFormatException("'${item.path}': its extents hold $off of ${e.size} bytes (damaged volume)")
        return out
    }

    override fun unpackTo(item: Item, sink: (ByteArray, Int, Int) -> Unit) = vol.unpackTo(item.ref as HfsVolume.Entry, sink)
}

private class ApfsFs(private val vol: ApfsVolume) : ImageFs() {
    override val kind = "APFS"
    // By directory entry, not by an inode's own parent: a file with several names (hard links) is under each of them.
    private val kids = HashMap<Long, ArrayList<Pair<String, ApfsVolume.Node>>>().also { m ->
        for ((parent, name, child) in vol.dirEntries) {
            val n = vol.nodes[child] ?: continue
            m.getOrPut(parent) { ArrayList() } += name to n
        }
        for (list in m.values) list.sortBy { it.first }
    }

    private fun isBundle(name: String, n: ApfsVolume.Node): Boolean {
        if (!n.isDir || !name.endsWith(".app", ignoreCase = true)) return false
        val contents = kids[n.id]?.firstOrNull { it.second.isDir && it.first == "Contents" } ?: return false
        return kids[contents.second.id]?.any { !it.second.isDir && it.first == "Info.plist" } == true
    }

    override fun bundles(): List<String> {
        val out = ArrayList<String>()
        fun walk(dirId: Long, prefix: String, depth: Int) {
            if (depth > MAX_BUNDLE_DEPTH) return
            for ((name, n) in kids[dirId] ?: return) {
                if (!n.isDir) continue
                if (isBundle(name, n)) out += prefix + name  // not searched further: bundles inside it are its own
                else walk(n.id, "$prefix$name/", depth + 1)
            }
        }
        walk(ApfsVolume.ROOT_ID, "", 0)
        return out
    }

    private fun find(path: String): ApfsVolume.Node? {
        var id = ApfsVolume.ROOT_ID
        var node: ApfsVolume.Node? = null
        for (part in path.split('/')) {
            node = kids[id]?.firstOrNull { it.first == part }?.second ?: return null
            id = node.id
        }
        return node
    }

    override fun itemsUnder(bundlePath: String): List<Item> {
        val app = find(bundlePath)?.takeIf { it.isDir } ?: throw DmgFormatException("the image has no bundle '$bundlePath'")
        val out = ArrayList<Item>()
        val firstPath = HashMap<Long, String>()  // files already listed, by inode: a second name is a hard link
        val onPath = HashSet<Long>()
        fun walk(dir: ApfsVolume.Node, prefix: String, depth: Int) {
            if (depth > 128 || !onPath.add(dir.id)) throw DmgFormatException("APFS: folders nested in a loop or too deep (damaged)")
            for ((name, n) in kids[dir.id] ?: emptyList()) {
                val p = prefix + name
                when {
                    n.isDir -> {
                        out += Item(p, true, false, 0, false, 0, n)
                        walk(n, "$p/", depth + 1)
                    }
                    n.isSymlink -> out += Item(p, false, true, 0, false, 0, n, linkTarget = vol.symlinkTargets[n.id] ?: "")
                    else -> {
                        val seen = firstPath.putIfAbsent(n.id, p)
                        val size = if (n.isCompressed) n.contentSize else n.size
                        out += Item(p, false, false, size, n.isCompressed, n.compressionType, n, aliasOf = seen)
                    }
                }
            }
            onPath.remove(dir.id)
        }
        walk(app, "", 0)
        return out
    }

    override fun pieces(item: Item): List<Triple<Long, Long, Long>> {
        val n = item.ref as ApfsVolume.Node
        return vol.pieces(n.streamId, n.size)
    }

    override fun unpackTo(item: Item, sink: (ByteArray, Int, Int) -> Unit) {
        val n = item.ref as ApfsVolume.Node
        Decmpfs.stream(item.path, n.decmpfs!!, { vol.resourceForkOf(n) }, sink)
    }

    private companion object {
        const val MAX_BUNDLE_DEPTH = 6
    }
}

/**
 * Links inside a bundle. Shared storage on Android has neither symbolic nor hard links, and a Mac bundle may depend on
 * them: a framework is laid out as Foo.framework/Versions/A/... with Versions/Current -> A, Foo -> Versions/Current/Foo
 * and Resources -> Versions/Current/Resources, and the loader opens Foo.framework/Foo. Left out, such a game installs
 * and then does not start. So every link that points at something inside the bundle is replaced by a copy of what it
 * points at (a file, or a whole folder), made once the bundle's real files are in place. Links that cannot be
 * followed (absolute, leading out of the bundle, dangling, or pointing at a folder they lie in) are reported, by name.
 */
object BundleLinks {
    /** [path] is to become a copy of [target]; both relative to the bundle, [target] a real file or folder. */
    class Link(val path: String, val target: String)

    class Result(
        val links: List<Link>,
        /** "path -> target (why)" of every link that is not followed. */
        val skipped: List<String>,
        /** Bytes the copies take. */
        val bytes: Long,
    )

    private fun dirOf(path: String): String = if ('/' in path) path.substringBeforeLast('/') else ""

    fun resolve(items: List<ImageFs.Item>): Result {
        val real = HashMap<String, ImageFs.Item>()
        val raw = HashMap<String, String>()
        for (it in items) {
            if (it.isSymlink) raw[it.path] = it.linkTarget ?: "" else if (it.aliasOf == null) real[it.path] = it
        }

        /** [path] (bundle-relative; its components may be links, "." or "..") as a path of real folders and files. */
        fun follow(path: String, depth: Int): String? {
            if (depth > 16) return null
            var cur = ArrayList<String>()
            for (c in path.split('/')) {
                when (c) {
                    "", "." -> continue
                    ".." -> if (cur.isEmpty()) return null else cur.removeAt(cur.size - 1)
                    else -> cur.add(c)
                }
                val t = raw[cur.joinToString("/")] ?: continue
                if (t.isEmpty() || t.startsWith("/")) return null
                val r = follow((cur.dropLast(1) + t.split('/')).joinToString("/"), depth + 1) ?: return null
                cur = ArrayList(r.split('/').filter { it.isNotEmpty() })
            }
            return cur.joinToString("/")
        }

        val links = ArrayList<Link>()
        val skipped = ArrayList<String>()
        for ((p, t) in raw.entries.sortedBy { it.key }) {
            val why = when {
                t.isEmpty() -> "no target"
                t.startsWith("/") -> "absolute path"
                else -> {
                    val r = follow(listOf(dirOf(p), t).filter { it.isNotEmpty() }.joinToString("/"), 0)
                    when {
                        r == null -> "leads out of the bundle or loops"
                        r.isEmpty() || p == r || p.startsWith("$r/") -> "points at a folder it lies in"
                        real[r] == null -> "nothing there"
                        else -> {
                            links += Link(p, r)
                            null
                        }
                    }
                }
            }
            if (why != null) skipped += "$p -> $t ($why)"
        }
        for (it in items) if (it.aliasOf != null) links += Link(it.path, it.aliasOf)

        /** Bytes a copy of the real path [r] takes: the file, or everything in the folder, copies of links in it included. */
        fun bytesOf(r: String, depth: Int): Long {
            val item = real[r] ?: return 0
            if (!item.isDir) return item.size
            if (depth > 16) return 0
            val prefix = "$r/"
            return real.values.filter { !it.isDir && it.path.startsWith(prefix) }.sumOf { it.size } +
                links.filter { it.path.startsWith(prefix) }.sumOf { bytesOf(it.target, depth + 1) }
        }
        return Result(links, skipped, links.sumOf { bytesOf(it.target, 0) })
    }

    private fun copyFile(from: java.io.File, to: java.io.File) {
        to.parentFile?.mkdirs()
        java.io.FileInputStream(from).use { input ->
            java.io.FileOutputStream(to).use { output ->
                val buf = ByteArray(4 * 1024 * 1024)
                while (true) {
                    val n = input.read(buf)
                    if (n <= 0) break
                    output.write(buf, 0, n)
                }
                output.fd.sync()
            }
        }
    }

    private fun copyTree(from: java.io.File, to: java.io.File, depth: Int) {
        if (depth > 128) throw java.io.IOException("folders nested too deep under ${from.path}")
        if (from.isDirectory) {
            to.mkdirs()
            for (child in from.listFiles().orEmpty()) copyTree(child, java.io.File(to, child.name), depth + 1)
        } else {
            copyFile(from, to)
        }
    }

    /**
     * Makes the copies under [dest] (the installed bundle). A link whose target folder still waits for a link of its
     * own inside it is made after that one, so the copy is complete. Running it again makes every copy anew (an
     * interrupted run leaves nothing half-made behind). Returns the paths that could not be made.
     */
    fun materialize(dest: java.io.File, links: List<Link>): List<String> {
        val pending = ArrayList(links)
        var progress = true
        while (pending.isNotEmpty() && progress) {
            progress = false
            for (l in pending.toList()) {
                val from = java.io.File(dest, l.target)
                if (!from.exists()) continue
                if (pending.any { it !== l && (it.path == l.target || it.path.startsWith(l.target + "/")) }) continue
                val to = java.io.File(dest, l.path)
                if (to.exists()) to.deleteRecursively()
                copyTree(from, to, 0)
                pending.remove(l)
                progress = true
            }
        }
        return pending.map { it.path }
    }
}

/**
 * Transparent file compression of macOS ("decmpfs", the same on HFS+ and APFS): the file's data fork is empty; a
 * com.apple.decmpfs attribute says how it is packed and how large it is unpacked, and holds the packed bytes of a
 * small file itself; a larger file's are in its resource fork as a table of 64 KiB blocks.
 */
object Decmpfs {
    /** A file's resource fork, read by position (it is as large as the packed file: not read whole). */
    interface Fork {
        val size: Long
        fun read(pos: Long, buf: ByteArray, off: Int, len: Int)
    }

    class BytesFork(private val bytes: ByteArray) : Fork {
        override val size: Long get() = bytes.size.toLong()
        override fun read(pos: Long, buf: ByteArray, off: Int, len: Int) {
            if (pos < 0 || pos + len > bytes.size) throw DmgFormatException("read past the end of a resource fork")
            System.arraycopy(bytes, pos.toInt(), buf, off, len)
        }
    }

    private const val BLOCK = 65536
    // A packed block is a little larger than its 64 KiB at worst; far more means a damaged table.
    private const val MAX_PACKED_BLOCK = 4 * BLOCK
    private const val MAX_INLINE = 16 * 1024 * 1024
    private const val MAX_BLOCKS = 64 * 1024 * 1024

    private fun le32(b: ByteArray, p: Int): Int =
        (b[p].toInt() and 0xFF) or ((b[p + 1].toInt() and 0xFF) shl 8) or ((b[p + 2].toInt() and 0xFF) shl 16) or ((b[p + 3].toInt() and 0xFF) shl 24)
    private fun be32(b: ByteArray, p: Int): Int =
        ((b[p].toInt() and 0xFF) shl 24) or ((b[p + 1].toInt() and 0xFF) shl 16) or ((b[p + 2].toInt() and 0xFF) shl 8) or (b[p + 3].toInt() and 0xFF)

    private fun inflate(src: ByteArray, off: Int, len: Int, dst: ByteArray, dstOff: Int, max: Int, what: String): Int {
        // A block that would not shrink is stored as it is behind a marker byte (low nibble 0xF).
        if (len > 0 && (src[off].toInt() and 0x0F) == 0x0F) {
            val n = minOf(len - 1, max)
            System.arraycopy(src, off + 1, dst, dstOff, n)
            return n
        }
        val inf = Inflater()
        try {
            inf.setInput(src, off, len)
            var n = 0
            while (n < max && !inf.finished()) {
                val k = inf.inflate(dst, dstOff + n, max - n)
                if (k == 0 && (inf.needsInput() || inf.needsDictionary())) break
                n += k
            }
            return n
        } catch (e: java.util.zip.DataFormatException) {
            throw DmgFormatException("'$what': damaged compressed data (${e.message})")
        } finally {
            inf.end()
        }
    }

    /** Unpacked size the attribute states. */
    fun sizeOf(attr: ByteArray): Long = (le32(attr, 8).toLong() and 0xFFFFFFFFL) or (le32(attr, 12).toLong() shl 32)

    /**
     * Unpacks a file to [sink], block by block. [attr] = the com.apple.decmpfs attribute; [fork] gives the resource
     * fork when the type keeps the data there. Types: 3 / 4 zlib, 7 / 8 LZVN, 11 / 12 LZFSE (odd: in the attribute,
     * even: in the resource fork). Throws unless exactly the stated number of bytes comes out.
     */
    fun stream(name: String, attr: ByteArray, fork: () -> Fork?, sink: (ByteArray, Int, Int) -> Unit) {
        if (attr.size < 16) throw DmgFormatException("'$name': compression attribute cut short")
        val type = le32(attr, 4)
        val size = sizeOf(attr)
        if (size < 0) throw DmgFormatException("'$name': compression attribute damaged")
        var done = 0L
        try {
            when (type) {
                3, 7, 11 -> {
                    // In the attribute itself: a small file. A marker byte means "stored as it is" (zlib: low nibble
                    // 0xF, handled by inflate; LZVN: 0x06).
                    if (size > MAX_INLINE) throw DmgFormatException("'$name': ${size} bytes cannot be packed inside an attribute")
                    val out = ByteArray(size.toInt())
                    val n = when {
                        type == 3 -> inflate(attr, 16, attr.size - 16, out, 0, out.size, name)
                        type == 7 && attr.size > 16 && attr[16] == 0x06.toByte() -> {
                            val k = minOf(attr.size - 17, out.size)
                            System.arraycopy(attr, 17, out, 0, k); k
                        }
                        type == 7 -> Lzfse.lzvn(attr, 16, attr.size - 16, out, 0, out.size)
                        else -> Lzfse.decode(attr, 16, attr.size - 16, out)
                    }
                    sink(out, 0, n)
                    done = n.toLong()
                }
                4 -> {
                    val r = fork() ?: throw DmgFormatException("'$name': compressed, but has no resource fork")
                    // Resource fork header: where its data starts; there a 4-byte length, then the block table
                    // (count, then offset and length of each block, little-endian, offsets from the table's start).
                    val head = ByteArray(8)
                    if (r.size < 16) throw DmgFormatException("'$name': resource fork cut short")
                    r.read(0, head, 0, 4)
                    val table = (be32(head, 0).toLong() and 0xFFFFFFFFL) + 4
                    if (table + 4 > r.size) throw DmgFormatException("'$name': resource fork cut short")
                    r.read(table, head, 0, 4)
                    val count = le32(head, 0)
                    if (count < 0 || count > MAX_BLOCKS || table + 4 + count.toLong() * 8 > r.size) throw DmgFormatException("'$name': block table damaged")
                    val entries = ByteArray(count * 8)
                    r.read(table + 4, entries, 0, entries.size)
                    val packed = ByteArray(MAX_PACKED_BLOCK)
                    val out = ByteArray(BLOCK)
                    for (i in 0 until count) {
                        val off = table + (le32(entries, i * 8).toLong() and 0xFFFFFFFFL)
                        val len = le32(entries, i * 8 + 4)
                        if (len < 0 || len > packed.size || off + len > r.size) throw DmgFormatException("'$name': block $i outside the resource fork")
                        r.read(off, packed, 0, len)
                        val n = inflate(packed, 0, len, out, 0, minOf(BLOCK.toLong(), size - done).toInt(), name)
                        sink(out, 0, n)
                        done += n
                    }
                }
                8, 12 -> {
                    // A table of little-endian offsets (the first is the table's own size), then 64 KiB blocks, each
                    // an LZVN stream (8) or an LZFSE stream (12).
                    val r = fork() ?: throw DmgFormatException("'$name': compressed, but has no resource fork")
                    val head = ByteArray(4)
                    if (r.size < 8) throw DmgFormatException("'$name': resource fork cut short")
                    r.read(0, head, 0, 4)
                    val tableSize = le32(head, 0)
                    val count = tableSize / 4 - 1
                    if (tableSize < 8 || count > MAX_BLOCKS || tableSize.toLong() > r.size) throw DmgFormatException("'$name': block table damaged")
                    val offsets = ByteArray(tableSize)
                    r.read(0, offsets, 0, tableSize)
                    val packed = ByteArray(MAX_PACKED_BLOCK)
                    val out = ByteArray(BLOCK)
                    for (i in 0 until count) {
                        val off = le32(offsets, i * 4).toLong() and 0xFFFFFFFFL
                        val next = le32(offsets, (i + 1) * 4).toLong() and 0xFFFFFFFFL
                        val len = (next - off).toInt()
                        if (next < off || len > packed.size || next > r.size) throw DmgFormatException("'$name': block $i outside the resource fork")
                        r.read(off, packed, 0, len)
                        val max = minOf(BLOCK.toLong(), size - done).toInt()
                        val n = when {
                            type == 8 && len > 0 && packed[0] == 0x06.toByte() -> {
                                val k = minOf(len - 1, max)
                                System.arraycopy(packed, 1, out, 0, k); k
                            }
                            type == 8 -> Lzfse.lzvn(packed, 0, len, out, 0, max)
                            // Each block is a stream of its own: its matches do not reach into earlier blocks.
                            else -> Lzfse.decode(packed, 0, len, out).also { if (it > max) throw DmgFormatException("'$name': block $i too long") }
                        }
                        sink(out, 0, n)
                        done += n
                    }
                }
                else -> throw DmgFormatException("'$name' is stored with compression type $type: not supported")
            }
        } catch (x: Lzfse.FormatException) {
            throw DmgFormatException("'$name': ${x.message}")
        }
        if (done != size) throw DmgFormatException("'$name': unpacked to $done bytes instead of $size")
    }

    val SUPPORTED = setOf(3, 4, 7, 8, 11, 12)
}