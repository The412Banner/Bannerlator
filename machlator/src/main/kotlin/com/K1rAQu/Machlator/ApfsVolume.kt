package com.K1rAQu.Machlator

/**
 * An APFS container read through [read] (bytes of the image's main partition), read-only: the files and folders of
 * its one volume and where each file's data is. No Android classes.
 *
 * Written from Apple's "Apple File System Reference". What is read:
 *  - the container superblock: block 0 names the checkpoint descriptor area; the superblock with the highest
 *    transaction number there whose checksum holds is the current one;
 *  - the container's object map (virtual object id -> block), a B-tree; through it the volume superblocks;
 *  - the volume's own object map and through it the file-system tree: one B-tree of records keyed by (object id,
 *    record type): inodes, directory entries, file extents, extended attributes;
 *  - every metadata block's Fletcher-64 checksum.
 * Refused by name, nothing touched: an encrypted volume, more than one volume with files, a container whose
 * checkpoint area is not one run of blocks, snapshots are ignored (the current state is read).
 */
class ApfsVolume(private val read: (pos: Long, buf: ByteArray, off: Int, len: Int) -> Unit) {
    class Extent(val logical: Long, val length: Long, val physBlock: Long)

    class Node(
        val id: Long,
        var parentId: Long,
        var name: String,
        val mode: Int,
        val bsdFlags: Int,
        /** Id of the record set that holds the file's extents (the inode's private id). */
        val streamId: Long,
        val size: Long,
    ) {
        val isDir: Boolean get() = (mode and 0xF000) == 0x4000
        val isSymlink: Boolean get() = (mode and 0xF000) == 0xA000
        val isFile: Boolean get() = (mode and 0xF000) == 0x8000
        /** The com.apple.decmpfs attribute of a file stored with transparent compression. */
        var decmpfs: ByteArray? = null
        /** The resource fork (com.apple.ResourceFork): its stream's id and size, when the file has one. */
        var resourceStream = 0L
        var resourceSize = 0L
        /** Inline resource fork data (small forks are kept in the attribute record itself). */
        var resourceInline: ByteArray? = null
        val isCompressed: Boolean get() = (bsdFlags and 0x20) != 0 && decmpfs != null
        val compressionType: Int get() = decmpfs?.takeIf { it.size >= 16 }?.let { le32(it, 4).toInt() } ?: 0
        val contentSize: Long get() = decmpfs?.takeIf { it.size >= 16 }?.let { le64(it, 8) } ?: size
    }

    val blockSize: Int
    val volumeName: String
    val nodes = HashMap<Long, Node>()
    private val extents = HashMap<Long, ArrayList<Extent>>()
    /** Directory entries: (parent id, name, child id). A file with several names (hard links) has several. */
    private val links = ArrayList<Triple<Long, String, Long>>()
    val dirEntries: List<Triple<Long, String, Long>> get() = links
    private var blocksRead = 0
    private val linkCounts = HashMap<Long, Int>()
    private class Attr(val id: Long, val name: String, val flags: Int, val data: ByteArray)
    private val pendingAttrs = ArrayList<Attr>()
    /** Symbolic link targets (com.apple.fs.symlink), by node id. */
    val symlinkTargets = HashMap<Long, String>()

    private fun block(paddr: Long, what: String): ByteArray {
        val b = ByteArray(blockSize)
        read(paddr * blockSize, b, 0, blockSize)
        if (!checksumOk(b)) throw DmgFormatException("APFS: $what at block $paddr fails its checksum (damaged image, or misread)")
        blocksRead++
        return b
    }

