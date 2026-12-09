// The NPU graph caches: the layer compiles each NPU graph (FSR 4 Lite / Full) on the device the first time it runs and
// saves it in <core>/fsr4/v81 (that folder name for every HTP generation). That folder went with every app update (the
// data pack is unpacked again), and a graph compiled during a session holds the NPU runtime lock, so frames wait (the
// 0 fps seconds of a first switch to Full). Here: the caches live in files/neuralscale/cache/<key> (key = HTP generation
// + NPU runtime + data version, so a cache never meets other libraries or weights), core/fsr4/v81 links there, graphs
// shipped in the APK for a key are copied in, and NeuralScalePrepService builds missing graphs in its own process.
package com.winlator.star.core.neuralscale

import android.content.Context
import android.content.Intent
import android.os.Build
import android.util.Log
import com.winlator.star.core.FileUtils
import java.io.File
import java.nio.file.Files

internal object NeuralScaleCache {
    private const val TAG = "NeuralScaleCache"

    /** The layer's cache folder in its data folder (fsr412_lite.c / fsr411_full_gpu.c "v81/<name>_cache.bin"). */
    const val LINK = "v81"
    /** Graphs shipped in the APK: assets/neuralscale/npu-graphs/<key>/<cache file>. */
    private const val SHIPPED = "neuralscale/npu-graphs"
    private const val PREP_STATUS = "prep_status"
    /** A "running" status older than this is a prep process that died. */
    private const val PREP_STALE_MS = 10L * 60L * 1000L

    /** One NPU graph the layer loads: the S8 graph, or its U8 fallback when the HTP rejects an S8 op. */
    class Graph(val id: String, val wpack: String, val cache: String, val name: String,
                val fbWpack: String, val fbCache: String, val fbName: String)

    val LITE = Graph("lite",
        "fsr412_lite/fsr412_lite_zc_s8.wpack", "v81/fsr412_lite_zc_s8_cache.bin", "fsr412_lite_zc_s8",
        "fsr412_lite/fsr412_lite_zc_i8.wpack", "v81/fsr412_lite_zc_i8_cache.bin", "fsr412_lite_zc_i8")
    val FULL = Graph("full",
        "fsr411_full/performance/fsr411_full_zc_s8.wpack", "v81/fsr411_full_zc_s8_v2_cache.bin", "fsr411_full_zc_s8_v2",
        "fsr411_full/performance/fsr411_full_zc_i8.wpack", "v81/fsr411_full_zc_i8_v2_cache.bin", "fsr411_full_zc_i8_v2")
    val GRAPHS = listOf(LITE, FULL)

    fun root(context: Context) = File(NeuralScaleNpu.root(context), "cache")
    private fun core(context: Context) = File(NeuralScaleNpu.root(context), "core")

    /** "v79_pack-qairt-2.48.40.260702-1_neuralscale-v6-6d102e33-2"; null without a usable NPU or unpacked data. */
    fun key(context: Context, npu: NpuSupport, runtime: NeuralScaleNpu.Runtime): String? {
        val arch = npu.htpArch ?: return null
        val data = runCatching { File(core(context), "VERSION").readText().trim() }.getOrNull()?.ifEmpty { null } ?: return null
        val rt = when (runtime) {
            NeuralScaleNpu.Runtime.PACK -> "pack-" + (NeuralScaleNpu.packVersion(context) ?: return null)
            // The phone's own QNN libraries change with a system update.
            NeuralScaleNpu.Runtime.SYSTEM -> "system-" + Integer.toHexString(Build.FINGERPRINT.hashCode())
            NeuralScaleNpu.Runtime.NONE -> return null
        }
        return "${arch}_${rt}_$data".replace(Regex("[^A-Za-z0-9._-]"), "_")
    }

    /** The key for this device now (null: no usable NPU or the data pack was never unpacked). */
    fun currentKey(context: Context): String? {
        val npu = NeuralScaleNpu.support(context)
        return key(context, npu, NeuralScaleNpu.runtime(npu))
    }

    private fun isLink(f: File) = runCatching { Files.isSymbolicLink(f.toPath()) }.getOrDefault(false)

    /** Removes the link (before the data folder is replaced, so nothing deletes the caches through it). */
    fun unlink(data: File) {
        val link = File(data, LINK)
        if (isLink(link)) link.delete()
    }

    /**
     * <data>/v81 -> cache/<key>, caches of other keys dropped, graphs shipped for this key copied in. A real v81 folder
     * (an older build's caches, made with this data version) moves its files in. [key] null: only the link goes.
     */
    fun link(context: Context, data: File, key: String?) {
        val link = File(data, LINK)
        if (key == null) {
            if (isLink(link)) link.delete()
            return
        }
        try {
            val dir = File(root(context), key).apply { mkdirs() }
            root(context).listFiles()?.forEach { if (it.name != key) FileUtils.delete(it) }
            if (link.isDirectory && !isLink(link)) {
                link.listFiles()?.forEach { f -> val t = File(dir, f.name); if (!t.exists()) f.renameTo(t) }
                FileUtils.delete(link)
            }
            if (isLink(link) && runCatching { Files.readSymbolicLink(link.toPath()).toString() }.getOrNull() != dir.absolutePath) link.delete()
            if (!isLink(link)) FileUtils.symlink(dir, link)
            seed(context, dir, key)
        } catch (t: Throwable) {
            Log.w(TAG, "NPU cache link failed", t)
        }
    }

