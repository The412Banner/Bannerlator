package com.K1rAQu.Machlator

import org.tukaani.xz.BasicArrayCache
import org.tukaani.xz.MemoryLimitException
import org.tukaani.xz.SingleXZInputStream
import java.io.ByteArrayInputStream
import java.io.Closeable
import java.io.File
import java.io.IOException
import java.text.Normalizer
import java.util.zip.Inflater

/**
 * Reading a macOS disk image (.dmg) without mounting it: Android cannot mount one without root, so the launcher reads
 * the image itself and copies the game's .app out of it. No Android classes here: tests/test_dmg runs this file on the PC
 * (LZMA chunks are unpacked by XZ for Java, which the launcher carries for Steam's downloads: tools/steam_libs.py).
 *
 * Two layers, both written from Apple's published formats and checked against a real image (Stray 1.5: UDIF version
 * 4, zlib and raw chunks, one HFS+ volume of 8 GiB):
 *  - [DmgImage]: the UDIF container. A 512-byte "koly" trailer at the end of the file points at an XML property list;
 *    its resource-fork/blkx entries are the partitions, each a table ("mish") of chunks: a run of 512-byte sectors of
 *    the partition and where its bytes are in the file (stored raw, packed with zlib, LZFSE or LZMA, or not stored:
 *    zeros).
 *  - [HfsVolume]: the HFS+ file system inside the largest partition: the volume header, the catalog B-tree (every
 *    folder and file with its data fork's extents) and the extents-overflow B-tree (files in more than 8 pieces).
 *
 * Not read yet, and said so by name instead of producing wrong files: encrypted images, chunks compressed with ADC or
 * bzip2.
 */
open class DmgFormatException(message: String) : IOException(message)

/**
 * The bytes of one partition, read through its chunk table from an open image file. Works without the image's
 * trailer: the installer keeps the table in its journal and goes on reading after the end of the file is cut off.
 */
class ChunkReader(private val source: ImageSource, chunks: List<DmgImage.Chunk>) {
    private val chunks = chunks.sortedBy { it.sector }
    // The ways the image can be read in, the one in use first ([ImageSource.others]).
    private val ways = (listOf(source) + source.others).toMutableList()
    private val helped = HashMap<ImageSource, Int>()
    // One decompressed chunk is kept: reads of a file run through a chunk in order.
    private var cachedChunk: DmgImage.Chunk? = null
    private var cachedData = ByteArray(0)
    // The LZMA decoder's dictionary (megabytes) goes from one chunk to the next instead of being made anew for each.
    private val xzArrays = BasicArrayCache()

    private fun chunkBytes(c: DmgImage.Chunk): ByteArray = if (cachedChunk === c) cachedData else inAnyWay { w ->
        try {
            unpacked(c, w)
        } catch (e: DmgFormatException) {
            // Where in the file: whether a copy of the image is damaged can then be looked up against another copy of it.
            throw DmgFormatException("${e.message} (${c.length} bytes at byte ${c.offset} of the image)")
        }
    }

    /**
     * Does [read] with the way in use; where that fails, or gives bytes that do not unpack, with the others. A way that
     * helped out [SWITCH_AFTER] times is used from then on. The error thrown is that of the first way.
     */
    private fun <T> inAnyWay(read: (ImageSource) -> T): T {
        var first: IOException? = null
        for (w in ways.toList()) {
            try {
                val r = read(w)
                first?.let { e ->
                    val n = (helped[w] ?: 0) + 1
                    helped[w] = n
                    if (n <= SWITCH_AFTER) source.note("${ways[0].way} failed (${e.message}), ${w.way} gave it" + if (n == SWITCH_AFTER) ": used from now on" else "")
                    if (n == SWITCH_AFTER) {
                        ways.remove(w)
                        ways.add(0, w)
                        helped.clear()
                    }
                }
                return r
            } catch (e: IOException) {
                if (first == null) first = e
            }
        }
        throw first!!
    }