    init {
        // Block 0: the block size (the superblock copy there may be stale, its geometry is not).
        val first = ByteArray(4096)
        read(0, first, 0, 4096)
        if (String(first, 32, 4, Charsets.ISO_8859_1) != "NXSB") throw DmgFormatException("not an APFS container")
        blockSize = le32(first, 36).toInt()
        if (blockSize < 4096 || blockSize > 65536 || (blockSize and (blockSize - 1)) != 0) throw DmgFormatException("APFS: block size $blockSize")
        val sb0 = ByteArray(blockSize)
        read(0, sb0, 0, blockSize)
        val descBlocks = le32(sb0, 104)
        val descBase = le64(sb0, 112)
        if (descBlocks and 0x80000000L != 0L) {
            throw DmgFormatException("APFS: the container's checkpoint area is not one run of blocks: not supported")
        }
        // The current superblock: the valid one with the highest transaction number in the checkpoint descriptor area.
        var sb = if (checksumOk(sb0)) sb0 else null
        for (i in 0 until descBlocks.toInt().coerceAtMost(4096)) {
            val b = ByteArray(blockSize)
            read((descBase + i) * blockSize, b, 0, blockSize)
            if (String(b, 32, 4, Charsets.ISO_8859_1) != "NXSB" || !checksumOk(b)) continue
            if (sb == null || le64(b, 16) > le64(sb, 16)) sb = b
        }
        if (sb == null) throw DmgFormatException("APFS: no valid container superblock")
        val xid = le64(sb, 16)
        val containerOmap = omapTree(le64(sb, 160))
        val maxFs = le32(sb, 180).toInt().coerceIn(0, 100)
        val volumes = ArrayList<ByteArray>()
        for (i in 0 until maxFs) {
            val oid = le64(sb, 184 + i * 8)
            if (oid == 0L) continue
            val paddr = omapLookup(containerOmap, oid, xid)
                ?: throw DmgFormatException("APFS: volume $i is not in the container's object map")
            val v = block(paddr, "volume superblock")
            if (String(v, 32, 4, Charsets.ISO_8859_1) != "APSB") throw DmgFormatException("APFS: volume $i has no volume superblock")
            volumes += v
        }
        if (volumes.isEmpty()) throw DmgFormatException("APFS: the container has no volume")
        // A disk image made for a game has one volume. With several, the one that holds files is taken when it is
        // the only such one (the others being empty helpers); otherwise there is no telling which is meant.
        val withFiles = volumes.filter { le64(it, 184) + le64(it, 192) > 0 }
        val vol = when {
            volumes.size == 1 -> volumes[0]
            withFiles.size == 1 -> withFiles[0]
            else -> throw DmgFormatException("APFS: the image holds ${volumes.size} volumes with files: not supported")
        }
        if (le64(vol, 264) and 1L == 0L) throw DmgFormatException("the APFS volume is encrypted: not supported")
        volumeName = String(vol, 704, 256, Charsets.UTF_8).substringBefore('\u0000')
        val hashedNames = le64(vol, 56) and (0x1L or 0x8L) != 0L  // case- or normalisation-insensitive: hashed directory keys
        val volOmap = omapTree(le64(vol, 128))
        val rootOid = le64(vol, 136)
        val rootPaddr = omapLookup(volOmap, rootOid, xid) ?: throw DmgFormatException("APFS: the file-system tree is not in the volume's object map")
        walkFsTree(rootPaddr, volOmap, xid, hashedNames, 0)
        // Names and parents come from the directory entries (an inode's own name field is one of them at best).
        for ((parent, name, child) in links) {
            val n = nodes[child] ?: continue
            val seen = linkCounts[child] ?: 0
            linkCounts[child] = seen + 1
            if (seen == 0) {
                n.parentId = parent
                n.name = name
            }
        }
        for (list in extents.values) list.sortBy { it.logical }
    }

    /** Number of names of a node (more than one: hard links; the first directory entry read names it here). */
    fun names(n: Node): Int = linkCounts[n.id] ?: 0

    // ---------------------------------------------------------------- B-trees

    /** A B-tree node's layout: where its table of contents, keys and values are. */
    private class BNode(val b: ByteArray, blockSize: Int) {
        val flags = le16(b, 32)
        val level = le16(b, 34)
        val count = le32(b, 36).toInt()
        val isLeaf get() = flags and 2 != 0
        val fixed get() = flags and 4 != 0
        private val toc = 56 + le16(b, 40)
        private val keys = toc + le16(b, 42)
        // Values are addressed backwards from the end of the node; a root node ends with a 40-byte tree description.
        private val valuesEnd = blockSize - (if (flags and 1 != 0) 40 else 0)

