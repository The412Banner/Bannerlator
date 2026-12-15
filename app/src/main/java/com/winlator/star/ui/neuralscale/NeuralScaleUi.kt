// What every upscaler settings screen shares (core.neuralscale): the choices and their names, when the NPU controls are
// greyed out and why, the NPU state and pack download, the running game's container and shortcut, and the status line.
// The Classic screens and the in-game menus draw NeuralScaleBlock; the Deck / Lab / XMB settings editors show the same
// settings as registry rows (ui/deck/settings/NeuralScaleRows.kt).
package com.winlator.star.ui.neuralscale

import android.content.Context
import android.os.Handler
import android.os.Looper
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import com.winlator.star.R
import com.winlator.star.XServerDisplayActivity
import com.winlator.star.container.Container
import com.winlator.star.container.Shortcut
import com.winlator.star.core.neuralscale.NeuralScale
import com.winlator.star.core.neuralscale.NeuralScaleEngine
import com.winlator.star.core.neuralscale.NeuralScaleSettings
import com.winlator.star.core.neuralscale.NeuralScaleStatus
import com.winlator.star.core.neuralscale.NpuState
import com.winlator.star.core.neuralscale.NpuSupport
import com.winlator.star.ui.findActivity
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean

/** Resolves a string id (with format arguments) in the language of the screen that draws it. */
class NsText(private val get: (Int, Array<out Any?>) -> String) {
    operator fun invoke(id: Int, vararg args: Any?): String = get(id, args)

    companion object {
        /** Lab's language (the Deck / Lab / XMB screens and the in-game menus, which use L() for the rest). */
        val LAB = NsText { id, args -> com.winlator.star.ui.simple.LabLang.text(id, *args) }

        /** The app's language (the Classic screens). */
        fun of(context: Context) = NsText { id, args -> if (args.isEmpty()) context.getString(id) else context.getString(id, *args) }
    }
}

object NeuralScaleUi {
    // Focus ids of the block's controls, in the order they are drawn (the Classic game dialog's D-pad order).
    const val ID_USE_CONTAINER = "nsUseContainer"
    const val ID_ENABLED = "nsEnabled"
    const val ID_ENGINE = "nsEngine"
    const val ID_USE_NPU = "nsUseNpu"
    const val ID_DOWNLOAD = "nsNpuDownload"
    const val ID_NPU_POWER = "nsNpuPower"
    const val ID_NPU_SYNC = "nsNpuSync"
    const val ID_SHARPNESS = "nsSharpness"
    const val ID_GPU_SPOOF = "nsGpuSpoof"
    const val ID_PREP = "nsNpuPrep"

    val ENGINES: List<NeuralScaleEngine> = NeuralScaleEngine.values().toList()
    val POWERS: List<String> = NeuralScaleSettings.POWERS
    val SYNCS: List<String> = listOf(NeuralScaleSettings.SYNC_ASYNC, NeuralScaleSettings.SYNC_SYNC)

    fun engineLabel(e: NeuralScaleEngine): Int = when (e) {
        NeuralScaleEngine.AUTO -> R.string.neuralscale_engine_auto
        NeuralScaleEngine.FSR4_FULL -> R.string.neuralscale_engine_fsr4_full
        NeuralScaleEngine.FSR4_LITE -> R.string.neuralscale_engine_fsr4_lite
        NeuralScaleEngine.SGSR2 -> R.string.neuralscale_engine_sgsr2
        NeuralScaleEngine.FSR3 -> R.string.neuralscale_engine_fsr3
    }

    fun powerLabel(p: String): Int = when (p) {
        NeuralScaleSettings.POWER_TURBO -> R.string.neuralscale_power_turbo
        NeuralScaleSettings.POWER_BURST -> R.string.neuralscale_power_burst
        NeuralScaleSettings.POWER_LOW -> R.string.neuralscale_power_low
        else -> R.string.neuralscale_power_balanced
    }

    /** The upscaler row: Auto (on for games with DLSS / XeSS / FSR files), On, Off. */
    val MODES: List<String> = NeuralScaleSettings.MODES

    fun modeLabel(m: String): Int = when (m) {
        NeuralScaleSettings.MODE_ON -> R.string.neuralscale_mode_on
        NeuralScaleSettings.MODE_OFF -> R.string.neuralscale_mode_off
        else -> R.string.neuralscale_mode_auto
    }

    fun syncLabel(s: String): Int =
        if (s == NeuralScaleSettings.SYNC_SYNC) R.string.neuralscale_sync_sync else R.string.neuralscale_sync_async

    /**
     * Why the NPU controls (Use NPU, NPU power, NPU sync) are greyed out with [engine] on this device, or null when they
     * can be used. [npu] is null while the device is still being checked.
     */
    fun npuReason(engine: NeuralScaleEngine, npu: NpuSupport?, text: NsText): String? = when {
        npu == null -> text(R.string.neuralscale_npu_checking)
        !npu.supported -> npu.label
        npu.state == NpuState.PACK_NEEDED -> text(R.string.neuralscale_npu_pack_needed)
        !npu.usable -> npu.label
        !engine.npuCapable -> text(R.string.neuralscale_npu_gpu_engine)
        else -> null
    }