    private fun unpacked(c: DmgImage.Chunk, way: ImageSource): ByteArray {
        val outLen = c.sectors * DmgImage.SECTOR
        if (outLen > MAX_COMPRESSED_CHUNK) throw DmgFormatException("a compressed chunk of ${outLen / (1024 * 1024)} MiB: too large")
        val comp = ByteArray(c.length.toInt())
        readSteadily(way, c.offset, comp, 0, comp.size)
        val out = ByteArray(outLen.toInt())
        if (c.type == DmgImage.CHUNK_LZMA) {
            unpackXz(comp, out)
            cachedChunk = c
            cachedData = out
            return out
        }
        if (c.type == DmgImage.CHUNK_LZFSE) {
            val n = try {
                Lzfse.decode(comp, 0, comp.size, out)
            } catch (e: Lzfse.FormatException) {
                throw DmgFormatException("an LZFSE chunk could not be unpacked: ${e.message}")
            }
            if (n != out.size) throw DmgFormatException("an LZFSE chunk unpacked to $n bytes instead of ${out.size}")
            cachedChunk = c
            cachedData = out
            return out
        }
        val inf = Inflater()
        try {
            inf.setInput(comp)
            var n = 0
            while (n < out.size && !inf.finished()) {
                val k = inf.inflate(out, n, out.size - n)
                if (k == 0 && (inf.needsInput() || inf.needsDictionary())) break
                n += k
            }
            if (n != out.size) throw DmgFormatException("a zlib chunk unpacked to $n bytes instead of ${out.size}: the image is damaged")
            // The stream's own checksum is behind its last byte: compared only when it is read to its end.
            val over = ByteArray(1)
            while (!inf.finished()) if (inf.inflate(over) == 0 && (inf.needsInput() || inf.needsDictionary())) break
        } catch (e: java.util.zip.DataFormatException) {
            throw DmgFormatException("a zlib chunk is damaged: ${e.message}")
        } finally {
            inf.end()
        }
        cachedChunk = c
        cachedData = out
        return out
    }

    /**
     * An LZMA chunk is an .xz stream (hdiutil's format ULMO; 7-Zip's reader of these images takes it as that too). It is
     * read to its end, where its own checksums are compared.
     */
    private fun unpackXz(comp: ByteArray, out: ByteArray) {
        val src = ByteArrayInputStream(comp)
        var n = 0
        try {
            while (n < out.size && src.available() > 0) {
                SingleXZInputStream(src, XZ_MEMORY_KIB, true, xzArrays).use { xz ->
                    while (n < out.size) {
                        val k = xz.read(out, n, out.size - n)
                        if (k < 0) break
                        n += k
                    }
                    if (n == out.size && xz.read() >= 0) throw DmgFormatException("an LZMA chunk holds more than ${out.size} bytes: the image is damaged")
                }
            }
        } catch (e: DmgFormatException) {
            throw e
        } catch (e: MemoryLimitException) {
            throw DmgFormatException("an LZMA chunk needs ${e.memoryNeeded / 1024} MiB of memory to unpack: too much")
        } catch (e: IOException) {  // the bytes are in memory: only their contents can be at fault
            throw DmgFormatException("an LZMA chunk is damaged: ${e.message ?: e.javaClass.simpleName}")
        }
        if (n != out.size) throw DmgFormatException("an LZMA chunk unpacked to $n bytes instead of ${out.size}: the image is damaged")
    }

    /** The chunk that holds byte [pos] of the partition (binary search over the sorted table). */
    fun chunkAt(pos: Long): DmgImage.Chunk? {
        val sector = pos / DmgImage.SECTOR
        var lo = 0
        var hi = chunks.size - 1
        while (lo <= hi) {
            val mid = (lo + hi) ushr 1
            val c = chunks[mid]
            when {
                sector < c.sector -> hi = mid - 1
                sector >= c.sector + c.sectors -> lo = mid + 1
                else -> return c
            }
        }
        return null
    }

    /** Reads [len] bytes of the partition from byte [pos]. Sectors no chunk covers read as zeros. */
    @Synchronized
    fun read(pos: Long, buf: ByteArray, off: Int, len: Int) {
        var p = pos
        var o = off
        var left = len
        while (left > 0) {
            val c = chunkAt(p)
            if (c == null) {
                // A gap in the table: zeros up to the next sector boundary.
                val n = minOf(left.toLong(), DmgImage.SECTOR - p % DmgImage.SECTOR).toInt()
                java.util.Arrays.fill(buf, o, o + n, 0)
                p += n; o += n; left -= n
                continue
            }
            val inChunk = p - c.sector * DmgImage.SECTOR
            val n = minOf(left.toLong(), c.sectors * DmgImage.SECTOR - inChunk).toInt()
            when (c.type) {
                DmgImage.CHUNK_RAW -> {
                    val at = c.offset + inChunk
                    val to = o
                    inAnyWay { w -> readSteadily(w, at, buf, to, n) }
                }
                DmgImage.CHUNK_ZERO, DmgImage.CHUNK_IGNORE -> java.util.Arrays.fill(buf, o, o + n, 0)
                DmgImage.CHUNK_ZLIB, DmgImage.CHUNK_LZFSE, DmgImage.CHUNK_LZMA -> System.arraycopy(chunkBytes(c), inChunk.toInt(), buf, o, n)
                else -> throw DmgImage.unsupportedPacking(c.type)
            }
            p += n; o += n; left -= n
        }
    }