        fun keyOff(i: Int): Int = keys + le16(b, toc + i * (if (fixed) 4 else 8))
        fun keyLen(i: Int): Int = if (fixed) 0 else le16(b, toc + i * 8 + 2)
        fun valOff(i: Int): Int = valuesEnd - le16(b, toc + i * (if (fixed) 4 else 8) + (if (fixed) 2 else 4))
        fun valLen(i: Int): Int = if (fixed) 0 else le16(b, toc + i * 8 + 6)
    }

    private fun node(paddr: Long, what: String): BNode {
        val n = BNode(block(paddr, what), blockSize)
        if (n.count < 0 || n.count > blockSize / 4) throw DmgFormatException("APFS: $what at block $paddr has ${n.count} records (damaged)")
        return n
    }

    /** An object map: (object id, transaction) -> block, loaded whole (a game's image has a few thousand entries). */
    private class Omap(val oids: LongArray, val xids: LongArray, val paddrs: LongArray)

    private fun omapTree(omapPaddr: Long): Omap {
        val o = block(omapPaddr, "object map")
        val root = le64(o, 48)
        val list = ArrayList<LongArray>()
        fun walk(paddr: Long, depth: Int) {
            if (depth > 16) throw DmgFormatException("APFS: object map too deep (damaged)")
            val n = node(paddr, "object map node")
            for (i in 0 until n.count) {
                val k = n.keyOff(i)
                val v = n.valOff(i)
                if (k + 16 > blockSize || v < 0 || v + 8 > blockSize) throw DmgFormatException("APFS: object map record outside its node")
                if (n.isLeaf) {
                    if (v + 16 > blockSize) throw DmgFormatException("APFS: object map record outside its node")
                    list += longArrayOf(le64(n.b, k), le64(n.b, k + 8), le64(n.b, v + 8))
                } else {
                    walk(le64(n.b, v), depth + 1)  // the object map's own nodes are addressed by block
                }
            }
        }
        walk(root, 0)
        list.sortWith(compareBy<LongArray> { it[0] }.thenBy { it[1] })
        return Omap(LongArray(list.size) { list[it][0] }, LongArray(list.size) { list[it][1] }, LongArray(list.size) { list[it][2] })
    }

    /** The block of object [oid] as of transaction [xid]: its newest entry that is not newer than [xid]. */
    private fun omapLookup(m: Omap, oid: Long, xid: Long): Long? {
        var best: Long? = null
        var lo = 0
        var hi = m.oids.size
        while (lo < hi) {
            val mid = (lo + hi) ushr 1
            if (m.oids[mid] < oid) lo = mid + 1 else hi = mid
        }
        var i = lo
        while (i < m.oids.size && m.oids[i] == oid) {
            if (m.xids[i] <= xid) best = m.paddrs[i]
            i++
        }
        return best
    }