    /** The download line is shown: the device needs the NPU pack and the screen may download it. */
    fun downloadShown(settings: NeuralScaleSettings, allowDownload: Boolean): Boolean =
        allowDownload && settings.onOrAuto && NeuralScaleNpuState.support?.state == NpuState.PACK_NEEDED

    /** The "Prepare NPU" row is shown: the upscaler can run and runs on a usable NPU. */
    fun prepShown(settings: NeuralScaleSettings, npu: NpuSupport?): Boolean =
        settings.onOrAuto && settings.useNpu && npu?.usable == true

    /** "Prepare NPU", "Preparing NPU: FSR 4 Full…", "NPU ready (FSR 4 Lite + Full)" or "NPU preparation failed". */
    internal fun prepLabel(p: com.winlator.star.core.neuralscale.NeuralScaleCache.PrepState?, text: NsText): String = when {
        p == null -> text(R.string.neuralscale_prep)
        p.running != null -> text(R.string.neuralscale_prep_running, if (p.running == "full") "FSR 4 Full" else "FSR 4 Lite")
        p.allReady -> text(R.string.neuralscale_prep_ready)
        p.failed != null -> text(R.string.neuralscale_prep_failed)
        else -> text(R.string.neuralscale_prep)
    }

    /** The Prepare button's text: "Prepare NPU", "Preparing… 37 %", "Ready · 100 %". */
    internal fun prepButtonText(p: com.winlator.star.core.neuralscale.NeuralScaleCache.PrepState?, text: NsText): String = when {
        p?.running != null -> text(R.string.neuralscale_prep_progress, ((p.fraction ?: 0f) * 100f).toInt().coerceIn(0, 99))
        p?.allReady == true -> text(R.string.neuralscale_prep_button_ready, 100)
        else -> text(R.string.neuralscale_prep)
    }

    /** The button's fill: 0..1 while it builds, 1 when both graphs are saved, null otherwise (plain button). */
    internal fun prepProgress(p: com.winlator.star.core.neuralscale.NeuralScaleCache.PrepState?): Float? = when {
        p?.running != null -> p.fraction ?: 0f
        p?.allReady == true -> 1f
        else -> null
    }

    /** The focusable controls [NeuralScaleBlock] draws for [settings], in order. [useContainer]: the game has its own values. */
    fun visibleIds(settings: NeuralScaleSettings, useContainer: Boolean, allowDownload: Boolean): List<String> = buildList {
        if (useContainer) add(ID_USE_CONTAINER)
        add(ID_ENABLED)
        if (!settings.onOrAuto) return@buildList
        add(ID_ENGINE)
        add(ID_USE_NPU)
        if (downloadShown(settings, allowDownload) && NeuralScaleNpuState.progress == null) add(ID_DOWNLOAD)
        if (prepShown(settings, NeuralScaleNpuState.support)) add(ID_PREP)
        add(ID_NPU_POWER)
        add(ID_NPU_SYNC)
        add(ID_SHARPNESS)
        add(ID_GPU_SPOOF)
    }

    /** "Download NPU pack (120 MB)", the progress while it runs, or the last error. */
    fun downloadLabel(context: Context, text: NsText): String {
        val st = NeuralScaleNpuState
        st.progress?.let { return text(R.string.neuralscale_npu_downloading, (it.coerceIn(0f, 1f) * 100).toInt()) }
        val size = st.packSize
        return if (size != null && size > 0) text(R.string.neuralscale_npu_download_size, android.text.format.Formatter.formatShortFileSize(context, size))
        else text(R.string.neuralscale_npu_download)
    }

    /** One line about the running upscaler: engine, sizes, GPU / NPU ms and "GPU fallback". */
    fun statusLine(st: NeuralScaleStatus?, text: NsText): String {
        if (st != null && !st.active && st.waiting) return text(R.string.neuralscale_status_waiting)
        if (st == null || !st.active) return text(R.string.neuralscale_status_idle)
        fun ms(v: Float) = String.format(Locale.getDefault(), "%.1f", v)
        val parts = buildList {
            if (st.engineLabel.isNotEmpty()) add(st.engineLabel)
            if (!st.renderSize.isNullOrEmpty() && !st.outputSize.isNullOrEmpty()) add("${sizeLabel(st.renderSize)} → ${sizeLabel(st.outputSize)}")
            st.gpuMs?.let { add(text(R.string.neuralscale_status_gpu_ms, ms(it))) }
            st.npuMs?.let { add(text(R.string.neuralscale_status_npu_ms, ms(it))) }
            if (st.gpuFallback) add(text(R.string.neuralscale_status_gpu_fallback))
        }
        return parts.joinToString(" · ").ifEmpty { text(R.string.neuralscale_status_idle) }
    }

    /** Render scale of the usual DLSS / FSR / XeSS quality modes: Quality, Balanced, Performance, Ultra performance. */
    private val MODE_SCALES = floatArrayOf(1.5f, 1.7f, 2f, 3f)

