package com.K1rAQu.Machlator

import java.io.Closeable
import java.io.File
import java.io.IOException
import java.io.RandomAccessFile
import java.util.zip.CRC32

/**
 * The bytes of an image file, read in one way. A file on a USB drive can be read in several ([ImageRoutes]): through the
 * layer Android puts over shared storage or from the drive's own mount point, with the system's cache or past it. They
 * go through different code of the phone, and 2026-12-15 two images that are sound on the PC could not be read from
 * the player's NTFS drive. No Android classes here (tests/test_dmg).
 */
interface ImageSource : Closeable {
    /** The way, for the log. */
    val way: String
    fun length(): Long
    /** All [len] bytes from [at] on, or an error. */
    fun read(at: Long, buf: ByteArray, off: Int, len: Int)
    /** The same file read in other ways: asked for a stretch this one fails on, or gives wrong. */
    val others: List<ImageSource> get() = emptyList()
    fun note(line: String) {}
}

/** The ordinary way. */
open class FileSource(file: File, override val way: String = "file") : ImageSource {
    private val raf = RandomAccessFile(file, "r")
    override fun length(): Long = raf.length()
    override fun read(at: Long, buf: ByteArray, off: Int, len: Int) {
        raf.seek(at)
        raf.readFully(buf, off, len)
    }
    override fun close() = raf.close()
}

/** Several ways of one file, the best first ([ImageCheck.order]). */
class ManySources(private val ways: List<ImageSource>, private val log: (String) -> Unit) : ImageSource by ways.first() {
    override val others: List<ImageSource> get() = ways.drop(1)
    override fun note(line: String) = log(line)
    override fun close() {
        for (w in ways) runCatching { w.close() }
    }
}

/** What a way gives of an image: a look at a few places before the image is trusted to it. */
object ImageCheck {
    class Result(val way: String, val places: List<Pair<Long, Long>>, val tried: Int, val bad: Int, val error: String?, val ms: Long) {
        val sound: Boolean get() = error == null && bad == 0
        /** The checksums are in the log so that they can be compared with those of the same file on a computer. */
        fun describe(): String = "$way: " + (if (tried > 0) "${tried - bad} of $tried chunks unpack" else "no chunk tried") + (error?.let { ", $it" } ?: "") +
            ", crc of $STRETCH bytes at " + places.joinToString(" ") { (at, crc) -> "$at=" + java.lang.Long.toHexString(crc) } + ", $ms ms"
    }

    const val STRETCH = 2 * 1024 * 1024
    private const val PLACES = 8
    private const val CHUNKS = 32

    /** Where the stretches lie: evenly over the file, the first at its start, the last up to its end. */
    fun places(length: Long): List<Long> = if (length <= STRETCH) listOf(0L) else (0 until PLACES).map { (length - STRETCH) / (PLACES - 1) * it }.dropLast(1) + (length - STRETCH)

    /** Reads stretches of [file] through [source], its tables, and unpacks chunks spread over it. Throws nothing. */
    fun look(file: File, source: ImageSource): Result {
        val began = System.nanoTime()
        val places = ArrayList<Pair<Long, Long>>()
        var tried = 0
        var bad = 0
        var error: String? = null
        try {
            val buf = ByteArray(STRETCH)
            for (at in places(source.length())) {
                val n = minOf(buf.size.toLong(), source.length() - at).toInt()
                source.read(at, buf, 0, n)
                places += at to CRC32().also { it.update(buf, 0, n) }.value
            }
            // A view that does not close the source: it goes on being used.
            DmgImage(file, object : ImageSource by source { override fun close() {} }).use { d ->
                val part = d.mainPartition()
                // A chunk stored as it is holds nothing to judge it by.
                val packed = part.chunks.filter { DmgImage.isStored(it.type) && it.type != DmgImage.CHUNK_RAW }
                val some = if (packed.size <= CHUNKS) packed else (0 until CHUNKS).map { packed[(it.toLong() * (packed.size - 1) / (CHUNKS - 1)).toInt()] }
                val one = ByteArray(1)
                for (c in some) {
                    tried++
                    try {
                        d.read(part, c.sector * DmgImage.SECTOR, one, 0, 1)
                    } catch (e: IOException) {
                        bad++
                        if (error == null) error = "${e.message ?: e}"
                    }
                }
            }
        } catch (e: Exception) {
            error = "${e.message ?: e}"
        }
        return Result(source.way, places, tried, bad, error, (System.nanoTime() - began) / 1_000_000)
    }

    /** The ways by how well they read, those that are equally good in the order given. */
    fun order(results: List<Result>): List<Int> = results.indices.sortedWith(compareBy({ !results[it].sound }, { results[it].tried == 0 }, { results[it].bad }))

    /** Ways that gave the same place differently: one of them reads wrong. */
    fun differ(results: List<Result>): Boolean = results.flatMap { it.places }.groupBy({ it.first }, { it.second }).values.any { it.toSet().size > 1 }
}