    companion object {
        private const val MAX_COMPRESSED_CHUNK = 256L * 1024 * 1024
        private const val READ_TRIES = 4
        private const val RETRY_MS = 250L
        private const val SWITCH_AFTER = 3
        /** The LZMA decoder's memory, in KiB: enough for the largest dictionary of the xz tool's levels (64 MiB). */
        private const val XZ_MEMORY_KIB = 96 * 1024

        /**
         * Reads from the image file. A USB drive may answer one read with an input/output error and the next one well:
         * such a read is tried again ([READ_TRIES] times in all) before an installation of many gigabytes ends on it.
         */
        internal fun readSteadily(source: ImageSource, at: Long, buf: ByteArray, off: Int, len: Int) {
            for (i in 1..READ_TRIES) try {
                source.read(at, buf, off, len)
                return
            } catch (e: java.io.EOFException) {
                throw DmgFormatException("the image ends before byte ${at + len}: it is cut short")
            } catch (e: IOException) {
                if (i == READ_TRIES) throw IOException("${e.message ?: e} ($len bytes at byte $at of the image, $i tries)", e)
                Thread.sleep(RETRY_MS * i)
            }
        }
    }
}

class DmgImage(val file: File, private val source: ImageSource = FileSource(file)) : Closeable {
    /** A run of sectors of a partition and where its bytes are in the image file ([offset] counts from the file's start). */
    class Chunk(val type: Int, val sector: Long, val sectors: Long, val offset: Long, val length: Long)

    class Partition(val name: String, val firstSector: Long, val sectorCount: Long, val chunks: List<Chunk>,
                    /** CRC-32 of the partition's unpacked bytes as the image states it, or null when it carries none. */
                    val crc32: Long? = null) {
        val size: Long get() = sectorCount * SECTOR
    }

    val partitions: List<Partition>

    /** What the trailer and the partition list gave in one way. */
    private class Tables(val partitions: List<Partition>)

    /** The partition list was read but does not parse; [xmlCrc] (CRC-32 of the list as read) goes to the log. */
    private class TablesException(message: String, val xmlCrc: Long) : DmgFormatException(message)

    init {
        // The tables are read in the way in use, and where that fails in the others too ([ImageSource.others]): they are
        // the first bytes read of an image, and one wrong byte in them stops the whole installation (2026-12-15: a 27.8
        // GB image on an NTFS drive ended on "chunk table cut short" while only the chunks were read in other ways).
        val ways = listOf(source) + source.others
        var firstError: IOException? = null
        val failures = ArrayList<String>()
        var got: Tables? = null
        for (w in ways) {
            try {
                got = readTables(w)
                if (firstError != null) source.note("   tables read by ${w.way}; ${source.way} failed (${firstError.message})")
                break
            } catch (e: IOException) {
                if (firstError == null) firstError = e
                if (ways.size > 1) failures += describeFailure(w, e)
            }
        }
        for (line in failures) source.note("   tables, $line")
        partitions = (got ?: throw firstError!!).partitions
    }

    /** One way's failure for the log: the error, the list's CRC-32, and whether a second read of it gave the same. */
    private fun describeFailure(w: ImageSource, e: IOException): String {
        val crc = (e as? TablesException)?.xmlCrc ?: return "${w.way}: ${e.message}"
        val again = try {
            readTables(w)
            "the second read parses"
        } catch (e2: IOException) {
            val crc2 = (e2 as? TablesException)?.xmlCrc
            when {
                crc2 == crc -> "the second read gives the same bytes"
                crc2 == null -> "the second read fails: ${e2.message}"
                else -> "the second read gives other bytes (crc " + java.lang.Long.toHexString(crc2) + ")"
            }
        }
        return "${w.way}: ${e.message}, crc of the list " + java.lang.Long.toHexString(crc) + ", $again"
    }

