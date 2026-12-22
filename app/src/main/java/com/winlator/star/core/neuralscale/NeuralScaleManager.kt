// Launch side of the NeuralScale upscaler: data files, Vulkan layer, bridge DLLs in the prefix and the
// session environment. Ported from Winlator-NeuralScale v6 (michaelisomer-cyber, GPL-3.0, 6d102e33:
// Fsr4NpuManager.prepareAndApply) with DroidDeck's port changes (feat/neural-upscaler: phone's own QNN runtime
// c18aa23a, NVAPI/NGX DLLs as files in system32 04a67aa7, staged DLLs refreshed when they change aabacc10).
package com.winlator.star.core.neuralscale

import android.app.ActivityManager
import android.content.Context
import android.util.Log
import com.winlator.star.container.Container
import com.winlator.star.container.Shortcut
import com.winlator.star.core.EnvVars
import com.winlator.star.core.FileUtils
import com.winlator.star.core.GpuSpoof
import com.winlator.star.core.TarCompressorUtils
import com.winlator.star.core.WineRegistryEditor
import com.winlator.star.xenvironment.ImageFs
import org.json.JSONObject
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.nio.file.Files
import java.util.Locale
import java.util.Properties

object NeuralScaleManager {
    private const val TAG = "NeuralScaleManager"

    const val LAYER_NAME = "VK_LAYER_WINLATOR_fsr4_npu"
    const val LAYER_SO = "libVkLayer_winlator_fsr4_npu.so"
    private const val LAYER_JSON = "VK_LAYER_WINLATOR_fsr4_npu.json"
    private const val CORE_ASSET = "neuralscale/neuralscale-core.tzst"
    private const val MANIFEST_ASSET = "neuralscale/$LAYER_JSON"

    /** The layer loads only while this is 1 (enable_environment of the manifest written here). */
    const val ENV_ENABLE = "WINLATOR_FSR4_ENABLE"
    const val ENV_DISABLE = "WINLATOR_FSR4_DISABLE_LAYER"
    /** Folder of the QNN libraries a pack session loads; also put on LD_LIBRARY_PATH by [appendQnnLibraryPath]. */
    const val ENV_QNN_LIB_DIR = "WINLATOR_FSR4_NATIVELIB_DIR"

    /** XeSS / FidelityFX / FSR 2/3 bridges: system32 plus Wine-builtin copies on WINEDLLPATH (=b,n beats a game's own). */
    private val FSR_BRIDGES = listOf(
        "libxess.dll", "ffx_fsr3upscaler_x64.dll", "ffx_fsr2_api_x64.dll", "amd_fidelityfx_vk.dll",
        "amd_fidelityfx_dx12.dll", "amd_fidelityfx_upscaler_vk.dll", "amd_fidelityfx_upscaler_dx12.dll",
        "amd_fidelityfx_loader_dx12.dll",
    )
    /** NGX core bridges, staged whenever the upscaler is on (v6: OptiPatcher-unlocked titles use them without a GPU spoof). */
    private val NGX_BRIDGES = listOf("nvngx.dll", "_nvngx.dll", "nvngx_dlss.dll")
    /** NVIDIA spoof only (DLSS games load it from system32). Shared with core.DxvkNvapi. */
    private const val NVAPI = "nvapi64.dll"
    private const val SYSTEM32 = "system32/"

    private const val NV_SIG_OVERRIDE = "{41FCC608-8496-4DEF-B43E-7D9BD675A6FF}"
    // CurrentControlSet links to ControlSet001 in Wine's registry, so only ControlSet001 is written (DroidDeck port).
    private val NGX_CORE_KEYS = listOf(
        "Software\\NVIDIA Corporation\\Global\\NGXCore",
        "System\\ControlSet001\\Services\\nvlddmkm\\NGXCore",
    )
    private val NGX_SIG_KEYS = listOf("Software\\NVIDIA Corporation\\Global", "System\\ControlSet001\\Services\\nvlddmkm")

    private val WINE_BUILTIN_SIG = "Wine builtin DLL\u0000".toByteArray(Charsets.US_ASCII)

    /** What [prepare] did for this launch; read by [applyEnv] on the same launch thread. */
    class Launch internal constructor(
        @JvmField val settings: NeuralScaleSettings,
        @JvmField val npu: NpuSupport?,
        /** Files staged: the session gets the env and the layer runs. */
        @JvmField val on: Boolean,
        /** One line for the session log, or null when there is nothing to say (off, never on). */
        @JvmField val detail: String?,
        internal val runtime: NeuralScaleNpu.Runtime = NeuralScaleNpu.Runtime.NONE,
        internal val dataDir: File? = null,
        internal val builtinDir: File? = null,
    )

    // ── Prefix ──────────────────────────────────────────────────────────────────────────────────────