    /** "1920x1080", "1920x1080 (16:9)" or "1920×1080" to its width and height; null when it holds no size. */
    fun parseSize(value: String?): Pair<Int, Int>? {
        val m = Regex("""(\d{2,5})\s*[x×]\s*(\d{2,5})""").find(value ?: return null) ?: return null
        val w = m.groupValues[1].toInt()
        val h = m.groupValues[2].toInt()
        return if (w > 0 && h > 0) w to h else null
    }

    fun sizeLabel(w: Int, h: Int) = "$w×$h"

    /** A status-file size ("960x540") as shown: "960×540"; [heightOnly] gives "540p". */
    fun sizeLabel(value: String, heightOnly: Boolean = false): String {
        val (w, h) = parseSize(value) ?: return value
        return if (heightOnly) "${h}p" else sizeLabel(w, h)
    }

    private fun even(v: Float): Int = (Math.round(v / 2f) * 2).coerceAtLeast(2)

    /**
     * What a settings screen says about sizes: the upscaler's output (the [screen] size) and about the size a game draws at
     * in each DLSS / FSR / XeSS quality mode, which the game picks itself. Empty when [screen] holds no size.
     */
    fun resolutionLines(screen: String?, text: NsText): List<String> {
        val (w, h) = parseSize(screen) ?: return emptyList()
        val modes = MODE_SCALES.map { s -> sizeLabel(even(w / s), even(h / s)) }
        return listOf(
            text(R.string.neuralscale_res_output, sizeLabel(w, h)),
            text(R.string.neuralscale_res_modes, modes[0], modes[1], modes[2], modes[3]),
        )
    }
}

/**
 * The device's NPU as the settings show it, read once off the main thread, and the NPU pack download. Kept for the whole
 * process, so a download keeps its progress when its screen is left and opened again. Changed on the main thread only.
 */
object NeuralScaleNpuState {
    /** Null until the first check has finished. */
    var support by mutableStateOf<NpuSupport?>(null)
        private set
    /** Download size of the NPU pack; null when unknown or not needed. */
    var packSize by mutableStateOf<Long?>(null)
        private set
    /** 0..1 while the pack downloads, else null. */
    var progress by mutableStateOf<Float?>(null)
        private set
    /** The last download's error text, until the next try. */
    var error by mutableStateOf<String?>(null)
        private set

    private val main = Handler(Looper.getMainLooper())
    private val checking = AtomicBoolean(false)

    /** Starts the check unless it ran or runs already. */
    fun ensure(context: Context) {
        if (support != null) return
        recheck(context)
    }

    /** Reads the NPU again (the NPU page, once it sees the NPU switched on or off since the last check). */
    fun recheck(context: Context) {
        if (!checking.compareAndSet(false, true)) return
        val app = context.applicationContext
        Thread({
            val s = runCatching { NeuralScale.npuSupport(app) }.getOrElse { NpuSupport(NpuState.UNSUPPORTED, null, it.message ?: "") }
            val size = if (s.state == NpuState.PACK_NEEDED) runCatching { NeuralScale.npuPackSizeBytes(app) }.getOrNull() else null
            main.post {
                support = s
                packSize = size
                checking.set(false)
            }
        }, "ns-npu-check").start()
    }

    /** Downloads the NPU pack; [onDone] runs on the main thread. */
    fun download(context: Context, onDone: ((Boolean, String?) -> Unit)? = null) {
        if (progress != null) return
        val app = context.applicationContext
        progress = 0f
        error = null
        Thread({
            runCatching {
                NeuralScale.downloadNpuPack(
                    app,
                    { p -> main.post { if (progress != null) progress = p } },
                    { ok, err ->
                        main.post {
                            progress = null
                            error = if (ok) null else (err ?: "?")
                            if (ok) {
                                recheck(app)
                                // Build the NPU graphs now, not in the first game.
                                com.winlator.star.core.neuralscale.NeuralScaleCache.prepare(app)
                            }
                            onDone?.invoke(ok, err)
                        }
                    },
                )
            }.onFailure { t ->
                main.post {
                    progress = null
                    error = t.message ?: "?"
                    onDone?.invoke(false, t.message)
                }
            }
        }, "ns-npu-download").start()
    }
}

/** The running game's container and shortcut (null when it was started without one), read from the game's activity. */
class NeuralScaleTarget(val container: Container, val shortcut: Shortcut?) {
    fun settings(): NeuralScaleSettings = NeuralScale.settingsFor(container, shortcut)

    /** Keeps [s] for the next launches: on the game's shortcut, or on the container when there is none. */
    fun save(s: NeuralScaleSettings) {
        val sc = shortcut
        if (sc != null) NeuralScale.saveToShortcut(sc, s) else NeuralScale.saveToContainer(container, s)
    }

    companion object {
        fun of(context: Context): NeuralScaleTarget? {
            val activity = context.findActivity() as? XServerDisplayActivity ?: return null
            // Method calls, not property syntax: the activity's fields of the same names are not visible here.
            val container = activity.getContainer() ?: return null
            return NeuralScaleTarget(container, activity.getShortcut())
        }
    }
}