    private fun readTables(src: ImageSource): Tables {
        val size = src.length()
        if (size < 512) throw DmgFormatException("not a disk image: ${size} bytes")
        val koly = ByteArray(512)
        ChunkReader.readSteadily(src, size - 512, koly, 0, koly.size)
        if (String(koly, 0, 4, Charsets.ISO_8859_1) != "koly") {
            // An encrypted image starts with "encrcdsa" (version 2) or ends with "cdsaencr" (version 1).
            val head = ByteArray(8)
            ChunkReader.readSteadily(src, 0, head, 0, head.size)
            val enc = String(head, Charsets.ISO_8859_1) == "encrcdsa" || String(koly, 512 - 8, 8, Charsets.ISO_8859_1) == "cdsaencr"
            throw DmgFormatException(if (enc) "the image is encrypted (it asks for a password on a Mac): not supported"
            else "no UDIF trailer: not a .dmg disk image, or the file is cut short")
        }
        // Where the chunk tables' offsets count from (the start of the data fork; 0 in every image seen).
        val dataOffset = be64(koly, 24)
        val xmlOffset = be64(koly, 216)
        val xmlLength = be64(koly, 224)
        if (xmlOffset <= 0 || xmlLength <= 0 || xmlLength > 64L * 1024 * 1024 || xmlOffset + xmlLength > size) {
            throw DmgFormatException("the image has no partition list (XML at $xmlOffset, $xmlLength bytes)")
        }
        val xml = ByteArray(xmlLength.toInt())
        ChunkReader.readSteadily(src, xmlOffset, xml, 0, xml.size)
        val xmlCrc = java.util.zip.CRC32().also { it.update(xml) }.value
        try {
            val top = try {
                Plist.parseDict(xml)
            } catch (e: Exception) {
                throw DmgFormatException("the image's partition list is unreadable: ${e.message}")
            }
            val blkx = ((top["resource-fork"] as? Map<*, *>)?.get("blkx") as? List<*>)
                ?: throw DmgFormatException("the image's partition list has no blkx entries")
            return Tables(blkx.mapNotNull { e ->
                val m = e as? Map<*, *> ?: return@mapNotNull null
                val data = m["Data"] as? ByteArray ?: return@mapNotNull null
                parseMish(m["Name"] as? String ?: "", data, dataOffset)
            })
        } catch (e: DmgFormatException) {
            throw TablesException("${e.message} (partition list: $xmlLength bytes at byte $xmlOffset)", xmlCrc)
        }
    }

    private fun parseMish(name: String, d: ByteArray, dataOffset: Long): Partition? {
        if (d.size < 204 || String(d, 0, 4, Charsets.ISO_8859_1) != "mish") return null
        val firstSector = be64(d, 8)
        val sectorCount = be64(d, 16)
        val partDataOffset = be64(d, 24)
        val count = be32(d, 200).toInt()
        if (count < 0 || 204L + count.toLong() * 40 > d.size) {
            // The numbers tell a wrong count (one bad byte) from a table that really ends early.
            throw DmgFormatException("partition '$name': chunk table cut short ($count chunks need ${204L + count.toLong() * 40} bytes, " +
                "the table has ${d.size})")
        }
        val chunks = ArrayList<Chunk>(count)
        for (i in 0 until count) {
            val p = 204 + i * 40
            val type = be32(d, p).toInt()
            if (type == CHUNK_END || type == CHUNK_COMMENT) continue
            chunks += Chunk(type, be64(d, p + 8), be64(d, p + 16), dataOffset + partDataOffset + be64(d, p + 24), be64(d, p + 32))
        }
        chunks.sortBy { it.sector }
        // The partition's checksum: type 2 = CRC-32, 32 bits.
        val crc = if (be32(d, 64) == 2L && be32(d, 68) == 32L) be32(d, 72) else null
        return Partition(name, firstSector, sectorCount, chunks, crc)
    }

    /** The partition that holds the files: the largest one (the others are the partition map and an EFI stub). */
    fun mainPartition(): Partition = partitions.maxByOrNull { it.sectorCount }
        ?: throw DmgFormatException("the image has no partitions")

    private val readers = HashMap<Partition, ChunkReader>()

    /** Reads [len] bytes of the partition from byte [pos]. Sectors no chunk covers read as zeros. */
    fun read(part: Partition, pos: Long, buf: ByteArray, off: Int, len: Int) =
        synchronized(readers) { readers.getOrPut(part) { ChunkReader(source, part.chunks) } }.read(pos, buf, off, len)

    /**
     * Unpacks the whole partition and compares its CRC-32 with the one the image states: proof, for this very image,
     * that every chunk unpacks to what its maker packed. Returns null when the image carries no CRC-32, else whether
     * it matches. [progress] gets (bytes done, bytes in all); [stop] ends the pass early (the result is then null).
     */
    fun verifyChecksum(part: Partition, progress: (Long, Long) -> Unit = { _, _ -> }, stop: () -> Boolean = { false }): Boolean? {
        val want = part.crc32 ?: return null
        // What the checksum covers was measured on a real image (Stray 1.5, three ways of counting against the stored
        // value): the sectors of every chunk in sector order, zeros for "zero" chunks, and nothing for "ignore" chunks.
        val crc = java.util.zip.CRC32()
        val buf = ByteArray(4 * 1024 * 1024)
        val total = part.chunks.filter { it.type != CHUNK_IGNORE }.sumOf { it.sectors } * SECTOR
        var done = 0L
        for (c in part.chunks) {
            if (c.type == CHUNK_IGNORE) continue
            var pos = c.sector * SECTOR
            val end = pos + c.sectors * SECTOR
            while (pos < end) {
                if (stop()) return null
                val n = minOf(buf.size.toLong(), end - pos).toInt()
                read(part, pos, buf, 0, n)
                crc.update(buf, 0, n)
                pos += n
                done += n
                progress(done, total)
            }
        }
        return crc.value == want
    }