    /** Copies the graphs the APK ships for [key] that [dir] does not have yet. */
    private fun seed(context: Context, dir: File, key: String) {
        val names = runCatching { context.assets.list("$SHIPPED/$key") }.getOrNull() ?: return
        for (n in names) {
            val dst = File(dir, n)
            if (dst.isFile && dst.length() > 0) continue
            val tmp = File(dir, "$n.tmp")
            val ok = runCatching {
                context.assets.open("$SHIPPED/$key/$n").use { input -> tmp.outputStream().use { input.copyTo(it) } }
                tmp.renameTo(dst)
            }.getOrDefault(false)
            if (!ok) tmp.delete()
            Log.i(TAG, "shipped NPU graph $n: " + if (ok) "copied" else "copy failed")
        }
    }

    /** The cache file of [g] that is there (its S8 graph or the U8 fallback), or null. */
    fun cached(context: Context, key: String, g: Graph): File? {
        val dir = File(root(context), key)
        return listOf(g.cache, g.fbCache).map { File(dir, it.removePrefix("$LINK/")) }.firstOrNull { it.isFile && it.length() > 0 }
    }

    // ── Prep (NeuralScalePrepService) ──────────────────────────────────────────────────────────────

    private fun statusFile(context: Context) = File(NeuralScaleControl.runDir(context), PREP_STATUS)

    /** What the settings and the in-game menu show. [known] false: no key yet (data never unpacked) or no usable NPU.
     *  [fraction] 0..1 while it runs: exact at each finished graph, in between estimated from that graph's last build
     *  time on this device (never past the next finished point). */
    class PrepState(val known: Boolean, val ready: Set<String>, val running: String?, val failed: String?, val fraction: Float? = null) {
        val allReady: Boolean get() = known && GRAPHS.all { it.id in ready }
    }

    fun state(context: Context): PrepState {
        val key = runCatching { currentKey(context) }.getOrNull()
        val ready = if (key == null) emptySet() else GRAPHS.filter { cached(context, key, it) != null }.map { it.id }.toSet()
        val st = readStatus(context)
        val fresh = (st["ts"]?.toLongOrNull() ?: 0L).let { System.currentTimeMillis() - it < PREP_STALE_MS }
        val running = if (st["state"] == "running" && fresh) st["graph"] ?: "" else null
        val failed = if (st["state"] == "failed") st["error"] ?: "" else null
        val fraction = if (running == null) null else {
            val total = (st["total"]?.toIntOrNull() ?: 1).coerceAtLeast(1)
            val index = (st["index"]?.toIntOrNull() ?: 0).coerceIn(0, total - 1)
            val since = st["since"]?.toLongOrNull() ?: System.currentTimeMillis()
            val expect = (st["expect"]?.toLongOrNull() ?: 5000L).coerceAtLeast(500L)
            val within = ((System.currentTimeMillis() - since).toFloat() / expect).coerceIn(0f, 0.95f)
            (index + within) / total
        }
        return PrepState(key != null, ready, running, failed, fraction)
    }

    private fun readStatus(context: Context): Map<String, String> =
        runCatching { statusFile(context).readLines() }.getOrDefault(emptyList()).mapNotNull { l ->
            val eq = l.indexOf('=')
            if (eq <= 0) null else l.substring(0, eq) to l.substring(eq + 1)
        }.toMap()

    /** [index] of [total] graphs this run builds; [expectMs] = that graph's last build time on this device. */
    fun writeStatus(context: Context, state: String, graph: String?, error: String? = null,
                    index: Int = 0, total: Int = 1, expectMs: Long = 0L) {
        runCatching {
            NeuralScaleControl.runDir(context).mkdirs()
            val tmp = File(NeuralScaleControl.runDir(context), "$PREP_STATUS.tmp")
            val now = System.currentTimeMillis()
            tmp.writeText("state=$state\ngraph=${graph ?: ""}\nerror=${error ?: ""}\nts=$now\n" +
                "index=$index\ntotal=$total\nsince=$now\nexpect=$expectMs\n")
            tmp.renameTo(statusFile(context))
        }
    }

    private fun timesFile(context: Context) = File(root(context).parentFile, "prep_times.properties")

    /** How long [g] took to build last time on this device (first time: about what the Odin 3 Portal takes). */
    fun expectedMs(context: Context, g: Graph): Long =
        runCatching { timesFile(context).readLines() }.getOrDefault(emptyList())
            .firstOrNull { it.startsWith("${g.id}=") }?.substringAfter('=')?.toLongOrNull()
            ?: if (g === FULL) 4500L else 5000L

    fun rememberMs(context: Context, g: Graph, ms: Long) {
        runCatching {
            val f = timesFile(context)
            val lines = (if (f.isFile) f.readLines() else emptyList()).filterNot { it.startsWith("${g.id}=") } + "${g.id}=$ms"
            f.writeText(lines.joinToString("\n") + "\n")
        }
    }

    /**
     * Builds the missing graphs in NeuralScalePrepService's own process ([ids]: "lite", "full"; in that order; empty =
     * both). Never throws; false when the service could not be started (the game then compiles what it needs).
     */
    fun prepare(context: Context, ids: List<String> = emptyList()): Boolean = runCatching {
        val i = Intent(context, NeuralScalePrepService::class.java)
            .putExtra(NeuralScalePrepService.EXTRA_GRAPHS, (ids.ifEmpty { GRAPHS.map { it.id } }).toTypedArray())
        context.applicationContext.startService(i) != null
    }.onFailure { Log.w(TAG, "NPU prep not started", it) }.getOrDefault(false)
}

/** JNI of the upscaler layer library (nsprep_jni.c), loaded only in NeuralScalePrepService's process. */
internal object NeuralScalePrepNative {
    /** 2 = the cache was there, 1 = built, 0 = failed. */
    @JvmStatic external fun nativePrecompile(dir: String, wpack: String, cache: String, graph: String, power: String): Int
    @JvmStatic external fun nativeLastError(): String
}
