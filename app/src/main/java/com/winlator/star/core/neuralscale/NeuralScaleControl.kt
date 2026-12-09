// The running game's upscaler: the control file the layer polls and the status file it writes.
// Ported from Winlator-NeuralScale v6 (michaelisomer-cyber, GPL-3.0, 6d102e33: Fsr4NpuManager
// writeLiveCtrl / readLiveStatus; formats as fsr4_layer.c read_live_ctrl / write_live_status).
package com.winlator.star.core.neuralscale

import android.content.Context
import android.util.Log
import java.io.File
import java.util.Locale

internal object NeuralScaleControl {
    private const val TAG = "NeuralScaleControl"
    const val CTRL_FILE = "winlator_fsr4_ctrl"
    const val STATUS_FILE = "winlator_fsr4_status"

    /** The layer writes ts_ms with every status; older than this means no frames go through it. */
    private const val STALE_MS = 3000L

    fun runDir(context: Context) = File(NeuralScaleNpu.root(context), "run")
    fun ctrlFile(context: Context) = File(runDir(context), CTRL_FILE)
    fun statusFile(context: Context) = File(runDir(context), STATUS_FILE)

    @Volatile private var active = false
    @Volatile private var requested: NeuralScaleSettings = NeuralScaleSettings.DEFAULT
    @Volatile private var npuUsable = false

    /** The game of the last launch has DLSS / XeSS / FSR files (NeuralScaleGameScan): the in-game menus show the
     *  upscaler for it even when it started without it (changes then apply at the next launch). */
    @Volatile var gameHasUpscaler = false

    /** A session starts with the upscaler on: the control file says what the launch settings say. */
    fun begin(context: Context, settings: NeuralScaleSettings, npuUsableNow: Boolean) {
        npuUsable = npuUsableNow
        requested = settings
        runDir(context).mkdirs()
        statusFile(context).delete()
        writeCtrl(context, settings)
        active = true
    }

    /** The session ended (or started without the upscaler). */
    fun end(context: Context) {
        active = false
        statusFile(context).delete()
    }

    fun sessionActive(@Suppress("UNUSED_PARAMETER") context: Context): Boolean = active

    fun write(context: Context, settings: NeuralScaleSettings) {
        if (!active) {
            Log.i(TAG, "no session with the upscaler: control not written")
            return
        }
        requested = settings
        writeCtrl(context, settings)
    }

    /** "enabled=…\nbackend=…\nengine=…\nnpu_sync=…\nsharpness=…\n", the lines read_live_ctrl parses. */
    fun controlText(settings: NeuralScaleSettings, npuUsable: Boolean): String {
        val backend = settings.backendId(npuUsable)
        return String.format(Locale.ROOT, "enabled=%d\nbackend=%s\nengine=%s\nnpu_sync=%s\nsharpness=%.2f\n",
            // Auto in a running session = the launch turned it on for this game.
            if (settings.enabled || settings.auto) 1 else 0, backend, backend, settings.npuSync,
            settings.sharpness.coerceIn(0, 100) / 100f)
    }

    private fun writeCtrl(context: Context, settings: NeuralScaleSettings) {
        val target = ctrlFile(context)
        val staged = File(target.parentFile, "$CTRL_FILE.tmp")
        runCatching {
            target.parentFile?.mkdirs()
            staged.writeText(controlText(settings, npuUsable))
            if (!staged.renameTo(target)) throw java.io.IOException("rename failed")
        }.onFailure {
            staged.delete()
            Log.w(TAG, "could not write the upscaler control file", it)
        }
    }

    fun readStatus(context: Context): NeuralScaleStatus? {
        if (!active) return null
        val text = runCatching { statusFile(context).takeIf { it.isFile }?.readText() }.getOrNull()
        return parseStatus(text, requested, npuUsable, System.currentTimeMillis())
    }

    /** [text] = the status file (null: none yet). Values as fsr4_layer.c write_live_status writes them. */
    internal fun parseStatus(text: String?, requested: NeuralScaleSettings, npuUsable: Boolean, nowMs: Long): NeuralScaleStatus {
        val askedNpu = requested.useNpu && requested.engine.npuCapable
        val values = text.orEmpty().lineSequence().mapNotNull { line ->
            val eq = line.indexOf('=')
            if (eq <= 0) null else line.substring(0, eq).trim() to line.substring(eq + 1).trim()
        }.toMap()
        if (values["layer"] != "1") {
            return NeuralScaleStatus(false, engineLabel(requested.backendId(npuUsable), null), null, null, null, null, null, false)
        }
        val ts = values["ts_ms"]?.toLongOrNull() ?: 0L
        val fresh = ts <= 0L || nowMs - ts <= STALE_MS
        val enabled = values["enabled"] != "0"
        val active = fresh && enabled && values["active"] == "1"
        val npu = active && values["npu"] == "1"
        val backend = values["backend"]?.takeIf { it.isNotEmpty() } ?: requested.backendId(npuUsable)
        fun size(v: String?) = v?.takeIf { it.isNotEmpty() && !it.startsWith("0x") && !it.endsWith("x0") }
        fun ms(v: String?) = v?.toLongOrNull()?.takeIf { it > 0 }?.let { it / 1000f }
        return NeuralScaleStatus(
            active = active,
            engineLabel = engineLabel(backend, if (active) npu else null),
            api = values["api"]?.takeIf { it.isNotEmpty() && !it.equals("None", ignoreCase = true) },
            renderSize = size(values["render"]),
            outputSize = size(values["output"]),
            gpuMs = if (active) ms(values["gpu_us"]) else null,
            npuMs = if (active && npu) ms(values["htp_us"]) else null,
            gpuFallback = active && askedNpu && !npu,
            waiting = enabled && values["active"] != "1",
        )
    }

    /** "FSR 4.1 Lite (NPU)" for a layer backend id; [ranOnNpu] (when known) decides the NPU/GPU mark of FSR 4. */
    fun engineLabel(backend: String, ranOnNpu: Boolean?): String {
        val b = backend.lowercase(Locale.ROOT)
        val fsr4 = when {
            b.startsWith("fsr4_1_full") || b.startsWith("fsr411_full") -> "FSR 4.1 Full"
            b.startsWith("fsr4_1_lite") || b.startsWith("fsr412_lite") || b.startsWith("fsr4") -> "FSR 4.1 Lite"
            else -> null
        }
        if (fsr4 != null) {
            val onNpu = ranOnNpu ?: b.endsWith("_npu")
            return "$fsr4 (${if (onNpu) "NPU" else "GPU"})"
        }
        return when {
            b.startsWith("sgsr2") -> "Snapdragon GSR 2"
            b.startsWith("fsr3") -> "FSR 3.1"
            b.startsWith("xess") -> "XeSS"
            b == "auto" -> "Auto"
            else -> backend
        }
    }
}
