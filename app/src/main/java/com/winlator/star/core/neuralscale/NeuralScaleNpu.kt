// The Hexagon NPU for the NeuralScale upscaler: which NPU this phone has, whose QNN runtime runs it, and the
// NPU pack (Qualcomm AI Engine Direct runtime files) for phones that need one.
// Ported from Winlator-NeuralScale v6 (michaelisomer-cyber, GPL-3.0, 6d102e33: Fsr4NpuManager) with
// DroidDeck's port changes (feat/neural-upscaler c18aa23a: the phone's own QNN runtime first).
package com.winlator.star.core.neuralscale

import android.content.Context
import android.os.Environment
import android.os.Looper
import android.util.Log
import com.winlator.star.R
import com.winlator.star.contents.Downloader
import com.winlator.star.core.TarCompressorUtils
import com.winlator.star.deviceinfo.SocNames
import org.json.JSONObject
import java.io.File
import java.security.MessageDigest

internal object NeuralScaleNpu {
    private const val TAG = "NeuralScaleNpu"

    /** One pack per Hexagon generation (schemaVersion 2: "packs" by "v73" / "v75" / "v79" / "v81"). */
    const val DESCRIPTOR_URL =
        "https://github.com/The412Banner/winlator-contents/releases/download/neuralscale-npu-v3/neuralscale-npu.json"

    /** Download and unpacked size of each generation's pack when this build was made (used until the descriptor is read). */
    private val PACK_SIZE_HINT = mapOf("v73" to 32_841_242L, "v75" to 32_857_982L, "v79" to 36_180_672L, "v81" to 36_743_741L)
    private val UNPACKED_SIZE_HINT = mapOf("v73" to 108_292_775L, "v75" to 108_296_875L, "v79" to 120_541_217L, "v81" to 122_377_600L)
    private fun sizeHint(arch: String?) = PACK_SIZE_HINT[arch] ?: 36_743_741L
    private fun unpackedHint(arch: String?) = UNPACKED_SIZE_HINT[arch] ?: 122_377_600L

    /** Download/<this>: a copy of the pack's files (same layout, with manifest.json). */
    private const val MANUAL_DIR = "Bannerlator-neuralscale-npu"
    /** Download/<this>: NeuralScale's own runtime folder (adsp/ + jni/arm64-v8a/). */
    private const val UPSTREAM_MANUAL_DIR = "fsr4_npu"

    private const val INSTALLED_MARKER = ".installed"

    /** Whose QNN libraries run the NPU engines in a session. */
    enum class Runtime { SYSTEM, PACK, NONE }

    /** What the hardware offers; read once per process. */
    data class Hardware(
        /** HTP generation of the phone's own QNN runtime (vendor libraries apps may load), or null. */
        val systemArch: String?,
        /** HTP generation the NPU pack serves on this chip (v73 / v75 / v79 / v81), or null. */
        val packArch: String?,
        /** FastRPC to the compute DSP is there (device node + libcdsprpc.so). */
        val fastRpc: Boolean,
    )

    @Volatile private var cachedHardware: Hardware? = null

    fun hardware(): Hardware = cachedHardware ?: detect().also { cachedHardware = it }

    private fun detect(): Hardware {
        val system = runCatching { systemNpuArch() }.onFailure { Log.w(TAG, "vendor QNN check failed", it) }.getOrNull()
        val pack = runCatching { socArch(SocNames.model(), prop("ro.board.platform")) }.getOrNull()
        val fastRpc = fastRpcNow()
        val hw = Hardware(system, pack, fastRpc)
        Log.i(TAG, "NPU: system runtime ${system ?: "none"}, pack arch ${pack ?: "none"}, FastRPC $fastRpc")
        return hw
    }

    private val FASTRPC_NODES = listOf("/dev/fastrpc-cdsp", "/dev/fastrpc-cdsp-secure", "/dev/adsprpc-smd")
    private val CDSPRPC_LIBS = listOf("/vendor/lib64/libcdsprpc.so", "/system/vendor/lib64/libcdsprpc.so")
    private val SYSTEM_QNN = listOf("libQnnHtp.so", "libQnnHtpPrepare.so", "libQnnSystem.so")
    private val SYSTEM_STUB = Regex("libQnnHtpV(\\d{2,3})Stub\\.so")

    private fun prop(name: String): String = com.winlator.star.deviceinfo.GpuInfo.systemProperty(name)