    override fun close() = source.close()

    companion object {
        const val SECTOR = 512L
        const val CHUNK_ZERO = 0
        const val CHUNK_RAW = 1
        const val CHUNK_IGNORE = 2
        const val CHUNK_ZLIB = 0x80000005.toInt()
        const val CHUNK_LZFSE = 0x80000007.toInt()
        const val CHUNK_LZMA = 0x80000008.toInt()

        /** Chunk types whose bytes are in the image file (the others are zeros and take no room there). */
        fun isStored(type: Int): Boolean = type == CHUNK_RAW || type == CHUNK_ZLIB || type == CHUNK_LZFSE || type == CHUNK_LZMA
        /** Every chunk type this reader knows what to do with. */
        fun isSupported(type: Int): Boolean = isStored(type) || type == CHUNK_ZERO || type == CHUNK_IGNORE
        fun unsupportedPacking(type: Int) = DmgFormatException("the image is packed with ${chunkTypeName(type)}: not supported yet " +
            "(zlib, LZFSE, LZMA and unpacked images are)")
        const val CHUNK_COMMENT = 0x7FFFFFFE
        const val CHUNK_END = 0xFFFFFFFF.toInt()

        fun chunkTypeName(type: Int): String = when (type) {
            CHUNK_ZERO -> "zero"
            CHUNK_RAW -> "raw"
            CHUNK_IGNORE -> "ignore"
            0x80000004.toInt() -> "ADC"
            CHUNK_ZLIB -> "zlib"
            0x80000006.toInt() -> "bzip2"
            CHUNK_LZFSE -> "LZFSE"
            CHUNK_LZMA -> "LZMA"
            else -> "chunk type 0x" + Integer.toHexString(type)
        }

        internal fun be16(b: ByteArray, p: Int): Int = ((b[p].toInt() and 0xFF) shl 8) or (b[p + 1].toInt() and 0xFF)
        internal fun be32(b: ByteArray, p: Int): Long =
            ((b[p].toLong() and 0xFF) shl 24) or ((b[p + 1].toLong() and 0xFF) shl 16) or
                ((b[p + 2].toLong() and 0xFF) shl 8) or (b[p + 3].toLong() and 0xFF)
        internal fun be64(b: ByteArray, p: Int): Long = (be32(b, p) shl 32) or be32(b, p + 4)
    }
}

/**
 * An HFS+ volume read through [read] (bytes of the partition): every folder and file of the catalog, and where each
 * file's data is on the volume.
 */
class HfsVolume(private val read: (pos: Long, buf: ByteArray, off: Int, len: Int) -> Unit) {
    class Extent(val startBlock: Long, val blockCount: Long)

    class Fork(val logicalSize: Long, val totalBlocks: Long, val extents: List<Extent>)

    class Entry(
        val id: Long,
        val parentId: Long,
        val name: String,
        val isDir: Boolean,
        /** Unix mode (type bits and permissions); 0 when the image carries none. */
        val mode: Int,
        /** BSD owner flags; 0x20 = stored with HFS+ compression (its data is not in the data fork). */
        val ownerFlags: Int,
        val data: Fork?,
        val resource: Fork?,
    ) {
        /** A hard-link stub (file type "hlnk", creator "hfs+"): its data is in an inode file elsewhere on the volume. */
        var hardLink = false
            internal set
        /** The com.apple.decmpfs attribute of a file stored with HFS+ compression (null for other files). */
        var decmpfs: ByteArray? = null
            internal set
        /** decmpfs compression type (3 / 4 zlib, 7 / 8 LZVN, 11 / 12 LZFSE; odd = in the attribute, even = in the resource fork), 0 = none. */
        val compressionType: Int get() = decmpfs?.takeIf { it.size >= 16 }?.let { le32(it, 4).toInt() } ?: 0
        /** Size of the file's contents: the data fork, or what a compressed file unpacks to. */
        val contentSize: Long get() = decmpfs?.takeIf { it.size >= 16 }?.let { le32(it, 8) or (le32(it, 12) shl 32) } ?: size
        val isSymlink: Boolean get() = (mode and 0xF000) == 0xA000
        val isCompressed: Boolean get() = (ownerFlags and 0x20) != 0 && decmpfs != null
        val size: Long get() = data?.logicalSize ?: 0
    }