    private fun walkFsTree(paddr: Long, omap: Omap, xid: Long, hashedNames: Boolean, depth: Int) {
        if (depth > 16) throw DmgFormatException("APFS: file-system tree too deep (damaged)")
        val n = node(paddr, "file-system tree node")
        for (i in 0 until n.count) {
            val k = n.keyOff(i)
            val kl = n.keyLen(i)
            val v = n.valOff(i)
            val vl = n.valLen(i)
            if (k < 0 || kl < 8 || k + kl > blockSize || v < 0 || v + vl > blockSize) throw DmgFormatException("APFS: record outside its node (block $paddr)")
            if (!n.isLeaf) {
                val child = omapLookup(omap, le64(n.b, v), xid) ?: throw DmgFormatException("APFS: a tree node is missing from the object map")
                walkFsTree(child, omap, xid, hashedNames, depth + 1)
                continue
            }
            val head = le64(n.b, k)
            val id = head and 0x0FFFFFFFFFFFFFFFL
            when ((head ushr 60).toInt()) {
                3 -> if (vl >= 92) record(id, n.b, v, vl)
                9 -> if (vl >= 18) {
                    // Directory entry: the name follows a 4-byte length-and-hash (hashed keys) or a 2-byte length.
                    val nameOff = k + 8 + (if (hashedNames) 4 else 2)
                    val nameLen = if (hashedNames) (le32(n.b, k + 8) and 0x3FF).toInt() else le16(n.b, k + 8)
                    if (nameLen >= 1 && nameOff + nameLen <= k + kl) {
                        val name = String(n.b, nameOff, nameLen - 1, Charsets.UTF_8)  // the stored name ends with a zero byte
                        links += Triple(id, name, le64(n.b, v))
                    }
                }
                8 -> if (kl >= 16 && vl >= 16) {
                    val len = le64(n.b, v) and 0x00FFFFFFFFFFFFFFL
                    extents.getOrPut(id) { ArrayList() } += Extent(le64(n.b, k + 8), len, le64(n.b, v + 8))
                }
                4 -> if (kl >= 10 && vl >= 4) {
                    val nameLen = le16(n.b, k + 8)
                    if (nameLen < 1 || k + 10 + nameLen > k + kl) continue
                    val name = String(n.b, k + 10, nameLen - 1, Charsets.UTF_8)
                    val flags = le16(n.b, v)
                    val dataLen = le16(n.b, v + 2)
                    if (v + 4 + dataLen > v + vl) continue
                    pendingAttrs += Attr(id, name, flags, n.b.copyOfRange(v + 4, v + 4 + dataLen))
                }
            }
        }
        if (depth == 0) attachAttrs()
    }

    private fun attachAttrs() {
        for (a in pendingAttrs) {
            val n = nodes[a.id] ?: continue
            val embedded = a.flags and 2 != 0
            when (a.name) {
                "com.apple.decmpfs" -> if (embedded) n.decmpfs = a.data
                "com.apple.ResourceFork" -> if (embedded) {
                    n.resourceInline = a.data
                    n.resourceSize = a.data.size.toLong()
                } else if (a.data.size >= 16) {
                    // A stream: its id, then the stream's description (size first).
                    n.resourceStream = le64(a.data, 0)
                    n.resourceSize = le64(a.data, 8)
                }
                "com.apple.fs.symlink" -> if (embedded) symlinkTargets[a.id] = String(a.data, Charsets.UTF_8).substringBefore('\u0000')
            }
        }
        pendingAttrs.clear()
    }

    /** An inode record: mode, flags, the stream that holds its data and that stream's size (an extended field). */
    private fun record(id: Long, b: ByteArray, v: Int, vl: Int) {
        val parent = le64(b, v)
        val privateId = le64(b, v + 8)
        val bsdFlags = le32(b, v + 68).toInt()
        val mode = le16(b, v + 80)
        var size = 0L
        var name = ""
        // Extended fields: a count and a used size, then (type, flags, size) per field, then the fields' data, each
        // padded to 8 bytes. Type 8 = the data stream (its size first), type 4 = the name.
        if (vl >= 96) {
            val count = le16(b, v + 92)
            var data = v + 96 + count * 4
            for (i in 0 until count) {
                val type = b[v + 96 + i * 4].toInt() and 0xFF
                val len = le16(b, v + 96 + i * 4 + 2)
                if (data + len > v + vl) break
                if (type == 8 && len >= 8) size = le64(b, data)
                if (type == 4 && len >= 1) name = String(b, data, len - 1, Charsets.UTF_8)
                data += (len + 7) and 7.inv()
            }
        }
        nodes[id] = Node(id, parent, name, mode, bsdFlags, privateId, size)
    }

    // ---------------------------------------------------------------- files

    /** Path from the volume's root ("Game.app/Contents/Info.plist"); the root folder (id 2) is "". */
    fun path(n: Node): String {
        val parts = ArrayList<String>()
        var cur: Node? = n
        var guard = 0
        while (cur != null && cur.id != ROOT_ID && guard++ < 256) {
            parts += cur.name
            cur = nodes[cur.parentId]
        }
        return parts.asReversed().joinToString("/")
    }