    /** FastRPC to the compute DSP is there now. Checked on every [support] call: on the AYN Odin 3 Portal the NPU is
     *  off at stock and its device node appears only once it is switched on (Odin3Portal-Tools, also after the app started). */
    private fun fastRpcNow(): Boolean = FASTRPC_NODES.any { File(it).exists() } && CDSPRPC_LIBS.any { File(it).isFile }

    /**
     * The HTP generation of the phone's own QNN runtime, when the vendor offers it to apps (listed in
     * public.libraries.txt): named by its one libQnnHtpV<NN>Stub.so. Null when absent or ambiguous.
     */
    internal fun systemNpuArch(
        libDir: File = File("/vendor/lib64"),
        publicList: File = File("/vendor/etc/public.libraries.txt"),
    ): String? {
        val listed = runCatching {
            publicList.readLines().map { it.trim() }.filter { it.isNotEmpty() && !it.startsWith("#") }
                .map { it.substringBefore(' ') }.toSet()
        }.getOrNull() ?: return null
        if (!SYSTEM_QNN.all { it in listed && File(libDir, it).isFile }) return null
        val archs = libDir.list().orEmpty().filter { it in listed }
            .mapNotNull { SYSTEM_STUB.matchEntire(it)?.groupValues?.get(1) }.distinct()
        return archs.singleOrNull()?.let { "v$it" }
    }

    /**
     * The HTP generation whose NPU pack serves this chip: v73 on the Snapdragon 8 Gen 2 family (SM8550, QCS8550 = AYN Odin 2
     * Portal, SM8635 = 8s Gen 3), v75 on the 8 Gen 3 family (SM8650, SM8735 = 8s Gen 4, SG8350P = G3 Gen 3), v79 on the
     * 8 Elite (SM8750, CQ8725S = Dragonwing Q-8750 in the AYN Odin 3 Portal), v81 on the 8 Elite Gen 5 (SM8850, SM8845).
     * The board platform names the chip only when the model is empty (the Pocket FIT reports "pineapple" and no model).
     * Same table as DroidDeck (UpscaleComponent.packArch, #4256). Some of these NPUs are off at stock and only usable once
     * switched on (then /dev/fastrpc-cdsp exists, checked in [support]).
     */
    internal fun socArch(model: String, platform: String): String? {
        val soc = SocNames.normalizedModel(model)
        if (soc.isEmpty()) return PLATFORM_ARCH[platform.lowercase()]
        return MODEL_ARCH.firstOrNull { (prefix, _) -> soc.startsWith(prefix) }?.second
    }

    private val MODEL_ARCH = listOf(
        "SM8550" to "v73", "QCS8550" to "v73", "SM8635" to "v73",
        "SM8650" to "v75", "SM8735" to "v75", "SG8350" to "v75",
        "SM8750" to "v79", "CQ8725" to "v79",
        "SM8850" to "v81", "SM8845" to "v81",
    )
    private val PLATFORM_ARCH = mapOf("kalama" to "v73", "cliffs" to "v73", "pineapple" to "v75", "sun" to "v79", "canoe" to "v81")

    fun root(context: Context) = File(context.filesDir, "neuralscale")
    fun packDir(context: Context) = File(root(context), "npu")
    fun packLibDir(context: Context) = File(packDir(context), "lib")
    fun packAdspDir(context: Context) = File(packDir(context), "adsp")

    fun support(context: Context): NpuSupport {
        val hw = hardware()
        val label = { arch: String -> context.getString(R.string.neuralscale_npu_label, arch) }
        return when {
            hw.systemArch != null -> NpuSupport(NpuState.SYSTEM, hw.systemArch, label(hw.systemArch))
            hw.packArch != null && (hw.fastRpc || fastRpcNow()) ->
                NpuSupport(if (packReady(context, hw.packArch)) NpuState.PACK_READY else NpuState.PACK_NEEDED,
                    hw.packArch, label(hw.packArch))
            // A chip with the NPU pack's HTP generation whose NPU is switched off (Odin 3 Portal at stock).
            hw.packArch != null -> NpuSupport(NpuState.UNSUPPORTED, hw.packArch, context.getString(
                if (SocNames.normalizedModel(SocNames.model()).startsWith("CQ8725")) R.string.neuralscale_npu_off_odin
                else R.string.neuralscale_npu_off))
            else -> NpuSupport(NpuState.UNSUPPORTED, null, context.getString(R.string.neuralscale_npu_unsupported))
        }
    }