    /**
     * Before core.DxvkNvapi.sync: nvapi64.dll back to what it was before this upscaler, so dxvk-nvapi's own
     * bookkeeping sees its file (or the prefix's); [prepare] puts ours back afterwards when this launch spoofs.
     */
    @JvmStatic
    fun releaseSharedSlots(prefixDir: File) {
        try {
            val p = PrefixFiles(prefixDir)
            if (p.has(SYSTEM32 + NVAPI)) p.restore(SYSTEM32 + NVAPI)?.let { Log.i(TAG, it) }
        } catch (t: Throwable) {
            Log.w(TAG, "nvapi64.dll release failed", t)
        }
    }

    /**
     * Every Wine launch, after core.DxvkNvapi.sync: with the upscaler on (effective settings of [shortcut] over
     * [container]), the data files, the layer manifest and the bridge DLLs in place; off, everything this put in the
     * prefix goes back. Never throws.
     */
    @JvmStatic
    @JvmOverloads
    fun prepare(context: Context, imageFs: ImageFs, prefixDir: File, container: Container?, shortcut: Shortcut?,
                gameDirs: List<File> = emptyList()): Launch {
        val settings = try { NeuralScale.settingsFor(container, shortcut) } catch (t: Throwable) { NeuralScaleSettings.DEFAULT }
        return try {
            // Auto: on for a game whose folder has DLSS / XeSS / FSR files; the NVIDIA spoof only with DLSS files.
            val found = NeuralScaleGameScan.scan(gameDirs)
            NeuralScaleControl.gameHasUpscaler = found.any
            NeuralScaleControl.gamePath = shortcut?.file?.path
            val autoNote = if (!settings.auto || gameDirs.isEmpty()) null
                else if (found.any) "auto: the game has ${found.names.joinToString(", ")}" +
                    (if (settings.gpuSpoof && !found.dlss) " (no DLSS files: NVIDIA spoof off)" else "")
                else "auto: off (no DLSS / XeSS / FSR files in the game folder)"
            val effective = if (settings.auto) settings.copy(enabled = found.any, gpuSpoof = settings.gpuSpoof && found.dlss)
                else settings
            if (!effective.enabled) {
                val undo = off(context, imageFs, prefixDir)
                Launch(settings, null, false, listOfNotNull(autoNote, undo).joinToString("; ").ifEmpty { null })
            } else {
                val l = on(context, imageFs, prefixDir, effective)
                if (autoNote == null) l
                else Launch(l.settings, l.npu, l.on, autoNote + (l.detail?.let { "; $it" } ?: ""), l.runtime, l.dataDir, l.builtinDir)
            }
        } catch (t: Throwable) {
            Log.e(TAG, "upscaler setup failed", t)
            val undo = runCatching { off(context, imageFs, prefixDir) }.getOrNull()
            Launch(settings, null, false, "setup failed (${t.message ?: t.javaClass.simpleName}), launched without it"
                + (undo?.let { "; $it" } ?: ""))
        }
    }

    private fun off(context: Context, imageFs: ImageFs, prefixDir: File): String? {
        NeuralScaleControl.end(context)
        manifestFile(imageFs).delete()
        File(imageFs.shareDir, "vulkan/explicit_layer.d/$LAYER_JSON").delete()
        builtinDir(imageFs).let { if (it.exists()) FileUtils.delete(it) }
        val p = PrefixFiles(prefixDir)
        if (!p.marker.isFile) return null
        val did = ArrayList<String>()
        for (slot in p.slots()) p.restore(slot)?.let { did.add(it) }
        if (p.registryAdded()) {
            removeNgxRegistry(prefixDir)
            p.setRegistryAdded(false)
            did.add("NGX registry keys removed")
        }
        p.finish()
        return "off: " + did.joinToString(", ").ifEmpty { "nothing left in the prefix" }
    }