    val blockSize: Int
    val totalBlocks: Long
    val fileCount: Long
    val folderCount: Long
    private val catalog: Fork
    private val extentsFile: Fork
    private val attributesFile: Fork
    /**
     * Extents beyond a fork's first eight: [overflowKey] (file id, fork type 0 = data, 0xFF = resource) -> records in
     * block order. Until 2026-12-09 only data forks were kept, but a compressed file (decmpfs type 4) is read from its
     * resource fork: one with more than eight extents failed to install as "blocks have no extent record".
     */
    private val overflow = HashMap<Long, ArrayList<Pair<Long, List<Extent>>>>()
    private fun overflowKey(fileId: Long, resource: Boolean): Long = (fileId shl 1) or (if (resource) 1L else 0L)
    val entries: List<Entry>
    private val byId = HashMap<Long, Entry>()

    init {
        val h = ByteArray(512)
        read(1024, h, 0, 512)
        val sig = String(h, 0, 2, Charsets.ISO_8859_1)
        if (sig != "H+" && sig != "HX") {
            val probe = ByteArray(64)
            read(0, probe, 0, 64)
            val apfs = String(probe, 32, 4, Charsets.ISO_8859_1) == "NXSB"
            throw DmgFormatException(if (apfs) "the image holds an APFS volume: not supported yet (HFS+ images are)"
            else "the image's main partition is not an HFS+ volume (signature '${sig.filter { it.code in 32..126 }}')")
        }
        fileCount = DmgImage.be32(h, 32)
        folderCount = DmgImage.be32(h, 36)
        blockSize = DmgImage.be32(h, 40).toInt()
        totalBlocks = DmgImage.be32(h, 44)
        if (blockSize < 512 || blockSize > 1 shl 20 || (blockSize and (blockSize - 1)) != 0) {
            throw DmgFormatException("HFS+ volume with block size $blockSize: damaged header")
        }
        extentsFile = fork(h, 192)
        catalog = fork(h, 272)
        attributesFile = fork(h, 352)
        loadOverflow()
        entries = loadCatalog()
        for (e in entries) byId[e.id] = e
        loadCompressionAttributes()
    }

    private fun fork(b: ByteArray, p: Int): Fork {
        val ext = ArrayList<Extent>(8)
        for (i in 0 until 8) {
            val start = DmgImage.be32(b, p + 16 + i * 8)
            val count = DmgImage.be32(b, p + 20 + i * 8)
            if (count != 0L) ext += Extent(start, count)
        }
        return Fork(DmgImage.be64(b, p), DmgImage.be32(b, p + 12), ext)
    }

    /** Every extent of a fork: the eight of its record, then the overflow records while blocks are missing. */
    fun allExtents(fileId: Long, f: Fork, resource: Boolean = false): List<Extent> {
        var have = f.extents.sumOf { it.blockCount }
        if (have >= f.totalBlocks) return f.extents
        val out = ArrayList(f.extents)
        for ((startBlock, ext) in overflow[overflowKey(fileId, resource)] ?: emptyList()) {
            if (startBlock != have) continue
            out += ext
            have += ext.sumOf { it.blockCount }
            if (have >= f.totalBlocks) break
        }
        if (have < f.totalBlocks) throw DmgFormatException("file $fileId: ${f.totalBlocks - have} blocks have no extent record (damaged volume)")
        return out
    }

    /** Reads bytes of a fork given its complete extent list. */
    private fun readFork(extents: List<Extent>, pos: Long, buf: ByteArray, off: Int, len: Int) {
        var skip = pos
        var o = off
        var left = len
        for (e in extents) {
            val bytes = e.blockCount * blockSize
            if (skip >= bytes) {
                skip -= bytes
                continue
            }
            val n = minOf(left.toLong(), bytes - skip).toInt()
            read(e.startBlock * blockSize + skip, buf, o, n)
            o += n; left -= n; skip = 0
            if (left == 0) return
        }
        if (left > 0) throw DmgFormatException("read past the end of a fork")
    }

    /** Calls [onRecord] (node bytes, record offset, record length) for every record of every leaf node of a B-tree. */
    private fun walkLeaves(extents: List<Extent>, what: String, onRecord: (ByteArray, Int, Int) -> Unit) {
        if (extents.isEmpty()) return
        val head = ByteArray(512)
        readFork(extents, 0, head, 0, 512)
        val nodeSize = DmgImage.be16(head, 32)
        var node = DmgImage.be32(head, 14 + 10)  // firstLeafNode
        if (nodeSize < 512 || (nodeSize and (nodeSize - 1)) != 0) throw DmgFormatException("$what: node size $nodeSize (damaged)")
        val buf = ByteArray(nodeSize)
        var guard = 0
        while (node != 0L) {
            if (++guard > 50_000_000) throw DmgFormatException("$what: leaf chain does not end (damaged)")
            readFork(extents, node * nodeSize, buf, 0, nodeSize)
            val kind = buf[8].toInt()
            val count = DmgImage.be16(buf, 10)
            if (kind != -1) throw DmgFormatException("$what: node $node is not a leaf (kind $kind)")
            for (i in 0 until count) {
                val start = DmgImage.be16(buf, nodeSize - 2 * (i + 1))
                val end = DmgImage.be16(buf, nodeSize - 2 * (i + 2))
                if (start < 14 || end > nodeSize || end <= start) throw DmgFormatException("$what: record offsets of node $node are damaged")
                onRecord(buf, start, end - start)
            }
            node = DmgImage.be32(buf, 0)
        }
    }

