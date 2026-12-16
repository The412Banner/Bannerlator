package com.K1rAQu.Machlator

import java.io.File
import java.io.InputStream

/**
 * Whether a game uses MetalFX: what its files say before it starts, and whether it has really run the upscaler.
 *
 * A game that uses MetalFX names its classes: the class references of its Objective-C data, or the strings it passes to
 * NSClassFromString when it loads the framework itself. Both put the class names into the Mach-O file as text, so the
 * files are searched for them:
 *   MTLFXTemporalScaler / MTLFXSpatialScaler  -> the game may have a MetalFX upscaler setting;
 *   MTLFXFrameInterpolator                    -> it has MetalFX frame generation.
 * The names alone do not say that the game uses the upscaler: an engine carries its MetalFX code into games that never
 * call it (Unreal Engine; seen 2026-12-14 in a game that offered FSR 3.1 and SGSR 2 which could do nothing). So the
 * choice of the upscaler's implementation and FSR 3.1 frame generation, which lives off its motion vectors, are offered
 * only for a game that has run it once ([hasRun], written by the game screen at the first pass it sees).
 *
 * Files: the bundle's Contents/MacOS executables and the Mach-O libraries under Contents/Frameworks and
 * Contents/PlugIns (Unreal and Unity games keep their renderer in a library). Android-free (a PC test can run it).
 * The answer is kept per game with the sizes and dates of the files it read, so a game is searched once per change.
 */
object MetalFxProbe {
    /** [upscalerNamed]: the files name a MetalFX upscaler; [frameInterpolation]: the files name its frame generation. */
    class Support(val upscalerNamed: Boolean, val frameInterpolation: Boolean)

    private const val RAN_FILE = "metalfx_ran.txt"

    /** The game has run a MetalFX temporal upscaler, in this run or an earlier one. [dataDir] = the game's data folder. */
    fun hasRun(dataDir: File): Boolean = File(dataDir, RAN_FILE).isFile

    /** Keeps for later starts that the game ran it. */
    fun noteRun(dataDir: File) {
        runCatching {
            dataDir.mkdirs()
            File(dataDir, RAN_FILE).writeText("The game ran a MetalFX temporal upscaler.\n")
        }
    }

    private val UPSCALER = listOf("MTLFXTemporalScaler".toByteArray(), "MTLFXSpatialScaler".toByteArray())
    private val INTERPOLATOR = listOf("MTLFXFrameInterpolator".toByteArray())
    private const val CACHE_HEAD = "machlator-metalfx 1"

    /** The Mach-O files of the bundle that are searched (largest last: an early hit in a small one is cheap). */
    fun files(appDir: File): List<File> {
        val out = ArrayList<File>()
        File(appDir, "Contents/MacOS").listFiles()?.filter { it.isFile && isMachO(it) }?.let { out += it }
        for (sub in listOf("Contents/Frameworks", "Contents/PlugIns")) {
            File(appDir, sub).walkTopDown().maxDepth(6)
                .filter { it.isFile && !it.name.endsWith(".plist") && it.length() > 4096 && isMachO(it) }
                .forEach { out += it }
        }
        return out.sortedBy { it.length() }
    }

    private fun isMachO(f: File): Boolean = runCatching {
        f.inputStream().use { s ->
            val b = ByteArray(4)
            if (s.read(b) != 4) return@use false
            val m = ((b[0].toInt() and 0xFF) shl 24) or ((b[1].toInt() and 0xFF) shl 16) or
                ((b[2].toInt() and 0xFF) shl 8) or (b[3].toInt() and 0xFF)
            m == 0xCFFAEDFE.toInt() || m == 0xCEFAEDFE.toInt() || m == 0xCAFEBABE.toInt() ||
                m == 0xFEEDFACF.toInt() || m == 0xFEEDFACE.toInt()
        }
    }.getOrDefault(false)

    /** The cached answer when the files are unchanged, else a fresh search (seconds for a large game: a worker thread). */
    fun forGame(appDir: File, cacheFile: File): Support {
        val fs = files(appDir)
        val key = fs.joinToString("|") { "${it.name}:${it.length()}:${it.lastModified()}" }
        runCatching {
            val lines = cacheFile.readLines()
            if (lines.size >= 3 && lines[0] == CACHE_HEAD && lines[1] == key) {
                val p = lines[2].split(' ')
                return Support(p.getOrNull(0) == "1", p.getOrNull(1) == "1")
            }
        }
        var up = false
        var fi = false
        for (f in fs) {
            if (up && fi) break
            val (u, i) = search(f, !up, !fi)
            up = up || u
            fi = fi || i
        }
        runCatching {
            cacheFile.parentFile?.mkdirs()
            cacheFile.writeText("$CACHE_HEAD\n$key\n${if (up) 1 else 0} ${if (fi) 1 else 0}\n")
        }
        return Support(up, fi)
    }

    /** The cached answer only (the game process reads what the launcher found); null = never searched. */
    fun cached(cacheFile: File): Support? = runCatching {
        val lines = cacheFile.readLines()
        if (lines.size < 3 || lines[0] != CACHE_HEAD) return null
        val p = lines[2].split(' ')
        Support(p.getOrNull(0) == "1", p.getOrNull(1) == "1")
    }.getOrNull()

    /** Streams [f] once looking for the wanted names; returns (upscaler found, interpolator found). */
    fun search(f: File, wantUp: Boolean, wantFi: Boolean): Pair<Boolean, Boolean> =
        runCatching { f.inputStream().use { search(it, wantUp, wantFi) } }.getOrDefault(false to false)

    fun search(input: InputStream, wantUp: Boolean, wantFi: Boolean): Pair<Boolean, Boolean> {
        val needles = (if (wantUp) UPSCALER else emptyList()) + (if (wantFi) INTERPOLATOR else emptyList())
        if (needles.isEmpty()) return false to false
        val overlap = needles.maxOf { it.size } - 1
        val buf = ByteArray((4 shl 20) + overlap)
        var keep = 0
        var up = !wantUp
        var fi = !wantFi
        while (!(up && fi)) {
            val n = input.read(buf, keep, buf.size - keep)
            if (n <= 0) break
            val len = keep + n
            if (!up && UPSCALER.any { indexOf(buf, len, it) >= 0 }) up = true
            if (!fi && INTERPOLATOR.any { indexOf(buf, len, it) >= 0 }) fi = true
            keep = minOf(overlap, len)
            System.arraycopy(buf, len - keep, buf, 0, keep)
        }
        return (wantUp && up) to (wantFi && fi)
    }

    private fun indexOf(hay: ByteArray, len: Int, needle: ByteArray): Int {
        val first = needle[0]
        val last = len - needle.size
        var i = 0
        while (i <= last) {
            if (hay[i] == first) {
                var j = 1
                while (j < needle.size && hay[i + j] == needle[j]) j++
                if (j == needle.size) return i
            }
            i++
        }
        return -1
    }
}