    private fun on(context: Context, imageFs: ImageFs, prefixDir: File, settings: NeuralScaleSettings): Launch {
        fun fail(why: String): Launch {
            val undo = off(context, imageFs, prefixDir)
            return Launch(settings, null, false, "on, but $why: launched without it" + (undo?.let { "; $it" } ?: ""))
        }
        val core = ensureCore(context) ?: return fail("this build has no upscaler data ($CORE_ASSET)")
        val layer = File(context.applicationInfo.nativeLibraryDir, LAYER_SO)
        if (!layer.isFile) return fail("this build has no upscaler layer ($LAYER_SO)")

        var npu = NeuralScaleNpu.support(context)
        if (npu.state == NpuState.PACK_NEEDED && NeuralScaleNpu.importManualCopy(context)) npu = NeuralScaleNpu.support(context)
        val runtime = NeuralScaleNpu.runtime(npu)

        val data = File(core, "fsr4")
        linkNpu(context, data, runtime == NeuralScaleNpu.Runtime.PACK)
        // NPU graph caches outside the data folder (kept across app updates), shipped graphs copied in; the graph this
        // session does not start with is built in the prep process, so a later switch to it does not stall the game.
        val cacheKey = NeuralScaleCache.key(context, npu, runtime)
        NeuralScaleCache.link(context, data, cacheKey)
        if (cacheKey != null && npu.usable && settings.useNpu) {
            val starts = if (settings.engine == NeuralScaleEngine.FSR4_FULL) NeuralScaleCache.FULL else NeuralScaleCache.LITE
            val missing = NeuralScaleCache.GRAPHS.filter { it !== starts && NeuralScaleCache.cached(context, cacheKey, it) == null }
            if (missing.isNotEmpty()) NeuralScaleCache.prepare(context, missing.map { it.id })
        }
        writeManifest(context, imageFs, stageLayer(imageFs, layer))
        val dlls = File(core, "dll")
        val builtin = writeBuiltins(imageFs, dlls)

        val p = PrefixFiles(prefixDir)
        val wanted = (FSR_BRIDGES + NGX_BRIDGES + (if (settings.gpuSpoof) listOf(NVAPI) else emptyList()))
            .filter { File(dlls, it).isFile }.map { SYSTEM32 + it }
        val did = ArrayList<String>()
        for (slot in p.slots()) if (slot !in wanted) p.restore(slot)?.let { did.add(it) }
        var placed = 0
        for (slot in wanted) {
            val note = p.place(slot, File(dlls, slot.removePrefix(SYSTEM32)))
            if (note == null || !note.startsWith("skipped")) placed++
            if (note != null) did.add(note)
        }
        if (applyNgxRegistry(prefixDir)) {
            p.setRegistryAdded(true)
            did.add("NGX registry keys added")
        }
        p.finish()

        NeuralScaleControl.begin(context, settings, npu.usable)
        val backend = settings.backendId(npu.usable)
        val npuText = when (runtime) {
            NeuralScaleNpu.Runtime.SYSTEM -> "NPU ${npu.label} on the phone's own QNN runtime"
            NeuralScaleNpu.Runtime.PACK -> "NPU ${npu.label} on the NPU pack ${NeuralScaleNpu.packVersion(context) ?: ""}".trim()
            NeuralScaleNpu.Runtime.NONE -> "no usable NPU (${npu.state.name.lowercase(Locale.ROOT)}), GPU engines"
        }
        val coreVersion = runCatching { File(core, "VERSION").readText().trim() }.getOrNull()
        val detail = "${NeuralScaleControl.engineLabel(backend, null)} ($backend), $npuText, power ${settings.npuPower}, " +
            "sharpness ${settings.sharpness} %, DLSS spoof ${if (settings.gpuSpoof) "on" else "off"}; " +
            "data ${coreVersion ?: "?"}; prefix: $placed of ${wanted.size} bridge DLLs in system32" +
            (if (did.isEmpty()) "" else " (" + did.joinToString(", ") + ")")
        Log.i(TAG, detail)
        return Launch(settings, npu, true, detail, runtime, data, builtin)
    }

    // ── Data files, layer, builtin DLLs ─────────────────────────────────────────────────────────────