    private fun loadOverflow() {
        walkLeaves(extentsFile.extents, "extents tree") { b, p, len ->
            val keyLen = DmgImage.be16(b, p)
            if (keyLen < 10 || len < 2 + keyLen + 64) return@walkLeaves
            val forkType = b[p + 2].toInt() and 0xFF
            val fileId = DmgImage.be32(b, p + 4)
            val startBlock = DmgImage.be32(b, p + 8)
            if (forkType != 0 && forkType != 0xFF) return@walkLeaves
            val d = p + 2 + keyLen
            val ext = ArrayList<Extent>(8)
            for (i in 0 until 8) {
                val count = DmgImage.be32(b, d + i * 8 + 4)
                if (count != 0L) ext += Extent(DmgImage.be32(b, d + i * 8), count)
            }
            overflow.getOrPut(overflowKey(fileId, forkType == 0xFF)) { ArrayList() } += startBlock to ext
        }
        for (list in overflow.values) list.sortBy { it.first }
    }

    private fun loadCatalog(): List<Entry> {
        val catExtents = allExtents(4, catalog)  // the catalog file's own id is 4
        val out = ArrayList<Entry>()
        walkLeaves(catExtents, "catalog") { b, p, len ->
            val keyLen = DmgImage.be16(b, p)
            if (keyLen < 6 || 2 + keyLen > len) return@walkLeaves
            val parent = DmgImage.be32(b, p + 2)
            val nameLen = DmgImage.be16(b, p + 6)
            if (8 + nameLen * 2 > 2 + keyLen + 1) return@walkLeaves
            val chars = CharArray(nameLen) { DmgImage.be16(b, p + 8 + it * 2).toChar() }
            // Keys are padded to an even length.
            val d = p + 2 + keyLen + (keyLen and 1)
            if (d + 2 > p + len) return@walkLeaves
            val type = DmgImage.be16(b, d)
            // HFS+ stores names decomposed and '/' as ':'; paths on Android are composed.
            val name = Normalizer.normalize(String(chars), Normalizer.Form.NFC).replace('/', ':')
            when (type) {
                1 -> if (d + 88 <= p + len) {
                    out += Entry(DmgImage.be32(b, d + 8), parent, name, true, DmgImage.be16(b, d + 42), b[d + 41].toInt() and 0xFF, null, null)
                }
                2 -> if (d + 248 <= p + len) {
                    out += Entry(DmgImage.be32(b, d + 8), parent, name, false, DmgImage.be16(b, d + 42), b[d + 41].toInt() and 0xFF,
                        fork(b, d + 88), fork(b, d + 168)).also {
                        // Finder info of the file record: type and creator.
                        it.hardLink = String(b, d + 48, 8, Charsets.ISO_8859_1) == "hlnkhfs+"
                    }
                }
            }
        }
        return out
    }

    /**
     * The com.apple.decmpfs attributes (attributes B-tree, inline records): which files are stored with HFS+
     * compression, how, and how large they are unpacked. A small file's packed bytes are in the attribute itself.
     */
    private fun loadCompressionAttributes() {
        if (attributesFile.totalBlocks == 0L) return
        walkLeaves(allExtents(8, attributesFile), "attributes tree") { b, p, len ->  // the attributes file's id is 8
            val keyLen = DmgImage.be16(b, p)
            if (keyLen < 12 || 2 + keyLen > len) return@walkLeaves
            val fileId = DmgImage.be32(b, p + 4)
            val nameLen = DmgImage.be16(b, p + 12)
            if (14 + nameLen * 2 > 2 + keyLen) return@walkLeaves
            val name = String(CharArray(nameLen) { DmgImage.be16(b, p + 14 + it * 2).toChar() })
            if (name != "com.apple.decmpfs") return@walkLeaves
            val d = p + 2 + keyLen + (keyLen and 1)
            if (d + 16 > p + len || DmgImage.be32(b, d) != 0x10L) return@walkLeaves  // inline data records only
            val size = DmgImage.be32(b, d + 12).toInt()
            if (size < 16 || d + 16 + size > p + len) return@walkLeaves
            byId[fileId]?.decmpfs = b.copyOfRange(d + 16, d + 16 + size)
        }
    }

