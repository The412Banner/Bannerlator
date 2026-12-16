package com.K1rAQu.Machlator

import android.content.Context
import android.system.ErrnoException
import android.system.Os
import android.system.OsConstants
import java.io.File
import java.io.IOException
import java.nio.ByteBuffer

/**
 * The ways an image on a memory card or a USB drive can be read ([ImageSource]), and the choice between them: the first
 * opening of such an image reads a few places in every way, writes what came out to the launcher's log and puts the way
 * that reads soundly first. The others stay at hand for a stretch that fails later ([ChunkReader]).
 */
object ImageRoutes {
    /** The choice for an image: the names of the ways, the best first, and the log lines of the look that made it. */
    private class Choice(val order: List<String>, val lines: List<String>)

    /** The choices of this run of the launcher, by the image's path, length and date. */
    private val chosen = HashMap<String, Choice>()

    fun open(ctx: Context, file: File): ImageSource {
        if (!StoragePaths.removable(file.path)) return FileSource(file)
        val app = ctx.applicationContext
        val ways = ArrayList<ImageSource>()
        val missing = ArrayList<String>()
        fun add(way: String, make: () -> ImageSource) {
            try {
                ways += make()
            } catch (e: Exception) {
                missing += "$way: ${e.message ?: e}"
            }
        }
        add("file") { FileSource(file) }
        add("file, past the cache") { DirectSource(file.path, "file, past the cache") }
        // The drive where the system mounted it, without the layer over shared storage.
        StoragePaths.mountPath(file.path)?.let { p ->
            add("mount") { FileSource(File(p), "mount") }
            add("mount, past the cache") { DirectSource(p, "mount, past the cache") }
        }
        if (ways.isEmpty()) throw IOException(missing.firstOrNull() ?: "${file.path} cannot be opened")
        val key = "${file.path}|${file.length()}|${file.lastModified()}"
        val known = synchronized(chosen) { chosen[key] }
        val order = if (known != null) {
            // Each attempt's log says how the ways read, also when they were looked at by an earlier one (2026-12-15: a
            // second attempt's log had only its error, the look of the first was in another file).
            for (l in known.lines) DmgLog.i(app, "$l (looked at earlier in this run of the launcher)")
            ways.sortedBy { w -> known.order.indexOf(w.way).let { if (it < 0) known.order.size else it } }
        } else {
            val lines = ArrayList<String>()
            for (m in missing) lines += "   way $m"
            val results = ways.map { ImageCheck.look(file, it) }
            for (r in results) lines += "   way ${r.describe()}"
            if (ImageCheck.differ(results)) lines += "   the ways give DIFFERENT bytes for the same places: one of them reads wrong"
            ImageCheck.order(results).map { ways[it] }.also { l ->
                if (l.first() !== ways.first()) lines += "   read by: ${l.first().way}"
                for (line in lines) DmgLog.i(app, line)
                synchronized(chosen) { chosen[key] = Choice(l.map { it.way }, lines) }
            }
        }
        return ManySources(order) { DmgLog.i(app, it) }
    }

    /**
     * Reads past the system's page cache (O_DIRECT), in pieces of [PIECE]: no reading ahead, and no long transfers from
     * the drive. The place, the length and the buffer must be whole blocks for that.
     */
    private class DirectSource(path: String, override val way: String) : ImageSource {
        private val fd = try {
            Os.open(path, OsConstants.O_RDONLY or O_DIRECT, 0)
        } catch (e: ErrnoException) {
            throw IOException("open failed: ${e.message}", e)
        }
        private val size = Os.fstat(fd).st_size
        private val block: ByteBuffer = ByteBuffer.allocateDirect(PIECE + BLOCK).alignedSlice(BLOCK)

        override fun length(): Long = size

        @Synchronized
        override fun read(at: Long, buf: ByteArray, off: Int, len: Int) {
            if (at < 0 || at + len > size) throw java.io.EOFException("read past the end of the file")
            var done = 0
            while (done < len) {
                val pos = at + done
                val from = pos / BLOCK * BLOCK
                val skip = (pos - from).toInt()
                val want = minOf(PIECE.toLong(), (skip + (len - done) + BLOCK - 1L) / BLOCK * BLOCK).toInt()
                block.clear()
                block.limit(want)
                val n = try {
                    Os.pread(fd, block, from)
                } catch (e: ErrnoException) {
                    throw IOException("read failed: ${e.message}", e)
                }
                if (n <= skip) throw IOException("read failed: $n bytes at $from")
                val take = minOf(n - skip, len - done)
                block.position(skip)
                block.limit(skip + take)
                block.get(buf, off + done, take)
                done += take
            }
        }

        override fun close() {
            runCatching { Os.close(fd) }
        }
    }

    /** O_DIRECT of Linux on arm64; OsConstants does not name it. */
    private const val O_DIRECT = 0x10000
    private const val BLOCK = 4096
    private const val PIECE = 128 * 1024
}