    /** The APK's data pack (dll/, fsr4/, VERSION) unpacked into app storage; again after every app update. Null without it. */
    private fun ensureCore(context: Context): File? {
        val root = NeuralScaleNpu.root(context).apply { mkdirs() }
        val core = File(root, "core")
        val present = runCatching { context.assets.open(CORE_ASSET).use { it.read() >= 0 } }.getOrDefault(false)
        if (!present) return null
        val size = FileUtils.getSize(context, CORE_ASSET)
        val updated = runCatching { context.packageManager.getPackageInfo(context.packageName, 0).lastUpdateTime }.getOrDefault(0L)
        val stamp = "${com.winlator.star.BuildConfig.VERSION_CODE}:$updated:$size"
        val stampFile = File(core, ".stamp")
        if (File(core, "fsr4").isDirectory && File(core, "dll").isDirectory &&
            runCatching { stampFile.readText().trim() }.getOrNull() == stamp) return core

        val staging = File(root, "core.new")
        if (staging.exists()) FileUtils.delete(staging)
        staging.mkdirs()
        val ok = TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, context, CORE_ASSET, staging) &&
            File(staging, "fsr4").isDirectory && File(staging, "dll").isDirectory
        if (!ok) {
            FileUtils.delete(staging)
            Log.w(TAG, "$CORE_ASSET did not unpack")
            return if (File(core, "fsr4").isDirectory && File(core, "dll").isDirectory) core else null
        }
        FileUtils.writeString(File(staging, ".stamp"), stamp)
        val old = File(root, "core.old")
        if (old.exists()) FileUtils.delete(old)
        // The NPU links in core/fsr4 point into the pack and the cache folder; only the links go with the old tree.
        unlinkNpu(File(core, "fsr4"))
        NeuralScaleCache.unlink(File(core, "fsr4"))
        if (core.exists() && !core.renameTo(old)) {
            FileUtils.delete(staging)
            return null
        }
        if (!staging.renameTo(core)) {
            old.renameTo(core)
            FileUtils.delete(staging)
            return null
        }
        if (old.exists()) FileUtils.delete(old)
        Log.i(TAG, "upscaler data unpacked: " + runCatching { File(core, "VERSION").readText().trim() }.getOrDefault("?"))
        return core
    }

    /** [ensureCore] for NeuralScalePrepService (no game session). */
    internal fun unpackCore(context: Context): File? = ensureCore(context)

    /** [linkNpu] for NeuralScalePrepService. */
    internal fun linkNpuData(context: Context, data: File, pack: Boolean) = linkNpu(context, data, pack)

    private fun isLink(f: File) = runCatching { Files.isSymbolicLink(f.toPath()) }.getOrDefault(false)

    /**
     * The NPU pack's skels and libraries where the layer looks in its data folder: <data>/adsp and
     * <data>/jni/arm64-v8a as links into the pack, only for a pack session (a phone's own runtime must not see them).
     */
    private fun linkNpu(context: Context, data: File, pack: Boolean) {
        val adsp = File(data, "adsp")
        val jni = File(data, "jni/arm64-v8a")
        if (!pack) {
            unlinkNpu(data)
            return
        }
        // A real folder of that name came with the data pack: it stays and the layer uses it.
        if (!adsp.exists() || isLink(adsp)) FileUtils.symlink(NeuralScaleNpu.packAdspDir(context), adsp)
        else Log.w(TAG, "data pack has its own adsp/; NPU pack skels not linked")
        jni.parentFile?.mkdirs()
        if (!jni.exists() || isLink(jni)) FileUtils.symlink(NeuralScaleNpu.packLibDir(context), jni)
        else Log.w(TAG, "data pack has its own jni/arm64-v8a/; NPU pack libraries not linked")
    }

    private fun unlinkNpu(data: File) {
        for (f in listOf(File(data, "adsp"), File(data, "jni/arm64-v8a"))) if (isLink(f)) f.delete()
    }

    /**
     * The APK's layer library copied to imagefs usr/lib, next to the other Vulkan layers (as
     * ImageFsInstaller.installGfxTagLayer does); again after an app update. The APK's own copy when that fails.
     */
    private fun stageLayer(imageFs: ImageFs, src: File): File {
        val dst = File(imageFs.libDir, LAYER_SO)
        val stamp = File(imageFs.libDir, ".neuralscale-layer-stamp")
        val want = "${src.length()}:${src.lastModified()}"
        if (dst.isFile && dst.length() == src.length() && runCatching { stamp.readText().trim() }.getOrNull() == want) return dst
        val tmp = File(imageFs.libDir, "$LAYER_SO.staging")
        if (!FileUtils.copy(src, tmp) || !tmp.renameTo(dst)) {
            tmp.delete()
            Log.w(TAG, "$LAYER_SO not staged in imagefs, using the APK's copy")
            return src
        }
        FileUtils.writeString(stamp, want)
        return dst
    }

    private fun manifestFile(imageFs: ImageFs) = File(imageFs.shareDir, "vulkan/implicit_layer.d/$LAYER_JSON")

    /**
     * The layer's implicit manifest in imagefs (found through XDG_DATA_DIRS like the other bundled layers), pointing
     * at the copy of the library [stageLayer] made. The APK's manifest when it has one, else NeuralScale v6's; either way
     * gated by [ENV_ENABLE] so a session without the upscaler never loads it.
     */
    private fun writeManifest(context: Context, imageFs: ImageFs, library: File) {
        val json = runCatching { JSONObject(FileUtils.readString(context, MANIFEST_ASSET)) }.getOrNull()
            ?: JSONObject().put("file_format_version", "1.0.0").put("layer", JSONObject()
                .put("name", LAYER_NAME)
                .put("type", "GLOBAL")
                .put("api_version", "1.3.275")
                .put("implementation_version", "1")
                .put("description", "Winlator-NeuralScale FSR 4 / Hexagon NPU upscaler layer"))
        val layer = json.optJSONObject("layer") ?: JSONObject().also { json.put("layer", it) }
        if (layer.optString("name").isEmpty()) layer.put("name", LAYER_NAME)
        layer.put("library_path", library.absolutePath)
        layer.put("enable_environment", JSONObject().put(ENV_ENABLE, "1"))
        layer.put("disable_environment", JSONObject().put(ENV_DISABLE, "1"))
        val text = json.toString(2) + "\n"
        val target = manifestFile(imageFs)
        if (runCatching { target.readText() }.getOrNull() == text) return
        target.parentFile?.mkdirs()
        File(imageFs.shareDir, "vulkan/explicit_layer.d/$LAYER_JSON").delete()
        FileUtils.writeString(target, text)
    }

    private fun builtinDir(imageFs: ImageFs) = File(imageFs.libDir, "neuralscale-builtin")

    /**
     * Wine-builtin-stamped copies of the XeSS / FidelityFX / FSR 2/3 bridges for WINEDLLPATH (v6
     * installBuiltinOverrideDlls): with "=b,n" they win over a game's own copy without touching the game folder.
     */
    private fun writeBuiltins(imageFs: ImageFs, dlls: File): File? {
        val root = builtinDir(imageFs)
        val dirs = listOf(File(root, "x86_64-windows"), File(root, "aarch64-windows"), root)
        var any = false
        for (name in FSR_BRIDGES) {
            val src = File(dlls, name)
            if (!src.isFile) continue
            val bytes = runCatching { src.readBytes() }.getOrNull() ?: continue
            if (bytes.size >= 0x80 && bytes[0] == 'M'.code.toByte() && bytes[1] == 'Z'.code.toByte()) {
                val peOffset = (bytes[0x3C].toInt() and 0xFF) or ((bytes[0x3D].toInt() and 0xFF) shl 8) or
                    ((bytes[0x3E].toInt() and 0xFF) shl 16) or ((bytes[0x3F].toInt() and 0xFF) shl 24)
                if (peOffset >= 0x40 + WINE_BUILTIN_SIG.size && peOffset < bytes.size)
                    System.arraycopy(WINE_BUILTIN_SIG, 0, bytes, 0x40, WINE_BUILTIN_SIG.size)
            }
            for (d in dirs) {
                val dst = File(d, name)
                if (dst.isFile && dst.length() == bytes.size.toLong() && runCatching { dst.readBytes().contentEquals(bytes) }.getOrDefault(false)) continue
                d.mkdirs()
                val tmp = File(d, "$name.tmp")
                runCatching {
                    tmp.writeBytes(bytes)
                    if (!tmp.renameTo(dst)) throw java.io.IOException("rename")
                }.onFailure { tmp.delete(); Log.w(TAG, "builtin $name not staged in $d", it) }
            }
            any = true
        }
        return if (any) root else null
    }

    // ── NGX registry ────────────────────────────────────────────────────────────────────────────────

    /** NGX core location + NVIDIA signature override in system.reg, which DLSS games read to load nvngx. True when added now. */
    private fun applyNgxRegistry(prefixDir: File): Boolean {
        val reg = File(prefixDir, "system.reg")
        if (!reg.isFile) return false
        WineRegistryEditor(reg).use { r ->
            if (NGX_CORE_KEYS.all { r.getStringValue(it, "FullPath") != null }) return false
            for (k in NGX_SIG_KEYS) r.setHexValue(k, NV_SIG_OVERRIDE, byteArrayOf(1))
            for (k in NGX_CORE_KEYS) {
                r.setStringValue(k, "FullPath", "C:\\windows\\system32")
                r.setStringValue(k, "NGXPath", "C:\\windows\\system32")
                r.setDwordValue(k, "Enable", 1)
            }
        }
        return true
    }

    private fun removeNgxRegistry(prefixDir: File) {
        val reg = File(prefixDir, "system.reg")
        if (!reg.isFile) return
        runCatching {
            WineRegistryEditor(reg).use { r ->
                for (k in NGX_CORE_KEYS) r.removeKey(k)
                for (k in NGX_SIG_KEYS) r.removeValue(k, NV_SIG_OVERRIDE)
            }
        }.onFailure { Log.w(TAG, "NGX registry keys not removed", it) }
    }

    // ── Environment ─────────────────────────────────────────────────────────────────────────────────

    /**
     * The session env for [launch] (launch worker thread, after the user's env vars and the GPU spoof are merged):
     * nothing is replaced that [envVars] already has; WINEDLLOVERRIDES / WINEDLLPATH are added to. Returns the
     * session log line, or null when there is nothing to say.
     */
    @JvmStatic
    fun applyEnv(context: Context, launch: Launch?, envVars: EnvVars, maxDeviceMemoryMb: Int): String? {
        if (launch == null) return null
        if (!launch.on || launch.dataDir == null) return launch.detail
        val s = launch.settings
        val npuUsable = launch.npu?.usable == true
        val said = ArrayList<String>()
        fun put(key: String, value: String) {
            if (envVars.has(key)) said.add("$key=${envVars.get(key)} (yours, kept)")
            else { envVars.put(key, value); said.add("$key=$value") }
        }
        val backend = s.backendId(npuUsable)
        val data = launch.dataDir.absolutePath
        put(ENV_ENABLE, "1")
        put("WINLATOR_FSR4_DIR", data)
        put("DM_FSR4_DIR", data)
        put("WINLATOR_FSR4_BACKEND", backend)
        put("WINLATOR_FSR4_ENGINE", backend)
        put("WINLATOR_FSR4_NPU_SYNC", s.npuSync)
        put("WINLATOR_FSR4_SHARPNESS", String.format(Locale.ROOT, "%.2f", s.sharpness.coerceIn(0, 100) / 100f))
        put("WINLATOR_FSR4_POWER", s.npuPower)
        put("WINLATOR_FSR4_PRESET", "auto")
        put("WINLATOR_FSR4_CTRL_FILE", NeuralScaleControl.ctrlFile(context).absolutePath)
        put("WINLATOR_FSR4_STATUS_FILE", NeuralScaleControl.statusFile(context).absolutePath)
        val vram = if (maxDeviceMemoryMb > 0) maxDeviceMemoryMb else autoVramMb(context)
        put("WINLATOR_FSR4_VRAM_MB", vram.toString())
        put("WINLATOR_FSR4_VRAM_OVERRIDE", if (maxDeviceMemoryMb > 0) "1" else "0")

        val vendorAdsp = "/vendor/dsp/cdsp;/vendor/lib/rfsa/adsp;/system/lib/rfsa/adsp;/vendor/dsp"
        when (launch.runtime) {
            NeuralScaleNpu.Runtime.PACK -> {
                launch.npu?.htpArch?.let { put("WINLATOR_FSR4_HTP_ARCH", it) }
                put(ENV_QNN_LIB_DIR, NeuralScaleNpu.packLibDir(context).absolutePath)
                put("ADSP_LIBRARY_PATH", NeuralScaleNpu.packAdspDir(context).absolutePath + ";" + vendorAdsp)
            }
            NeuralScaleNpu.Runtime.SYSTEM -> {
                launch.npu?.htpArch?.let { put("WINLATOR_FSR4_HTP_ARCH", it) }
                put("ADSP_LIBRARY_PATH", vendorAdsp)
            }
            NeuralScaleNpu.Runtime.NONE -> {}
        }
        // The layer's own NPU check only knows SM8750/SM8850 and Adreno 830/840 with a staged skel; tell it the answer
        // (1 = usable on this phone's own runtime or the pack, 0 = GPU only, e.g. an Elite before the pack is in).
        put("WINLATOR_FSR4_NPU", if (npuUsable && launch.runtime != NeuralScaleNpu.Runtime.NONE && s.useNpu) "1" else "0")

        launch.builtinDir?.let { dir ->
            val own = envVars.get("WINEDLLPATH")
            if (own.split(':').none { it == dir.absolutePath })
                envVars.put("WINEDLLPATH", if (own.isEmpty()) dir.absolutePath else dir.absolutePath + ":" + own)
            said.add("WINEDLLPATH+=" + dir.name)
        }
        val overrides = ArrayList<Pair<List<String>, String>>()
        overrides.add(FSR_BRIDGES.map { it.removeSuffix(".dll") } to "b,n")
        overrides.add(listOf("nvngx", "_nvngx") to "n,b")
        if (s.gpuSpoof) overrides.add(listOf("nvapi64") to "n,b")
        val kept = ArrayList<String>()
        val before = envVars.get("WINEDLLOVERRIDES")
        val after = withDllOverrides(before, overrides, kept)
        if (after != before) envVars.put("WINEDLLOVERRIDES", after)
        said.add("WINEDLLOVERRIDES+=bridges" + if (kept.isEmpty()) "" else " (yours kept for ${kept.joinToString(",")})")

        // Loaded once, through its implicit manifest; an explicit request too would chain it twice.
        val layers = envVars.get("VK_INSTANCE_LAYERS")
        if (layers.isNotEmpty()) {
            val rest = layers.split(':').filter { it.isNotEmpty() && it != LAYER_NAME }
            if (rest.isEmpty()) envVars.remove("VK_INSTANCE_LAYERS") else envVars.put("VK_INSTANCE_LAYERS", rest.joinToString(":"))
        }

        if (s.gpuSpoof) {
            put("WINLATOR_FSR4_SPOOF_DLSS", "1")
            put("WINLATOR_FSR4_GPU_SPOOF", "rtx")
            put("WINLATOR_FSR4_SIGFIX", "1")
            // The DroidDeck build of the bridges reads its own name for the NGX signature hooks.
            put("DROIDDECK_UPSCALE_SIGFIX", "1")
            put("PROTON_ENABLE_NVAPI", "1")
            put("PROTON_FORCE_NVAPI", "1")
            put("DXVK_ENABLE_NVAPI", "1")
            put("WINE_HIDE_NVIDIA_GPU", "0")
            put("WRAPPER_DEVICE_NAME", "NVIDIA GeForce RTX 2060")
            put("WRAPPER_VENDOR_ID", 0x10de.toString())
            put("WRAPPER_DEVICE_ID", 0x1f08.toString())
            val ours = LinkedHashMap<String, String>()
            ours["dxgi.hideNvidiaGpu"] = "False"
            for (api in listOf("dxgi", "d3d9")) {
                ours["$api.customVendorId"] = GpuSpoof.pciHex(0x10de)
                ours["$api.customDeviceId"] = GpuSpoof.pciHex(0x1f08)
            }
            val m = GpuSpoof.mergeDxvkConfig(envVars.get("DXVK_CONFIG"), null, ours)
            if (m.value.isNotEmpty()) envVars.put("DXVK_CONFIG", m.value)
            said.add("DXVK_CONFIG+=RTX 2060 ids" + if (m.kept.isEmpty()) "" else " (yours kept: ${m.kept.joinToString(",")})")
        } else {
            put("WINLATOR_FSR4_SPOOF_DLSS", "0")
            put("WINLATOR_FSR4_GPU_SPOOF", "off")
        }
        return launch.detail + "; env " + said.joinToString(" ")
    }

    /** About three quarters of the phone's memory, which v6 reports as the GPU's when nothing sets a size. */
    private fun autoVramMb(context: Context): Int = runCatching {
        val am = context.getSystemService(ActivityManager::class.java)
        val mi = ActivityManager.MemoryInfo().also { am.getMemoryInfo(it) }
        val total = mi.totalMem / (1024L * 1024L)
        if (total >= 1024L) (total * 3L / 4L).coerceIn(1024L, 32768L).toInt() else 8192
    }.getOrDefault(8192)

    /**
     * [existing] WINEDLLOVERRIDES with each group of [add] appended for the dlls it does not name yet; a dll the
     * user already overrides stays theirs (reported through [keptOut]). Grouped entries ("a,b=n") are understood.
     */
    internal fun withDllOverrides(existing: String?, add: List<Pair<List<String>, String>>, keptOut: MutableList<String>?): String {
        val e = existing?.trim().orEmpty()
        val named = HashSet<String>()
        for (entry in e.split(';')) {
            val eq = entry.indexOf('=')
            val dlls = if (eq >= 0) entry.substring(0, eq) else entry
            for (d in dlls.split(',')) {
                val n = d.trim().lowercase(Locale.ROOT).removeSuffix(".dll")
                if (n.isNotEmpty()) named.add(n)
            }
        }
        val parts = ArrayList<String>()
        for ((dlls, mode) in add) {
            val fresh = dlls.filter { d -> (d.lowercase(Locale.ROOT) !in named).also { if (!it) keptOut?.add(d) } }
            if (fresh.isNotEmpty()) parts.add(fresh.joinToString(",") + "=" + mode)
        }
        if (parts.isEmpty()) return e
        val ours = parts.joinToString(";")
        return when {
            e.isEmpty() -> ours
            e.endsWith(";") -> e + ours
            else -> "$e;$ours"
        }
    }

    /**
     * Guest launcher, after every env merge: a pack session's QNN library folder onto LD_LIBRARY_PATH, where
     * libQnnHtp.so finds its libQnnHtpV<NN>Stub.so by name. Nothing for other sessions.
     */
    @JvmStatic
    fun appendQnnLibraryPath(envVars: EnvVars) {
        if (envVars.get(ENV_ENABLE) != "1") return
        val dir = envVars.get(ENV_QNN_LIB_DIR)
        if (dir.isEmpty() || !File(dir).isDirectory) return
        val cur = envVars.get("LD_LIBRARY_PATH")
        if (cur.split(':').any { it == dir }) return
        envVars.put("LD_LIBRARY_PATH", if (cur.isEmpty()) dir else "$cur:$dir")
    }

    /** The session is over (activity destroyed). The prefix is put back by the next launch with the upscaler off. */
    @JvmStatic
    fun endSession(context: Context) {
        runCatching { NeuralScaleControl.end(context) }
    }

    // ── Prefix bookkeeping ──────────────────────────────────────────────────────────────────────────

    /**
     * What this upscaler put in a prefix, in <prefix>/bannerlator-neuralscale/installed.properties: per slot (path under
     * drive_c/windows) whether there was a file before ("backup", kept in backup/<slot>) or not ("absent"), and the
     * sha256 of every file we placed there. A file counts as ours only by that hash, so something that replaced it
     * since (a Wine update, dxvk-nvapi) is never deleted. The marker is written before each file goes in, and files
     * land through a temporary file and a rename, so an interrupted launch leaves nothing the next one can't finish.
     */
    private class PrefixFiles(prefixDir: File) {
        val windows = File(prefixDir, "drive_c/windows")
        val state = File(prefixDir, "bannerlator-neuralscale")
        val marker = File(state, "installed.properties")
        private val props = Properties().also { p ->
            if (marker.isFile) runCatching { FileInputStream(marker).use { p.load(it) } }
        }
        private val shaCache = HashMap<String, String>()

        fun slots(): List<String> = props.stringPropertyNames().filter { it.endsWith(".dll") }.sorted()
        fun has(slot: String) = props.getProperty(slot) != null
        fun registryAdded() = props.getProperty("ngx_registry") == "added"
        fun setRegistryAdded(added: Boolean) {
            if (added) props.setProperty("ngx_registry", "added") else props.remove("ngx_registry")
            store()
        }

        private fun sha(f: File): String = shaCache.getOrPut(f.absolutePath) { NeuralScaleNpu.sha256(f) }
        private fun known(slot: String) = props.getProperty("$slot.sha256", "").split(',').filter { it.isNotEmpty() }.toSet()
        private fun isOurs(slot: String, target: File) = target.isFile && known(slot).let { it.isNotEmpty() && sha(target) in it }

        private fun addSha(slot: String, sha: String) {
            val k = known(slot)
            if (sha !in k) props.setProperty("$slot.sha256", (k + sha).joinToString(","))
        }

        /** [source] into [slot]; null when it was already there, else a short note. */
        fun place(slot: String, source: File): String? {
            val target = File(windows, slot)
            val parent = target.parentFile
            if (parent == null || !parent.isDirectory) return "skipped $slot (no ${parent?.name} in this prefix)"
            val want = sha(source)
            val backup = File(state, "backup/$slot")
            if (target.isFile && sha(target) == want) {
                if (props.getProperty(slot) == null || want !in known(slot)) {
                    // The same file was there before us: kept as the prefix's own, so a restore leaves it there.
                    if (props.getProperty(slot) == null) {
                        if (!backup.isFile) copyAtomically(target, backup)
                        props.setProperty(slot, "backup")
                    }
                    addSha(slot, want)
                    store()
                }
                return null
            }
            if (target.isFile && !isOurs(slot, target)) {
                // The file there now is the prefix's own (first time, or something replaced ours since): it is what goes back.
                copyAtomically(target, backup)
                props.setProperty(slot, "backup")
            } else if (props.getProperty(slot) == null) {
                props.setProperty(slot, if (backup.isFile) "backup" else "absent")
            }
            addSha(slot, want)
            store()
            copyAtomically(source, target)
            shaCache.remove(target.absolutePath)
            return slot.substringAfterLast('/') + if (props.getProperty(slot) == "backup") " (prefix's own kept)" else ""
        }

        /** [slot] back to what it was before us; a note for the log. */
        fun restore(slot: String): String? {
            val target = File(windows, slot)
            val backup = File(state, "backup/$slot")
            val name = slot.substringAfterLast('/')
            val note: String
            if (target.isFile && !isOurs(slot, target)) {
                backup.delete()
                note = "$name left as is (not ours)"
            } else {
                if (target.exists()) target.delete()
                note = if (backup.isFile) {
                    if (!backup.renameTo(target)) { copyAtomically(backup, target); backup.delete() }
                    "$name: prefix's own back"
                } else "$name removed"
            }
            props.remove(slot)
            props.remove("$slot.sha256")
            store()
            return note
        }

        /** Drops the bookkeeping once nothing is left in the prefix. */
        fun finish() {
            if (slots().isNotEmpty() || registryAdded()) return
            marker.delete()
            deleteEmptyDirs(File(state, "backup"))
            state.delete()
        }

        private fun store() {
            state.mkdirs()
            val tmp = File(state, "installed.properties.tmp")
            FileOutputStream(tmp).use { out ->
                props.store(out, "Bannerlator: NeuralScale upscaler files in this prefix (see core/neuralscale/NeuralScaleManager)")
                out.fd.sync()
            }
            if (!tmp.renameTo(marker)) throw java.io.IOException("could not write $marker")
        }

        private fun copyAtomically(src: File, dst: File) {
            dst.parentFile?.mkdirs()
            val tmp = File(dst.parentFile, "." + dst.name + ".bannerlator-tmp")
            FileInputStream(src).use { input ->
                FileOutputStream(tmp).use { out ->
                    input.copyTo(out, 1 shl 16)
                    out.fd.sync()
                }
            }
            if (!tmp.renameTo(dst)) {
                tmp.delete()
                throw java.io.IOException("could not write $dst")
            }
        }

        private fun deleteEmptyDirs(dir: File) {
            dir.listFiles()?.forEach { if (it.isDirectory) deleteEmptyDirs(it) }
            dir.delete()
        }
    }
}
