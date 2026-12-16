package com.K1rAQu.Machlator

import java.io.File
import java.io.IOException
import java.io.RandomAccessFile

/**
 * Installs a game from a .dmg disk image: copies the .app out of the image (DmgImage.kt reads it) into a folder.
 * No Android classes here: tests/test_dmg runs this file on the PC.
 *
 * A game's image is as large as the game, and a phone rarely has room for both. So by default the image is used up
 * while it is unpacked ("consuming" mode): the image FILE is worked through from its end towards its start, each
 * stretch of it unpacked into the places of the game's files that it holds, and after every step the file is cut
 * off behind the part already unpacked (cutting a file from its end frees the space at once on every file system;
 * measured on the target phone's shared storage, 2026-12-06). The extra room needed is then one step (64 MiB) plus
 * the image's small compressed files, not the whole game. The order is the image file's, not the volume's: an image's
 * chunks are not stored in the order of the volume's sectors (Stray's image keeps blocks of the volume's start at
 * the file's end), and a walk in volume order could cut next to nothing.
 *
 * Cutting the image cannot be undone, so the installation must survive being stopped at any point (the app killed,
 * the battery flat, the phone restarted):
 *  - before anything is cut, a journal is written and synced: where the image and the game are, the image's chunk
 *    table (the image's own copy is at its end and goes with the first cut), every file with the places of its data
 *    on the volume. From then on the image's own tables are not needed;
 *  - files stored with HFS+ compression are unpacked first, while the image is whole;
 *  - a step is: copy a range of the volume into the game's files, sync those files, write the new position to the
 *    state file (written aside and renamed: the old or the new state, never half of one), and only then cut the
 *    image. Stopped between any two of these, the next start repeats at most one step from data that is still there.
 *
 * With [Plan.keepImage] the image is left as it is (the game then needs room beside it), and nothing asks for the order
 * from the end: it is worked through from its start ([Plan.forward]), so the game's files grow with their data. From the
 * end, a file's last bytes came first, and the file systems of USB drives and memory cards (NTFS, exFAT, FAT) answer a
 * write far behind the end of a file's data by filling everything before it with zeros: gigabytes for one file, inside
 * one write, and then written again with the data.
 */