    fun runtime(support: NpuSupport): Runtime = when (support.state) {
        NpuState.SYSTEM -> Runtime.SYSTEM
        NpuState.PACK_READY -> Runtime.PACK
        else -> Runtime.NONE
    }

    /** The files a session needs from the pack for [arch], relative to the pack folder. */
    private fun requiredFiles(arch: String): List<String> {
        val n = arch.removePrefix("v")
        return listOf("lib/libQnnHtp.so", "lib/libQnnSystem.so", "lib/libQnnHtpPrepare.so",
            "lib/libQnnHtpV${n}Stub.so", "adsp/libQnnHtpV${n}Skel.so")
    }

    /** The pack is installed (marker written after every file was verified) and the files [arch] needs are whole. */
    fun packReady(context: Context, arch: String): Boolean {
        val dir = packDir(context)
        if (!File(dir, INSTALLED_MARKER).isFile) return false
        val sizes = runCatching { manifestFiles(File(dir, "manifest.json").readText()) }.getOrNull()
        return requiredFiles(arch).all { rel ->
            val f = File(dir, rel)
            val want = sizes?.get(rel)
            f.isFile && f.length() > 0 && (want == null || f.length() == want.first)
        }
    }

    /** Installed pack version ("qairt-2.48.40.260702-1", "manual"), or null. */
    fun packVersion(context: Context): String? =
        runCatching { File(packDir(context), INSTALLED_MARKER).readText().trim() }.getOrNull()?.ifEmpty { null }

    /** manifest.json "files" -> path to (size, sha256 lowercase). */
    private fun manifestFiles(json: String): Map<String, Pair<Long, String>> {
        val files = JSONObject(json).getJSONArray("files")
        val out = LinkedHashMap<String, Pair<Long, String>>()
        for (i in 0 until files.length()) {
            val f = files.getJSONObject(i)
            out[f.getString("path")] = f.getLong("size") to f.optString("sha256").lowercase()
        }
        return out
    }

    // ── Descriptor ──────────────────────────────────────────────────────────────────────────────────

    private data class Pack(val url: String, val sha256: String, val size: Long, val unpacked: Long)

    /** [packs] by HTP generation; "" = a single pack for every generation (schemaVersion 1). */
    private data class Descriptor(val version: String, val packs: Map<String, Pack>) {
        fun packFor(arch: String?): Pack? = (arch?.let { packs[it] }) ?: packs[""]
    }

    @Volatile private var cachedDescriptor: Descriptor? = null
    @Volatile private var descriptorFetching = false

    private fun JSONObject.pack(): Pack? {
        val p = Pack(optString("url").trim(), optString("sha256").trim().lowercase(), optLong("size", 0L), optLong("unpacked_size", 0L))
        return p.takeIf { it.url.isNotEmpty() && it.sha256.length == 64 }
    }

    private fun fetchDescriptor(): Descriptor? {
        val text = Downloader.downloadString(DESCRIPTOR_URL) ?: return null
        val d = runCatching {
            val o = JSONObject(text)
            val packs = LinkedHashMap<String, Pack>()
            o.optJSONObject("packs")?.let { all -> all.keys().forEach { arch -> all.optJSONObject(arch)?.pack()?.let { packs[arch] = it } } }
            if (packs.isEmpty()) o.pack()?.let { packs[""] = it }
            Descriptor(o.getString("version"), packs)
        }.onFailure { Log.w(TAG, "NPU pack descriptor unreadable", it) }.getOrNull()
        if (d == null || d.packs.isEmpty()) return null
        cachedDescriptor = d
        return d
    }

    /** Download size of this phone's NPU pack. */
    fun packSizeBytes(context: Context): Long? {
        val arch = hardware().packArch
        cachedDescriptor?.packFor(arch)?.let { return it.size.takeIf { s -> s > 0 } }
        if (Looper.myLooper() == Looper.getMainLooper()) {
            // No network on the main thread: answer with this build's figure and read the descriptor for next time.
            if (!descriptorFetching) {
                descriptorFetching = true
                Thread({ try { fetchDescriptor() } finally { descriptorFetching = false } }, "neuralscale-npu-size").start()
            }
            return sizeHint(arch)
        }
        return fetchDescriptor()?.packFor(arch)?.size?.takeIf { it > 0 }
    }

    // ── Install ─────────────────────────────────────────────────────────────────────────────────────