    /** Where a file's data is: (byte of the partition, length, offset in the file), holes left out, cut to the size. */
    fun pieces(streamId: Long, size: Long): List<Triple<Long, Long, Long>> {
        val out = ArrayList<Triple<Long, Long, Long>>()
        for (e in extents[streamId] ?: emptyList()) {
            if (e.logical >= size) break
            val len = minOf(e.length, size - e.logical)
            if (e.physBlock != 0L && len > 0) out += Triple(e.physBlock * blockSize, len, e.logical)
        }
        return out
    }

    /** A whole stream in memory (resource forks, small files). */
    fun readStream(streamId: Long, size: Long): ByteArray {
        if (size > MAX_IN_MEMORY) throw DmgFormatException("APFS: a stream of ${size / (1024 * 1024)} MiB is too large to hold in memory")
        val out = ByteArray(size.toInt())
        for ((vol, len, off) in pieces(streamId, size)) read(vol, out, off.toInt(), len.toInt())
        return out
    }

    /** [len] bytes of a stream from [pos]; what the volume does not store reads as zeros. */
    fun readStreamAt(streamId: Long, size: Long, pos: Long, buf: ByteArray, off: Int, len: Int) {
        if (pos < 0 || len < 0 || pos + len > size) throw DmgFormatException("APFS: read past the end of a stream")
        java.util.Arrays.fill(buf, off, off + len, 0)
        for (e in extents[streamId] ?: emptyList()) {
            if (e.logical >= pos + len) break
            val a = maxOf(pos, e.logical)
            val b = minOf(pos + len, e.logical + e.length)
            if (b <= a || e.physBlock == 0L) continue
            read(e.physBlock * blockSize + (a - e.logical), buf, off + (a - pos).toInt(), (b - a).toInt())
        }
    }

    /** A compressed file's resource fork, read by position (it is not held whole), or null when the file has none. */
    fun resourceForkOf(n: Node): Decmpfs.Fork? {
        n.resourceInline?.let { return Decmpfs.BytesFork(it) }
        if (n.resourceStream == 0L) return null
        return object : Decmpfs.Fork {
            override val size: Long get() = n.resourceSize
            override fun read(pos: Long, buf: ByteArray, off: Int, len: Int) = readStreamAt(n.resourceStream, n.resourceSize, pos, buf, off, len)
        }
    }

    companion object {
        const val ROOT_ID = 2L
        private const val MAX_IN_MEMORY = 512L * 1024 * 1024

        internal fun le16(b: ByteArray, p: Int): Int = (b[p].toInt() and 0xFF) or ((b[p + 1].toInt() and 0xFF) shl 8)
        internal fun le32(b: ByteArray, p: Int): Long =
            (b[p].toLong() and 0xFF) or ((b[p + 1].toLong() and 0xFF) shl 8) or
                ((b[p + 2].toLong() and 0xFF) shl 16) or ((b[p + 3].toLong() and 0xFF) shl 24)
        internal fun le64(b: ByteArray, p: Int): Long = le32(b, p) or (le32(b, p + 4) shl 32)

        /** Fletcher-64 of an APFS object: over everything behind the 8-byte checksum field, compared with that field. */
        fun checksumOk(b: ByteArray): Boolean {
            var s1 = 0L
            var s2 = 0L
            var p = 8
            while (p + 4 <= b.size) {
                s1 = (s1 + le32(b, p)) % 0xFFFFFFFFL
                s2 = (s2 + s1) % 0xFFFFFFFFL
                p += 4
            }
            val c1 = 0xFFFFFFFFL - ((s1 + s2) % 0xFFFFFFFFL)
            val c2 = 0xFFFFFFFFL - ((s1 + c1) % 0xFFFFFFFFL)
            return le32(b, 0) == c1 && le32(b, 4) == c2
        }
    }
}