class DmgInstaller(
    private val journalDir: File,
    /** How an image file is read (on the phone [ImageRoutes]: a USB drive can be read in several ways). */
    private val open: (File) -> ImageSource = { FileSource(it) },
) {
    class InstallException(message: String) : IOException(message)

    class PlanFile(val path: String, val size: Long, val packed: Boolean)

    /** [len] bytes of file [file] at [fileOff], found at byte [vol] of the volume. */
    class Piece(val vol: Long, val len: Long, val file: Int, val fileOff: Long)

    class Plan(
        val image: File,
        val imageSize: Long,
        /** The game's folder (…/Name.app). */
        val dest: File,
        val keepImage: Boolean,
        val chunks: List<DmgImage.Chunk>,
        val files: List<PlanFile>,
        /** Sorted by [Piece.vol]. */
        val pieces: List<Piece>,
        val folders: List<String>,
        /** Links of the bundle that cannot be followed (they are left out; see [BundleLinks]). */
        val skippedLinks: Int,
        /** CRC-32 of the partition as the image states it (null: the image carries none). */
        val partitionCrc: Long?,
        /** Links inside the bundle, made as copies once the files are in place. */
        val links: List<BundleLinks.Link> = emptyList(),
        /** The bundle carries its publisher's list of file hashes (Contents/_CodeSignature/CodeResources). */
        val sealed: Boolean = false,
        /** "path -> target (why)" of the links left out. Known when the plan is made, not kept in the journal. */
        val skipped: List<String> = emptyList(),
        /** Bytes the copies made for links take. Known when the plan is made, not kept in the journal. */
        val linkBytes: Long = 0,
        /** The image is worked through from its start (see the class); false for an installation begun by 0.3.98 or older. */
        val forward: Boolean = keepImage,
    ) {
        val totalBytes: Long get() = files.sumOf { it.size }
        val pieceBytes: Long get() = pieces.sumOf { it.len }
        val packedBytes: Long get() = files.filter { it.packed }.sumOf { it.size }
        /** Free room the installation needs on the image's own volume when the image is used up in place. */
        val consumingRoom: Long get() = consumingRoom(chunks, pieces, packedBytes, linkBytes)
    }

    /**
     * Where an installation stands (the state file). [watermark] is an offset in the image file: everything stored
     * at or behind it is unpacked; with [Plan.forward] everything stored before it. Long.MAX_VALUE: nothing yet.
     */
    class State(var verified: Boolean = false, var smallDone: Boolean = false, var watermark: Long = Long.MAX_VALUE, var cutStarted: Boolean = false,
                var finished: Boolean = false)

    enum class Outcome { DONE, PAUSED }

    private val journalFile = File(journalDir, "install.journal")
    private val stateFile = File(journalDir, "install.state")

    /** What [run] is doing: [PHASE_VERIFY] (the image is checked, nothing is changed) or [PHASE_UNPACK]. */
    @Volatile var phase = PHASE_VERIFY
        private set

    /**
     * Test hook: lets [plan] lay out a consuming installation of an APFS image although [APFS_CONSUMING_VERIFIED] is
     * still false. The test that proves the APFS reader on a copy of a real image sets it; the app never does.
     */
    var allowUnverifiedApfsConsuming = false

    /** What the check of an image before it is used up found ([verifyImage]). */
    class Verified(
        /** The partition against the CRC-32 the image carries; null = the image carries none. */
        val crc: Boolean?,
        /** Files of the bundle compared with the hashes their publisher signed, and their bytes. */
        val sealFiles: Int,
        val sealBytes: Long,
        /** Of those, the ones that differ. */
        val mismatched: List<String>,
        /** Files of the bundle the publisher's list does not cover (their contents are checked by [crc] alone). */
        val unsealedFiles: Int,
        val unsealedBytes: Long,
    )

    /** The result of the last check in [run] (null: none was made in this object's life). */
    @Volatile var lastVerified: Verified? = null
        private set

    /** Links that could not be made as copies at the end of [run] (see [BundleLinks.materialize]). */
    @Volatile var linksNotMade: List<String> = emptyList()
        private set

    /** Test hook: may change the hashes read from the bundle's seal before files are compared with them. */
    var sealHook: ((MutableMap<String, ByteArray>) -> Unit)? = null

    /** Test hook: how much of the image file one step takes ([STEP]). */
    var step: Long = STEP

    /** Test hook: called after a step's data is copied and synced, before the state is written. May throw. */
    var afterCopy: ((watermark: Long) -> Unit)? = null
    /** Test hook: called after the state is written, before the image is cut. May throw. */
    var afterState: ((watermark: Long) -> Unit)? = null

    // ---------------------------------------------------------------- planning (nothing is changed on disk)

    /** What the image holds: its .app bundles (path on the volume, name, size of its files). */
    class Found(
        val volumePath: String,
        val name: String,
        /** Bytes the installed game takes, copies made for links included. */
        val bytes: Long,
        val files: Int,
        val fileSystem: String = "",
        /** Links inside the bundle that are installed as copies, and those that cannot be followed. */
        val links: Int = 0,
        val skipped: List<String> = emptyList(),
        /** The bundle carries its publisher's list of file hashes: the image can be checked against it beforehand. */
        val sealed: Boolean = false,
        /**
         * Free room needed on the image's own volume to install with the image used up in place (-1: not known, the
         * bundle cannot be laid out; [plan] says why). Using an image up frees the image's size and no more: a
         * compressed image holds a game larger than itself, and the difference must be free.
         */
        val consumeRoom: Long = -1,
        val imageBytes: Long = 0,
        /**
         * The processors the bundle's programs are for ("x86_64"), when none of them is for arm64: such a game does not
         * run here. Null when one is, or when that could not be found out.
         */
        val foreignCpu: String? = null,
    )

    fun bundlesIn(image: File): List<Found> = DmgImage(image, open(image)).use { dmg ->
        val part = dmg.mainPartition()
        val fs = ImageFs.open { pos, buf, off, len -> dmg.read(part, pos, buf, off, len) }
        fs.bundles().map { path ->
            val items = fs.itemsUnder(path)
            val files = items.filter { !it.isDir && !it.isSymlink && it.aliasOf == null }
            val links = BundleLinks.resolve(items)
            // Laid out as an installation would be, for the room it needs; what stands in the way of that (a packing
            // this reader does not unpack) is said by plan(), when the player has chosen to install.
            val room = runCatching {
                val lay = layOut(fs, path)
                consumingRoom(part.chunks, lay.pieces, lay.files.filter { it.packed }.sumOf { it.size }, lay.linked.bytes)
            }.getOrDefault(-1L)
            Found(path, path.substringAfterLast('/'), files.sumOf { it.size } + links.bytes, files.size, fs.kind,
                links.links.size, links.skipped, items.any { it.path == SEAL_PATH && !it.isDir }, room, image.length(),
                runCatching { foreignCpu(fs, files) { pos, buf, off, len -> dmg.read(part, pos, buf, off, len) } }.getOrNull())
        }
    }

    /**
     * [Found.foreignCpu]: looks at the start of every file in a Contents/MacOS folder, those of bundles inside included:
     * the program Info.plist names may be a small launcher or a script of another one (MacBundles).
     */
    private fun foreignCpu(fs: ImageFs, files: List<ImageFs.Item>, read: (Long, ByteArray, Int, Int) -> Unit): String? {
        val programs = files.filter { it.size > 8 && it.path.substringBeforeLast('/').let { d -> d == "Contents/MacOS" || d.endsWith("/Contents/MacOS") } }
        if (programs.size > MAX_PROGRAMS) return null
        val cpus = LinkedHashSet<Int>()
        for (p in programs) {
            val head = ByteArray(minOf(p.size, 4096L).toInt())
            if (p.packed) {
                var n = 0
                val enough = object : RuntimeException() {}
                try {
                    fs.unpackTo(p) { b, o, len ->
                        val k = minOf(len, head.size - n)
                        System.arraycopy(b, o, head, n, k)
                        n += k
                        if (n == head.size) throw enough
                    }
                } catch (e: RuntimeException) {
                    if (e !== enough) throw e
                }
            } else {
                for ((vol, len, off) in fs.pieces(p)) if (off < head.size) read(vol, head, off.toInt(), minOf(len, head.size - off).toInt())
            }
            cpus += MachO.probe(head, head.size).cpuTypes
        }
        return if (cpus.isEmpty() || MachO.CPU_ARM64 in cpus) null else cpus.joinToString(" + ") { MachO.cpuName(it) }
    }

    /** The files of a bundle as an installation needs them: where each file's data is, the folders, the links. */
    private class BundleLayout(val files: List<PlanFile>, val pieces: List<Piece>, val folders: List<String>,
                               val linked: BundleLinks.Result, val sealed: Boolean)

    private fun layOut(fs: ImageFs, volumePath: String): BundleLayout {
        val all = fs.itemsUnder(volumePath)
        val files = ArrayList<PlanFile>()
        val pieces = ArrayList<Piece>()
        // Shared storage on Android has no links: those inside the bundle become copies at the end (BundleLinks).
        val linked = BundleLinks.resolve(all)
        for (l in linked.links) {
            checkPath(l.path)
            checkPath(l.target)
        }
        for (e in all) {
            if (e.isDir || e.isSymlink || e.aliasOf != null) continue
            checkPath(e.path)
            if (e.packed) {
                if (e.compressionType !in Decmpfs.SUPPORTED) {
                    throw DmgFormatException("'${e.path}' is stored with compression type ${e.compressionType}: not supported yet")
                }
                files += PlanFile(e.path, e.size, packed = true)
                continue
            }
            val index = files.size
            files += PlanFile(e.path, e.size, packed = false)
            for ((vol, len, off) in fs.pieces(e)) pieces += Piece(vol, len, index, off)
        }
        if (files.map { it.path }.toSet().size != files.size) throw DmgFormatException("the image has two files with the same path")
        pieces.sortBy { it.vol }
        for (i in 1 until pieces.size) {
            if (pieces[i - 1].vol + pieces[i - 1].len > pieces[i].vol) {
                throw DmgFormatException("two files share blocks of the volume (cloned files or a damaged image): not supported")
            }
        }
        val folders = all.filter { it.isDir }.map { it.path }.onEach { checkPath(it) }
        // Shared storage on Android does not tell upper case from lower: two names of the bundle that differ only by
        // case would be one file there, the second written over the first. Refused rather than installed wrong.
        val byLower = HashMap<String, String>()
        for (path in files.map { it.path } + folders + linked.links.map { it.path }) {
            val other = byLower.put(path.lowercase(java.util.Locale.ROOT), path)
            if (other != null && other != path) {
                throw DmgFormatException("'$other' and '$path' differ only by upper and lower case: the phone's storage cannot hold both")
            }
        }
        return BundleLayout(files, pieces, folders, linked, all.any { it.path == SEAL_PATH && !it.isDir })
    }

    /**
     * Reads the image and lays the installation of the bundle at [volumePath] out. Throws [DmgFormatException] for an
     * image this reader cannot unpack correctly (encrypted, an unsupported packing): nothing is started then.
     */
    fun plan(image: File, volumePath: String, destParent: File, keepImage: Boolean): Plan = DmgImage(image, open(image)).use { dmg ->
        val part = dmg.mainPartition()
        val fs = ImageFs.open { pos, buf, off, len -> dmg.read(part, pos, buf, off, len) }
        // Every packing in the image must be one this reader unpacks: found out now, not halfway through.
        part.chunks.firstOrNull { !DmgImage.isSupported(it.type) }?.let { throw DmgImage.unsupportedPacking(it.type) }
        // Reading APFS was written without an image to check it against: until a real one has been unpacked and
        // compared, an APFS image is never used up (a misread file layout would cost the image as well as the game).
        if (fs.kind == "APFS" && !keepImage && !APFS_CONSUMING_VERIFIED && !allowUnverifiedApfsConsuming) {
            throw DmgFormatException("an image with an APFS volume can only be installed with the image kept in this version")
        }
        val lay = layOut(fs, volumePath)
        // An image that is used up must first be proven to unpack correctly. With a checksum in the image that is
        // checked before anything is cut (run); without one only the platform's own zlib is trusted that far.
        if (!keepImage && part.crc32 == null) {
            part.chunks.firstOrNull { it.type == DmgImage.CHUNK_LZFSE || it.type == DmgImage.CHUNK_LZMA }?.let {
                throw DmgFormatException("the image is packed with ${DmgImage.chunkTypeName(it.type)} and carries no checksum to " +
                    "check the unpacking against: it can be installed only with the image kept")
            }
        }
        Plan(image, image.length(), File(destParent, volumePath.substringAfterLast('/')), keepImage, part.chunks, lay.files, lay.pieces,
            lay.folders, lay.linked.skipped.size, part.crc32, lay.linked.links, lay.sealed, lay.linked.skipped, lay.linked.bytes)
    }

    /** A path from the image must stay inside the game's folder. */
    private fun checkPath(rel: String) {
        if (rel.isEmpty() || rel.startsWith("/") || rel.split('/').any { it == ".." || it == "." || it.isEmpty() } || rel.contains('\u0000')) {
            throw DmgFormatException("the image has a file with an unsafe path: '$rel'")
        }
    }

    // ---------------------------------------------------------------- journal and state

    private fun writeSynced(target: File, text: String) {
        val tmp = File(target.parentFile, target.name + ".tmp")
        RandomAccessFile(tmp, "rw").use { r ->
            r.setLength(0)
            r.write(text.toByteArray(Charsets.UTF_8))
            r.fd.sync()
        }
        if (!tmp.renameTo(target)) {
            target.delete()
            if (!tmp.renameTo(target)) throw InstallException("cannot write ${target.name}")
        }
    }

    private fun writeJournal(p: Plan) {
        journalDir.mkdirs()
        val sb = StringBuilder(64 * 1024)
        sb.append(if (p.forward) MAGIC_FORWARD else MAGIC).append('\n')
        sb.append("image ").append(p.image.absolutePath).append('\n')
        sb.append("imageSize ").append(p.imageSize).append('\n')
        sb.append("dest ").append(p.dest.absolutePath).append('\n')
        sb.append("keep ").append(if (p.keepImage) 1 else 0).append('\n')
        sb.append("links ").append(p.skippedLinks).append('\n')
        sb.append("crc ").append(p.partitionCrc?.toString() ?: "-").append('\n')
        sb.append("sealed ").append(if (p.sealed) 1 else 0).append('\n')
        sb.append("chunks ").append(p.chunks.size).append('\n')
        for (c in p.chunks) sb.append(c.type).append(' ').append(c.sector).append(' ').append(c.sectors).append(' ')
            .append(c.offset).append(' ').append(c.length).append('\n')
        sb.append("folders ").append(p.folders.size).append('\n')
        for (f in p.folders) sb.append(escapePath(f)).append('\n')
        sb.append("files ").append(p.files.size).append('\n')
        for (f in p.files) sb.append(if (f.packed) 'Z' else 'P').append(' ').append(f.size).append(' ').append(escapePath(f.path)).append('\n')
        sb.append("pieces ").append(p.pieces.size).append('\n')
        for (x in p.pieces) sb.append(x.vol).append(' ').append(x.len).append(' ').append(x.file).append(' ').append(x.fileOff).append('\n')
        // Each link on two lines: its path, then what it becomes a copy of.
        sb.append("copies ").append(p.links.size).append('\n')
        for (l in p.links) sb.append(escapePath(l.path)).append('\n').append(escapePath(l.target)).append('\n')
        sb.append("end\n")
        writeSynced(journalFile, sb.toString())
    }

    private fun readJournal(): Plan? {
        if (!journalFile.isFile) return null
        return try {
            // Split on '\n' only (readLines also splits on a lone '\r', which a version 3 journal may hold in a path).
            val lines = journalFile.readText(Charsets.UTF_8).split('\n')
            var i = 0
            fun next(): String = lines[i++]
            fun field(name: String): String = next().also { if (!it.startsWith("$name ")) throw InstallException("journal: '$name' expected") }
                .substring(name.length + 1)
            val magic = next()
            if (magic != MAGIC && magic != MAGIC_V3 && magic != MAGIC_FORWARD) return null
            val un: (String) -> String = if (magic != MAGIC_V3) ::unescapePath else { s -> s }
            val image = File(field("image"))
            val imageSize = field("imageSize").toLong()
            val dest = File(field("dest"))
            val keep = field("keep") == "1"
            val links = field("links").toInt()
            val crc = field("crc").toLongOrNull()
            val sealed = field("sealed") == "1"
            val chunks = List(field("chunks").toInt()) {
                val t = next().split(' ')
                DmgImage.Chunk(t[0].toInt(), t[1].toLong(), t[2].toLong(), t[3].toLong(), t[4].toLong())
            }
            val folders = List(field("folders").toInt()) { un(next()) }
            val files = List(field("files").toInt()) {
                val l = next()
                val a = l.indexOf(' ')
                val b = l.indexOf(' ', a + 1)
                PlanFile(un(l.substring(b + 1)), l.substring(a + 1, b).toLong(), l[0] == 'Z')
            }
            val pieces = List(field("pieces").toInt()) {
                val t = next().split(' ')
                Piece(t[0].toLong(), t[1].toLong(), t[2].toInt(), t[3].toLong())
            }
            val copies = List(field("copies").toInt()) {
                val path = un(next())
                BundleLinks.Link(path, un(next()))
            }
            if (next() != "end") return null  // cut short: it was never completed, so nothing was cut either
            Plan(image, imageSize, dest, keep, chunks, files, pieces, folders, links, crc, copies, sealed, forward = magic == MAGIC_FORWARD)
        } catch (e: Exception) {
            null
        }
    }

    private fun writeState(s: State) = writeSynced(stateFile,
        "verified ${if (s.verified) 1 else 0}\nsmall ${if (s.smallDone) 1 else 0}\nwatermark ${s.watermark}\ncut ${if (s.cutStarted) 1 else 0}\nfinished ${if (s.finished) 1 else 0}\n")

    fun readState(): State {
        val s = State()
        if (!stateFile.isFile) return s
        for (l in runCatching { stateFile.readLines() }.getOrDefault(emptyList())) {
            val t = l.split(' ')
            if (t.size != 2) continue
            when (t[0]) {
                "verified" -> s.verified = t[1] == "1"
                "small" -> s.smallDone = t[1] == "1"
                "watermark" -> s.watermark = t[1].toLongOrNull() ?: Long.MAX_VALUE
                "cut" -> s.cutStarted = t[1] == "1"
                "finished" -> s.finished = t[1] == "1"
            }
        }
        return s
    }

    /** An installation that was started and not finished (its journal), or null. */
    fun pending(): Plan? = readJournal()

    /** (bytes of the image unpacked, bytes of the image to unpack) of a started installation, for a progress bar. */
    fun imageProgress(p: Plan, s: State = readState()): Pair<Long, Long> {
        val layout = Layout(p.chunks)
        return layout.unpacked(s.watermark, p.forward) to layout.storedBytes
    }

    /**
     * Forgets a started installation: the journal and what was unpacked so far are deleted. Before the first cut the
     * image is untouched; after it the image is incomplete and is deleted as well (the game cannot be finished from it).
     */
    fun abandon() {
        val p = readJournal()
        val s = readState()
        if (p != null && s.finished) {
            // The game is complete; only the last step (the image and the journal) was cut off by a kill. A cancel
            // then ends that step: the finished game is never deleted as "what was unpacked so far".
            if (!p.keepImage && p.dest.isDirectory) p.image.delete()
        } else if (p != null) {
            p.dest.deleteRecursively()
            if (s.cutStarted && !p.keepImage) p.image.delete()
        }
        journalFile.delete()
        stateFile.delete()
        File(journalDir, journalFile.name + ".tmp").delete()
        File(journalDir, stateFile.name + ".tmp").delete()
    }

    // ---------------------------------------------------------------- the check before an image is used up

    /**
     * Proves, for this very image and before anything is changed, that it unpacks to what its maker put in. One pass
     * over the partition does two checks at once:
     *  - the unpacked partition against the CRC-32 the image carries: every chunk unpacks correctly, the download is whole;
     *  - every file that the bundle's code signature lists with a SHA-256 (Contents/_CodeSignature/CodeResources,
     *    "files2": hashes made by the game's publisher) against that hash, the file's bytes being taken from the places
     *    [plan] says they are at: the same places the unpacking will use. That checks the reading of the file system,
     *    which no checksum of the image covers.
     * Not covered by the second check: files the list leaves out. The main executable, Info.plist and nested bundles
     * (frameworks) are signed by other means, not listed with a hash; their contents rest on the first check alone.
     * A bundle without a signature has no second check at all.
     * Returns null when [stop] asked to end early.
     */
    fun verifyImage(plan: Plan, progress: (Long, Long) -> Unit, stop: () -> Boolean): Verified? = DmgImage(plan.image, open(plan.image)).use { dmg ->
        val part = dmg.mainPartition()
        val read = { pos: Long, buf: ByteArray, off: Int, len: Int -> dmg.read(part, pos, buf, off, len) }
        val fs = ImageFs.open(read)
        val appPath = fs.bundles().firstOrNull { it.substringAfterLast('/') == plan.dest.name }
            ?: throw InstallException("the image no longer holds ${plan.dest.name}")
        val items = fs.itemsUnder(appPath).associateBy { it.path }

        // The publisher's hashes, by bundle-relative path.
        val want = HashMap<String, ByteArray>()
        items[SEAL_PATH]?.takeIf { !it.isDir && !it.isSymlink }?.let { seal ->
            if (seal.size > 64L * 1024 * 1024) throw InstallException("the bundle's signature list is ${seal.size} bytes: too large")
            val bytes = if (seal.packed) fs.unpack(seal) else ByteArray(seal.size.toInt()).also { b ->
                for ((vol, len, off) in fs.pieces(seal)) read(vol, b, off.toInt(), len.toInt())
            }
            val files2 = runCatching { Plist.parseDict(bytes)["files2"] as? Map<*, *> }.getOrNull()
            for ((rel, v) in files2 ?: emptyMap<Any?, Any?>()) {
                val hash = (v as? Map<*, *>)?.get("hash2") as? ByteArray ?: continue
                if (hash.size == 32 && rel is String) want["Contents/$rel"] = hash
            }
        }
        sealHook?.invoke(want)

        val digests = arrayOfNulls<java.security.MessageDigest>(plan.files.size)
        val fed = LongArray(plan.files.size)          // bytes of the file hashed so far
        val outOfOrder = BooleanArray(plan.files.size) // its pieces do not come in the order of the volume: hashed apart
        for (i in plan.files.indices) {
            if (want.containsKey(plan.files[i].path) && !plan.files[i].packed) digests[i] = java.security.MessageDigest.getInstance("SHA-256")
        }
        val zero = ByteArray(1 shl 16)
        fun feedZeros(d: java.security.MessageDigest, count: Long) {
            var left = count
            while (left > 0) {
                val n = minOf(left, zero.size.toLong()).toInt()
                d.update(zero, 0, n)
                left -= n
            }
        }

        // One pass over the partition, chunk by chunk in sector order (what the CRC-32 is made over: every chunk but
        // the "ignore" ones); the bytes that belong to listed files go to those files' hashes on the way.
        val crc = java.util.zip.CRC32()
        val buf = ByteArray(4 * 1024 * 1024)
        val total = part.chunks.filter { it.type != DmgImage.CHUNK_IGNORE }.sumOf { it.sectors } * DmgImage.SECTOR
        var done = 0L
        var pi = 0
        val pieces = plan.pieces
        for (c in part.chunks) {
            var p = c.sector * DmgImage.SECTOR
            val end = p + c.sectors * DmgImage.SECTOR
            val counted = c.type != DmgImage.CHUNK_IGNORE
            while (p < end) {
                if (stop()) return@use null
                val n = minOf(buf.size.toLong(), end - p).toInt()
                while (pi < pieces.size && pieces[pi].vol + pieces[pi].len <= p) pi++
                var hashing = false
                var j = pi
                while (j < pieces.size && pieces[j].vol < p + n) {
                    if (digests[pieces[j].file] != null && !outOfOrder[pieces[j].file]) hashing = true
                    j++
                }
                if (counted || hashing) {
                    read(p, buf, 0, n)
                    if (counted) crc.update(buf, 0, n)
                    j = pi
                    while (j < pieces.size && pieces[j].vol < p + n) {
                        val x = pieces[j++]
                        val d = digests[x.file] ?: continue
                        if (outOfOrder[x.file]) continue
                        val a = maxOf(p, x.vol)
                        val b = minOf(p + n, x.vol + x.len)
                        if (b <= a) continue
                        val at = x.fileOff + (a - x.vol)
                        if (at < fed[x.file]) {
                            outOfOrder[x.file] = true
                            continue
                        }
                        feedZeros(d, at - fed[x.file])  // a part of the file the volume does not store
                        d.update(buf, (a - p).toInt(), (b - a).toInt())
                        fed[x.file] = at + (b - a)
                    }
                }
                p += n
                if (counted) {
                    done += n
                    progress(done, total)
                }
            }
        }

        val mismatched = ArrayList<String>()
        var sealFiles = 0
        var sealBytes = 0L
        for (i in plan.files.indices) {
            val f = plan.files[i]
            val wanted = want[f.path] ?: continue
            if (stop()) return@use null
            val got: ByteArray = when {
                f.packed -> {
                    val item = items[f.path] ?: throw InstallException("the image no longer holds ${f.path}")
                    java.security.MessageDigest.getInstance("SHA-256").also { d -> fs.unpackTo(item) { b, o, n -> d.update(b, o, n) } }.digest()
                }
                outOfOrder[i] -> {
                    // Pieces in the order of the file, each read on its own.
                    val d = java.security.MessageDigest.getInstance("SHA-256")
                    var pos = 0L
                    for (x in pieces.filter { it.file == i }.sortedBy { it.fileOff }) {
                        feedZeros(d, x.fileOff - pos)
                        var o = 0L
                        while (o < x.len) {
                            val n = minOf(buf.size.toLong(), x.len - o).toInt()
                            read(x.vol + o, buf, 0, n)
                            d.update(buf, 0, n)
                            o += n
                        }
                        pos = x.fileOff + x.len
                    }
                    feedZeros(d, f.size - pos)
                    d.digest()
                }
                else -> {
                    val d = digests[i]!!
                    feedZeros(d, f.size - fed[i])
                    d.digest()
                }
            }
            sealFiles++
            sealBytes += f.size
            if (!got.contentEquals(wanted)) mismatched += f.path
        }
        val unsealed = plan.files.filter { !want.containsKey(it.path) }
        Verified(part.crc32?.let { crc.value == it }, sealFiles, sealBytes, mismatched, unsealed.size, unsealed.sumOf { it.size })
    }

    // ---------------------------------------------------------------- running

    /** The chunks that have bytes in the image file (stored as they are, or zlib), in the order of the file. */
    private class Layout(chunks: List<DmgImage.Chunk>) {
        val stored = chunks.filter { DmgImage.isStored(it.type) }.sortedBy { it.offset }
        private val starts = LongArray(stored.size) { stored[it].offset }
        // prefixEnd[i] = the furthest file byte any of the first i + 1 chunks reaches.
        private val prefixEnd = LongArray(stored.size)
        private val prefixBytes = LongArray(stored.size + 1)
        val storedBytes: Long

        init {
            var m = 0L
            for (i in stored.indices) {
                m = maxOf(m, stored[i].offset + stored[i].length)
                prefixEnd[i] = m
                prefixBytes[i + 1] = prefixBytes[i] + stored[i].length
            }
            storedBytes = prefixBytes[stored.size]
        }

        /** Index of the last chunk that starts below file offset [f], or -1. */
        fun lastBelow(f: Long): Int {
            var lo = 0
            var hi = starts.size
            while (lo < hi) {
                val mid = (lo + hi) ushr 1
                if (starts[mid] < f) lo = mid + 1 else hi = mid
            }
            return lo - 1
        }

        /** Bytes of the chunks' data stored below file offset [f]. */
        fun storedBelow(f: Long): Long {
            val i = lastBelow(f)
            if (i < 0) return 0
            val c = stored[i]
            return prefixBytes[i] + minOf(c.length, f - c.offset)
        }

        /** Bytes of the chunks' data unpacked when an installation stands at [f] ([State.watermark]). */
        fun unpacked(f: Long, forward: Boolean): Long = when {
            !forward -> storedBytes - storedBelow(f)
            f == Long.MAX_VALUE -> 0L
            else -> storedBelow(f)
        }

        /** The image file may be cut down to this length once everything stored at or behind [f] is unpacked. */
        fun keep(f: Long): Long {
            val i = lastBelow(f)
            if (i < 0) return 0
            val c = stored[i]
            // The chunk [f] lies inside is unpacked from f on (a chunk stored as it is can be taken in slices);
            // any other chunk must stay whole.
            val inside = c.type == DmgImage.CHUNK_RAW && c.offset + c.length > f
            val below = if (inside) (if (i > 0) prefixEnd[i - 1] else 0L) else prefixEnd[i]
            return maxOf(minOf(f, prefixEnd[i]), below)
        }
    }

    /**
     * Starts [plan] (writes its journal) or goes on with it. [progress] gets (bytes of the image unpacked, bytes to
     * unpack); [stop] is asked between steps: true ends the call with [Outcome.PAUSED], and a later [run] continues.
     */
    fun run(plan: Plan, progress: (Long, Long) -> Unit, stop: () -> Boolean): Outcome {
        val kept = readJournal()
        val forward = (kept ?: plan).forward
        if (kept == null) {
            stateFile.delete()
            if (plan.dest.exists()) throw InstallException("${plan.dest} already exists")
            writeJournal(plan)
        }
        var state = readState()
        if (state.finished) {
            if (plan.dest.isDirectory) {
                // Killed after the game was complete and before the journal went: only that is left to do (the image
                // may be gone already, so nothing below could run).
                return finish(plan, progress)
            }
            state = State()  // the finished game was deleted since: from the beginning, if the image is still there
        }
        if (!plan.image.isFile) throw InstallException("the image ${plan.image} is gone")
        val layout = Layout(plan.chunks)
        if (!plan.keepImage && state.cutStarted) {
            val need = layout.keep(state.watermark)
            if (plan.image.length() < need) {
                throw InstallException("the image is shorter (${plan.image.length()}) than the installation left it ($need): " +
                    "it was changed from outside and the game cannot be completed")
            }
        }
        // 0) Before an image is used up: the whole partition unpacked once and compared with the checksum the image
        // carries. A damaged download, or a chunk this reader unpacks wrongly, is found here, while nothing is changed.
        if (!state.verified) {
            phase = PHASE_VERIFY
            if (!plan.keepImage) {
                val v = verifyImage(plan, progress, stop) ?: return Outcome.PAUSED
                lastVerified = v
                if (v.crc == false) {
                    throw InstallException("the image does not match its own checksum: it is damaged (an incomplete download?) " +
                        "or holds data this version unpacks wrongly. Nothing was changed.")
                }
                if (v.mismatched.isNotEmpty()) {
                    throw InstallException("${v.mismatched.size} of ${v.sealFiles} files read from the image do not match the hashes " +
                        "their publisher signed (first: ${v.mismatched.first()}): the image is damaged, or this version reads its " +
                        "file system wrongly. Nothing was changed.")
                }
            }
            state.verified = true
            writeState(state)
        }
        phase = PHASE_UNPACK
        if (!plan.dest.isDirectory && !plan.dest.mkdirs()) throw InstallException("cannot create ${plan.dest}")
        for (f in plan.folders) File(plan.dest, f).mkdirs()

        // 1) While the image is whole: the files stored with HFS+ compression (their data is in resource forks and
        // attributes, read through the volume's own tables), and every other file created: at its full size (the parts
        // of a file that the image does not store are zeros, and stay as created), or empty where files grow with their
        // data ([Plan.forward]).
        if (!state.smallDone) {
            if (plan.files.any { it.packed }) DmgImage(plan.image, open(plan.image)).use { dmg ->
                val part = dmg.mainPartition()
                val fs = ImageFs.open { pos, buf, off, len -> dmg.read(part, pos, buf, off, len) }
                val appPath = fs.bundles().firstOrNull { it.substringAfterLast('/') == plan.dest.name }
                    ?: throw InstallException("the image no longer holds ${plan.dest.name}")
                val byPath = fs.itemsUnder(appPath).filter { !it.isDir }.associateBy { it.path }
                for (f in plan.files) {
                    if (!f.packed) continue
                    val out = File(plan.dest, f.path)
                    out.parentFile?.mkdirs()
                    val e = byPath[f.path] ?: throw InstallException("the image no longer holds ${f.path}")
                    RandomAccessFile(out, "rw").use { r ->
                        r.setLength(0)
                        fs.unpackTo(e) { b, o, n -> r.write(b, o, n) }
                        if (r.length() != f.size) throw InstallException("${f.path} unpacked to ${r.length()} bytes instead of ${f.size}")
                        r.fd.sync()
                    }
                }
            }
            for (f in plan.files) {
                if (f.packed) continue
                val out = File(plan.dest, f.path)
                out.parentFile?.mkdirs()
                RandomAccessFile(out, "rw").use { r ->
                    r.setLength(if (forward) 0L else f.size)
                    r.fd.sync()
                }
            }
            state.smallDone = true
            writeState(state)
        }
        progress(layout.unpacked(state.watermark, forward), layout.storedBytes)

        // 2) The image file from its end towards its start (from its start, [Plan.forward]): each stretch into the files
        // whose data it holds.
        val buf = ByteArray(COPY_BUFFER)
        // The second opening is for cutting the image off.
        open(plan.image).use { source -> RandomAccessFile(plan.image, if (plan.keepImage) "r" else "rw").use { img ->
            val reader = ChunkReader(source, plan.chunks)
            // Output files stay open across steps (a file's data is mostly in neighbouring chunks); a few at most.
            val outputs = object : LinkedHashMap<Int, RandomAccessFile>(8, 0.75f, true) {
                override fun removeEldestEntry(eldest: MutableMap.MutableEntry<Int, RandomAccessFile>): Boolean {
                    if (size <= 6) return false
                    eldest.value.fd.sync()
                    eldest.value.close()
                    return true
                }
            }
            val touched = HashSet<Int>()
            /** Unpacks bytes [vlo, vhi) of the volume into the files that have data there. */
            fun copyVolumeRange(vlo: Long, vhi: Long) {
                // First piece that ends behind vlo.
                var lo = 0
                var hi = plan.pieces.size
                while (lo < hi) {
                    val mid = (lo + hi) ushr 1
                    if (plan.pieces[mid].vol + plan.pieces[mid].len <= vlo) lo = mid + 1 else hi = mid
                }
                var i = lo
                while (i < plan.pieces.size && plan.pieces[i].vol < vhi) {
                    val x = plan.pieces[i++]
                    val a = maxOf(vlo, x.vol)
                    val b = minOf(vhi, x.vol + x.len)
                    if (b <= a) continue
                    val out = outputs.getOrPut(x.file) { RandomAccessFile(File(plan.dest, plan.files[x.file].path), "rw") }
                    touched += x.file
                    var pos = a
                    while (pos < b) {
                        val n = minOf(buf.size.toLong(), b - pos).toInt()
                        reader.read(pos, buf, 0, n)
                        out.seek(x.fileOff + (pos - x.vol))
                        out.write(buf, 0, n)
                        pos += n
                    }
                }
            }
            /** Whether the image stores anything of file [file] from byte [from] on (else that part is zeros). */
            fun storedFrom(file: Int, from: Long): Boolean = plan.pieces.any { x ->
                if (x.file != file || x.fileOff + x.len <= from) return@any false
                var v = x.vol + maxOf(0L, from - x.fileOff)
                while (v < x.vol + x.len) {
                    val c = reader.chunkAt(v)
                    if (c != null && DmgImage.isStored(c.type)) return@any true
                    v = if (c != null) (c.sector + c.sectors) * DmgImage.SECTOR else (v / DmgImage.SECTOR + 1) * DmgImage.SECTOR
                }
                false
            }
            try {
                if (forward) {
                    var f = if (state.watermark == Long.MAX_VALUE) 0L else state.watermark
                    var ci = layout.stored.indexOfFirst { it.offset + it.length > f }
                    while (ci >= 0 && ci < layout.stored.size) {
                        if (stop()) return Outcome.PAUSED
                        var budget = step
                        while (budget > 0 && ci < layout.stored.size) {
                            val c = layout.stored[ci]
                            val end = c.offset + c.length
                            val vol0 = c.sector * DmgImage.SECTOR
                            if (c.type == DmgImage.CHUNK_RAW) {
                                // Stored as it is: in slices, the place of the last one inside it.
                                val lo = maxOf(c.offset, f)
                                val hi = if (end - lo > budget) lo + maxOf(budget / DmgImage.SECTOR, 1L) * DmgImage.SECTOR else end
                                copyVolumeRange(vol0 + (lo - c.offset), vol0 + (hi - c.offset))
                                budget -= maxOf(hi - lo, 1L)
                                if (hi < end) {
                                    f = hi
                                    continue
                                }
                            } else {
                                copyVolumeRange(vol0, vol0 + c.sectors * DmgImage.SECTOR)
                                budget -= maxOf(c.length, 1L)
                            }
                            ci++
                            f = layout.stored.getOrNull(ci)?.offset ?: end
                        }
                        for (k in touched) outputs[k]?.fd?.sync()
                        touched.clear()
                        afterCopy?.invoke(f)
                        state.watermark = f
                        writeState(state)
                        afterState?.invoke(f)
                        progress(layout.storedBelow(f), layout.storedBytes)
                    }
                    // A file that ends in zeros the image does not store grew no further than its data.
                    for (i in plan.files.indices) {
                        val p = plan.files[i]
                        val out = File(plan.dest, p.path)
                        val have = out.length()
                        if (p.packed || have >= p.size || storedFrom(i, have)) continue
                        RandomAccessFile(out, "rw").use { r ->
                            r.setLength(p.size)
                            r.fd.sync()
                        }
                    }
                } else while (true) {
                    var f = minOf(state.watermark, layout.stored.lastOrNull()?.let { it.offset + it.length } ?: 0L)
                    if (layout.lastBelow(f) < 0) break
                    if (stop()) return Outcome.PAUSED
                    // One step: about STEP bytes of the image file, counted back from f.
                    var budget = step
                    while (budget > 0) {
                        val ci = layout.lastBelow(f)
                        if (ci < 0) break
                        val c = layout.stored[ci]
                        val hi = minOf(c.offset + c.length, f)
                        // A chunk stored as it is can be taken in slices (sector-aligned); a zlib chunk only whole.
                        var lo = c.offset
                        if (c.type == DmgImage.CHUNK_RAW && hi - c.offset > budget) {
                            lo = c.offset + (hi - budget - c.offset) / DmgImage.SECTOR * DmgImage.SECTOR
                        }
                        val vol0 = c.sector * DmgImage.SECTOR
                        if (c.type == DmgImage.CHUNK_RAW) copyVolumeRange(vol0 + (lo - c.offset), vol0 + (hi - c.offset))
                        else copyVolumeRange(vol0, vol0 + c.sectors * DmgImage.SECTOR)
                        budget -= maxOf(hi - lo, 1L)
                        f = lo
                    }
                    for (k in touched) outputs[k]?.fd?.sync()
                    touched.clear()
                    afterCopy?.invoke(f)
                    state.watermark = f
                    val keep = layout.keep(f)
                    val cut = !plan.keepImage && keep < img.length()
                    if (cut) state.cutStarted = true
                    writeState(state)
                    afterState?.invoke(f)
                    if (cut) img.setLength(keep)
                    progress(layout.storedBytes - layout.storedBelow(f), layout.storedBytes)
                }
            } finally {
                for (r in outputs.values) runCatching { r.fd.sync(); r.close() }
            }
        } }

        // 3) Done: every file has its size; the rest of the image and the journal go.
        for (f in plan.files) {
            val out = File(plan.dest, f.path)
            if (out.length() != f.size) throw InstallException("${f.path} is ${out.length()} bytes instead of ${f.size}")
        }
        // Links of the bundle, as copies of what they point at. Made anew on every pass through here, so a run that was
        // stopped in the middle leaves nothing half-copied.
        linksNotMade = BundleLinks.materialize(plan.dest, plan.links)
        state.finished = true
        writeState(state)
        return finish(plan, progress)
    }

    /** The last step, after the state says "finished": the rest of the image and the journal go. */
    private fun finish(plan: Plan, progress: (Long, Long) -> Unit): Outcome {
        if (!plan.keepImage) plan.image.delete()
        journalFile.delete()
        stateFile.delete()
        val bytes = Layout(plan.chunks).storedBytes
        progress(bytes, bytes)
        return Outcome.DONE
    }

    companion object {
        // 4 (2026-12-09): paths inside the image are written escaped (escapePath), since a Mac file name may hold a
        // line break (a folder's custom icon is the file "Icon\r") and the journal is read line by line. A journal
        // of version 3 (paths as they are) is still read.
        private const val MAGIC = "machlator-dmg-install 4"
        private const val MAGIC_V3 = "machlator-dmg-install 3"
        // 0.3.99: worked through from the image's start ([Plan.forward]). Another name on purpose: an older version of
        // the app would take the state's position for the other order, and does not know this journal instead.
        private const val MAGIC_FORWARD = "machlator-dmg-install 5 forward"

        /** '%', CR and LF as %25 / %0D / %0A: one path, one journal line. */
        fun escapePath(s: String): String {
            if (s.none { it == '%' || it == '\r' || it == '\n' }) return s
            val sb = StringBuilder(s.length + 8)
            for (c in s) when (c) {
                '%' -> sb.append("%25")
                '\r' -> sb.append("%0D")
                '\n' -> sb.append("%0A")
                else -> sb.append(c)
            }
            return sb.toString()
        }

        fun unescapePath(s: String): String {
            if (!s.contains('%')) return s
            val sb = StringBuilder(s.length)
            var i = 0
            while (i < s.length) {
                val c = s[i]
                if (c == '%' && i + 2 < s.length) {
                    when (s.substring(i + 1, i + 3)) {
                        "25" -> { sb.append('%'); i += 3; continue }
                        "0D" -> { sb.append('\r'); i += 3; continue }
                        "0A" -> { sb.append('\n'); i += 3; continue }
                    }
                }
                sb.append(c)
                i++
            }
            return sb.toString()
        }
        /** The publisher's list of file hashes inside a signed bundle. */
        const val SEAL_PATH = "Contents/_CodeSignature/CodeResources"
        const val PHASE_VERIFY = 0
        const val PHASE_UNPACK = 1
        /** Set once an APFS image has been unpacked by this code and compared with the game it holds. */
        const val APFS_CONSUMING_VERIFIED = true
        /** Bytes of the volume copied between two cuts of the image: the extra room a consuming installation needs. */
        const val STEP = 64L * 1024 * 1024
        private const val COPY_BUFFER = 4 * 1024 * 1024

        /**
         * The stored chunks in the order the installer works through the image file (from its end), each as
         * (offset in the image file, bytes it takes there, bytes of file data it holds).
         */
        private fun steps(chunks: List<DmgImage.Chunk>, pieces: List<Piece>): List<LongArray> {
            val out = ArrayList<LongArray>()
            var pi = 0
            for (c in chunks.filter { DmgImage.isStored(it.type) }.sortedBy { it.sector }) {
                val start = c.sector * DmgImage.SECTOR
                val end = start + c.sectors * DmgImage.SECTOR
                while (pi < pieces.size && pieces[pi].vol + pieces[pi].len <= start) pi++
                var data = 0L
                var j = pi
                while (j < pieces.size && pieces[j].vol < end) {
                    data += maxOf(0L, minOf(end, pieces[j].vol + pieces[j].len) - maxOf(start, pieces[j].vol))
                    j++
                }
                out += longArrayOf(c.offset, c.length, data)
            }
            out.sortByDescending { it[0] }
            return out
        }

        /**
         * Free room an installation needs on the image's own volume when the image is used up in place: the most by
         * which what is written runs ahead of what has been cut off the image, at any moment of the installation.
         * An image whose chunks are stored as they are needs little (what a step holds); a compressed image holds a
         * game larger than itself, and that difference must be free: cutting the image frees the image's size, no more.
         * ([pieces] sorted by [Piece.vol]; [packedBytes]: the compressed files, written before anything is cut;
         * [linkBytes]: the copies made for links, at the end.)
         */
        fun consumingRoom(chunks: List<DmgImage.Chunk>, pieces: List<Piece>, packedBytes: Long, linkBytes: Long): Long {
            var cur = packedBytes
            var peak = cur
            for (s in steps(chunks, pieces)) {
                cur += s[2]
                peak = maxOf(peak, cur)
                cur -= s[1]
            }
            peak = maxOf(peak, cur + linkBytes)
            // A cut follows its step, and the journal and a little slack want room as well.
            return maxOf(peak, 0L) + 2 * STEP + 64L * 1024 * 1024
        }

        /** Bytes of the game written once everything stored at or behind image offset [watermark] is unpacked. */
        fun writtenAt(chunks: List<DmgImage.Chunk>, pieces: List<Piece>, packedBytes: Long, watermark: Long): Long {
            var written = packedBytes
            for (s in steps(chunks, pieces)) {
                if (s[0] >= watermark) written += s[2]
                else if (s[0] + s[1] > watermark && s[1] > 0) written += s[2] * (s[0] + s[1] - watermark) / s[1]
            }
            return written
        }
        /** Files in the Contents/MacOS folders of a bundle looked at for their processor; with more, nothing is said. */
        private const val MAX_PROGRAMS = 200
    }
}