    private val installLock = Any()
    @Volatile private var installing = false

    fun downloadPack(context: Context, onProgress: (Float) -> Unit, onDone: (Boolean, String?) -> Unit) {
        val app = context.applicationContext
        synchronized(installLock) {
            if (installing) {
                onDone(false, app.getString(R.string.neuralscale_pack_busy))
                return
            }
            installing = true
        }
        Thread({
            val result = try {
                install(app, onProgress)
            } catch (t: Throwable) {
                Log.e(TAG, "NPU pack install failed", t)
                app.getString(R.string.neuralscale_pack_failed)
            } finally {
                synchronized(installLock) { installing = false }
            }
            if (result == null) onDone(true, null) else onDone(false, result)
        }, "neuralscale-npu-pack").start()
    }

    /** Null on success, else a short reason. A working install stays in place on any failure. */
    private fun install(context: Context, onProgress: (Float) -> Unit): String? {
        onProgress(0f)
        if (importManualCopy(context)) {
            onProgress(1f)
            return null
        }
        val d = fetchDescriptor() ?: return context.getString(R.string.neuralscale_pack_offline)
        val arch = hardware().packArch
        // Only this phone's generation (each pack carries the shared runtime plus that generation's stub and skel).
        val pack = d.packFor(arch) ?: return context.getString(R.string.neuralscale_pack_failed)
        val root = root(context).apply { mkdirs() }
        val need = (if (pack.size > 0) pack.size else sizeHint(arch)) + (if (pack.unpacked > 0) pack.unpacked else unpackedHint(arch)) + (32L shl 20)
        if (root.usableSpace in 1L until need) return context.getString(R.string.neuralscale_pack_no_space)

        val cache = File(context.cacheDir, "neuralscale").apply { mkdirs() }
        val archiveName = "npu-" + (d.version + (arch?.let { "-$it" } ?: "")).replace(Regex("[^A-Za-z0-9._-]"), "_") + ".tzst"
        cache.listFiles()?.forEach { if (it.name != archiveName && it.name.startsWith("npu-")) it.delete() }
        val archive = File(cache, archiveName)
        try {
            if (archive.isFile && pack.size > 0 && archive.length() > pack.size) archive.delete()
            val ok = Downloader.downloadFile(pack.url, archive, true) { f -> if (f >= 0f) onProgress(f.coerceIn(0f, 1f) * 0.85f) }
            if (!ok) return context.getString(R.string.neuralscale_pack_failed)
            if ((pack.size > 0 && archive.length() != pack.size) || sha256(archive) != pack.sha256) {
                Log.w(TAG, "NPU pack checksum mismatch (${archive.length()} B)")
                archive.delete()
                return context.getString(R.string.neuralscale_pack_corrupt)
            }
            onProgress(0.88f)
            val staging = File(root, "npu.new")
            if (staging.exists()) staging.deleteRecursively()
            staging.mkdirs()
            if (!TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, archive, staging)) {
                staging.deleteRecursively()
                return context.getString(R.string.neuralscale_pack_unpack_failed)
            }
            onProgress(0.94f)
            val problem = verifyAgainstManifest(staging)
            if (problem != null) {
                Log.w(TAG, "NPU pack contents: $problem")
                staging.deleteRecursively()
                return context.getString(R.string.neuralscale_pack_corrupt)
            }
            if (!swapIn(context, staging, d.version)) return context.getString(R.string.neuralscale_pack_failed)
            Log.i(TAG, "NPU pack ${d.version} (${arch ?: "all"}) installed")
            onProgress(1f)
            return null
        } finally {
            archive.delete()
        }
    }

    /** Null when every file manifest.json lists is there with its size and sha256. */
    private fun verifyAgainstManifest(dir: File): String? {
        val files = runCatching { manifestFiles(File(dir, "manifest.json").readText()) }.getOrNull()
            ?: return "no readable manifest.json"
        if (files.isEmpty()) return "manifest.json lists no files"
        for ((rel, want) in files) {
            val f = File(dir, rel)
            if (!f.isFile || f.length() != want.first) return "$rel missing or wrong size"
            if (want.second.isNotEmpty() && sha256(f) != want.second) return "$rel checksum mismatch"
        }
        return null
    }

    /** Makes the libraries readable + executable and puts [staging] in place of the installed pack. */
    private fun swapIn(context: Context, staging: File, version: String): Boolean {
        staging.walkTopDown().forEach { f ->
            f.setReadable(true, false)
            if (f.isDirectory || f.name.endsWith(".so")) f.setExecutable(true, false)
        }
        if (!runCatching { File(staging, INSTALLED_MARKER).writeText(version) }.isSuccess) {
            staging.deleteRecursively()
            return false
        }
        val dest = packDir(context)
        val old = File(dest.parentFile, "npu.old")
        if (old.exists()) old.deleteRecursively()
        if (dest.exists() && !dest.renameTo(old)) {
            staging.deleteRecursively()
            return false
        }
        if (!staging.renameTo(dest)) {
            if (old.exists()) old.renameTo(dest)
            staging.deleteRecursively()
            return false
        }
        old.deleteRecursively()
        return true
    }

    /**
     * A copy of the pack under Download, used when it is complete: Download/Bannerlator-neuralscale-npu (the pack's
     * layout, every file checked against its manifest.json), else Download/fsr4_npu (NeuralScale's layout, adsp/ and
     * jni/arm64-v8a/, checked only for presence). True when one was installed.
     */
    fun importManualCopy(context: Context): Boolean {
        val arch = hardware().packArch
        @Suppress("DEPRECATION")
        val downloads = runCatching { Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS) }.getOrNull()
            ?: return false
        val root = root(context).apply { mkdirs() }
        val staging = File(root, "npu.new")

        val own = File(downloads, MANUAL_DIR)
        if (File(own, "manifest.json").canRead()) {
            if (staging.exists()) staging.deleteRecursively()
            val copied = runCatching { own.copyRecursively(staging, overwrite = true) }.getOrDefault(false)
            val problem = if (copied) verifyAgainstManifest(staging) else "copy failed"
            if (problem == null && (arch == null || requiredFiles(arch).all { File(staging, it).isFile })) {
                val version = runCatching { JSONObject(File(staging, "manifest.json").readText()).optString("version") }
                    .getOrNull().orEmpty().ifEmpty { "manual" }
                if (swapIn(context, staging, version)) {
                    Log.i(TAG, "NPU pack installed from Download/$MANUAL_DIR ($version)")
                    return true
                }
            } else {
                Log.w(TAG, "Download/$MANUAL_DIR not used: ${problem ?: "files for $arch missing"}")
            }
            staging.deleteRecursively()
        }

        val upstream = File(downloads, UPSTREAM_MANUAL_DIR)
        if (arch != null && upstream.isDirectory) {
            val n = arch.removePrefix("v")
            val map = listOf(
                "jni/arm64-v8a/libQnnHtp.so" to "lib/libQnnHtp.so",
                "jni/arm64-v8a/libQnnSystem.so" to "lib/libQnnSystem.so",
                "jni/arm64-v8a/libQnnHtpPrepare.so" to "lib/libQnnHtpPrepare.so",
                "jni/arm64-v8a/libQnnHtpV${n}Stub.so" to "lib/libQnnHtpV${n}Stub.so",
                "adsp/libQnnHtpV${n}Skel.so" to "adsp/libQnnHtpV${n}Skel.so",
            )
            val optional = listOf("adsp/libQnnHtpV$n.so", "adsp/libqnnhtpv$n.cat")
            if (map.all { (src, _) -> File(upstream, src).let { it.canRead() && it.length() > 0 } }) {
                if (staging.exists()) staging.deleteRecursively()
                val ok = runCatching {
                    for ((src, dst) in map) File(upstream, src).copyTo(File(staging, dst), overwrite = true)
                    for (rel in optional) File(upstream, rel).takeIf { it.canRead() }?.copyTo(File(staging, rel), overwrite = true)
                    true
                }.getOrDefault(false)
                if (ok && swapIn(context, staging, "manual-$UPSTREAM_MANUAL_DIR")) {
                    Log.i(TAG, "NPU runtime installed from Download/$UPSTREAM_MANUAL_DIR ($arch)")
                    return true
                }
                staging.deleteRecursively()
            }
        }
        return false
    }

    internal fun sha256(file: File): String {
        val md = MessageDigest.getInstance("SHA-256")
        file.inputStream().use { input ->
            val buf = ByteArray(1 shl 16)
            while (true) {
                val n = input.read(buf)
                if (n <= 0) break
                md.update(buf, 0, n)
            }
        }
        return md.digest().joinToString("") { "%02x".format(it) }
    }
}