    /** Path of an entry from the volume's root ("Stray.app/Contents/Info.plist"); the root folder (id 2) is "". */
    fun path(e: Entry): String {
        val parts = ArrayList<String>()
        var cur: Entry? = e
        var guard = 0
        while (cur != null && cur.id != ROOT_ID && guard++ < 256) {
            parts += cur.name
            cur = byId[cur.parentId]
        }
        return parts.asReversed().joinToString("/")
    }

    fun children(dirId: Long): List<Entry> = entries.filter { it.parentId == dirId }

    /** Every file and folder under [dir] (not [dir] itself). */
    fun descendants(dir: Entry): List<Entry> {
        val kids = HashMap<Long, ArrayList<Entry>>()
        for (e in entries) kids.getOrPut(e.parentId) { ArrayList() } += e
        val out = ArrayList<Entry>()
        val stack = ArrayDeque<Long>()
        stack += dir.id
        while (stack.isNotEmpty()) {
            for (k in kids[stack.removeLast()] ?: continue) {
                out += k
                if (k.isDir) stack += k.id
            }
        }
        return out
    }

    /** The .app bundles of the volume that are not inside another bundle: folders named *.app with Contents/Info.plist. */
    fun appBundles(): List<Entry> {
        val apps = entries.filter { it.isDir && it.name.endsWith(".app", ignoreCase = true) }
        val withPlist = apps.filter { app ->
            val contents = entries.firstOrNull { it.parentId == app.id && it.isDir && it.name == "Contents" } ?: return@filter false
            entries.any { it.parentId == contents.id && !it.isDir && it.name == "Info.plist" }
        }
        return withPlist.filter { app -> withPlist.none { other -> other !== app && path(app).startsWith(path(other) + "/") } }
    }

    /** Reads [len] bytes of a file's data from [pos]. */
    fun readFile(e: Entry, pos: Long, buf: ByteArray, off: Int, len: Int) {
        val f = e.data ?: throw DmgFormatException("'${e.name}' is a folder")
        if (pos + len > f.logicalSize) throw DmgFormatException("read past the end of '${e.name}'")
        readFork(allExtents(e.id, f), pos, buf, off, len)
    }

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
            throw DmgFormatException("$what: damaged compressed data (${e.message})")
        } finally {
            inf.end()
        }
    }

    /**
     * The contents of a file stored with HFS+ compression, unpacked in memory (such files are small: libraries and
     * resources a few megabytes each; the Stray image has twelve, its PhysX / vorbis / ogg libraries, all of type 4).
     * Type 3: zlib in the attribute. Type 4: the resource fork holds a table of 64 KiB blocks, each zlib or stored.
     */
    /** The contents of a file stored with HFS+ compression, to [sink] block by block (see [Decmpfs]). */
    fun unpackTo(e: Entry, sink: (ByteArray, Int, Int) -> Unit) {
        val attr = e.decmpfs ?: throw DmgFormatException("'${e.name}' is not a compressed file")
        Decmpfs.stream(e.name, attr, {
            e.resource?.takeIf { it.logicalSize > 0 }?.let { rf ->
                val extents = allExtents(e.id, rf, resource = true)
                object : Decmpfs.Fork {
                    override val size: Long get() = rf.logicalSize
                    override fun read(pos: Long, buf: ByteArray, off: Int, len: Int) {
                        if (pos < 0 || pos + len > rf.logicalSize) throw DmgFormatException("read past the end of the resource fork of '${e.name}'")
                        readFork(extents, pos, buf, off, len)
                    }
                }
            }
        }, sink)
    }

    /** The same, held in memory (tests; small files). */
    fun unpack(e: Entry): ByteArray {
        if (e.contentSize > MAX_UNPACKED) throw DmgFormatException("'${e.name}': ${e.contentSize / (1024 * 1024)} MiB is too large to hold in memory")
        val out = java.io.ByteArrayOutputStream(e.contentSize.toInt().coerceAtLeast(16))
        unpackTo(e) { b, o, n -> out.write(b, o, n) }
        return out.toByteArray()
    }

    companion object {
        private const val MAX_UNPACKED = 512L * 1024 * 1024
        private const val DECMPFS_BLOCK = 65536
        const val ROOT_ID = 2L
        internal fun le32(b: ByteArray, p: Int): Long =
            (b[p].toLong() and 0xFF) or ((b[p + 1].toLong() and 0xFF) shl 8) or
                ((b[p + 2].toLong() and 0xFF) shl 16) or ((b[p + 3].toLong() and 0xFF) shl 24)
    }
}
