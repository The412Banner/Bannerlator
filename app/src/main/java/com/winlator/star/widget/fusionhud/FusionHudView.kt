package com.winlator.star.widget.fusionhud

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BlurMaskFilter
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Shader
import android.graphics.Typeface
import android.text.format.DateFormat
import android.view.MotionEvent
import android.view.View
import com.winlator.star.container.Container
import com.winlator.star.core.KeyValueSet
import com.winlator.star.core.neuralscale.NeuralScaleLive
import com.winlator.star.core.neuralscale.NeuralScaleStatus
import com.winlator.star.ui.neuralscale.NeuralScaleUi
import com.winlator.star.ui.theme.AppThemeState
import com.winlator.star.widget.FpsCounter
import com.winlator.star.widget.HudLockController
import com.winlator.star.widget.HudMetrics
import java.util.ArrayDeque
import java.util.Date
import java.util.Locale
import java.util.function.BiConsumer
import java.util.function.Consumer
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/** U+26A1 with the text-presentation selector, so the system draws it in the span's colour (not the emoji). */
private const val BOLT = "\u26A1\uFE0E"

/**
 * Fusion HUD — the 4th selectable in-game overlay. One color-coded visual language rendered at four
 * SIZE modes (Full / Tiles / Pill / Minimal), all driven by the shared [FpsCounter] (incl. the new
 * percentile lows) + a single cached [HudMetrics.Snapshot]. Pure Canvas drawing.
 *
 * Threading mirrors the GameNative [com.winlator.star.widget.perfhud.PerformanceHudView]: the view
 * self-refreshes on its OWN ~1 s Main-dispatcher coroutine (never on a present tick), collecting the
 * snapshot on Dispatchers.IO so no sysfs read touches the UI thread and nothing runs on the epoll /
 * render path. Only [FpsCounter.tick] runs on the epoll thread (elsewhere).
 *
 * Gestures go through [HudLockController]: long-press toggles the position lock (with a lock/unlock
 * badge fade), a tap cycles the size (Full→Tiles→Pill→Minimal→Full), and a drag repositions — tap +
 * drag are frozen while locked.
 */
class FusionHudView(
    context: Context,
    private val fpsProvider: () -> Float,
) : View(context) {

    /** Java-friendly entry point, symmetric with the other overlays. */
    constructor(context: Context) : this(context, { 0f })

    private var fpsCounter: FpsCounter? = null
    fun setFpsCounter(counter: FpsCounter?) { fpsCounter = counter }

    // Frames per second actually reaching the panel. FpsCounter is ticked once
    // per GUEST frame, so it counts what the game draws and cannot see frames
    // added after it: with native LSFG generating three for every one, this HUD
    // showed 30 while the display was showing 118. 0 = nothing is adding
    // frames, and the readout is exactly what it always was.
    private var presentedFps = 0f
    fun setPresentedFps(fps: Float) { presentedFps = fps }

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private var updateJob: Job? = null
    private val metrics = HudMetrics(context)

    private val density = resources.displayMetrics.density

    // ---- Config -----------------------------------------------------------
    private var size = FusionSize.FULL
    private var scale = Container.DEFAULT_HUD_SCALE / 100f
    private var bgOpacity = 0.8f
    private var outlineIntensity = 0.4f
    private var outlineFollowAccent = true
    private var colorIntensity = 1f
    private var tempDisplay = HudMetrics.TempDisplay.from(null)

    private var showFPS = true
    private var showEngine = true
    private var showGpuModel = true
    private var showCPU = true
    private var showGPU = true
    private var showCpuTemp = true
    private var showGpuTemp = false
    private var showVram = true
    private var showRAM = true
    private var showBattery = true
    private var showPower = true
    private var showBatteryTemp = false
    // The pill shows GPU and battery temperature unless their setting was switched off (default on there only).
    private var showGpuTempPill = true
    private var showBatteryTempPill = true
    private var showGraph = false
    private var showLow001 = true
    private var fpsDecimal = true
    private var showClockTime = true   // subtle corner/footer clock, available in EVERY size
    // Mega-only rows
    private var showPerCore = true
    private var gameCoreMask = 0
    private var showSwap = true
    private var showNet = true
    private var showResolution = true
    private var showProton = true
    private var showWrapper = true
    private var showDxVer = true
    private var showSession = true

    private var engineLabel = ""
    private var displayServer = ""     // "X11" / "Wayland": which display server the game runs on
    private var hdrState = FusionHdr.NONE  // Wayland HDR, on its own line under latency · display server
    private var gpuModel = ""
    // The GPU name a Wayland session reports to games instead of the real adapter ("" = none). It has
    // to travel separately from gpuModel: Wayland hands the spoof to DXVK and leaves the Vulkan device
    // alone, so everything the host reads back is still the real chip. On X11 the driver wrapper renames
    // the device itself, so there gpuModel already IS the spoofed name and this stays empty.
    private var gpuSpoofName = ""
    // The NeuralScale upscaler of this session (null = the session runs without it): one line of its own.
    private var upscaler: NeuralScaleStatus? = null
    // Stack-layer version strings (Mega bottom band + DX version on the engine row); fed by the host.
    private var wineVersion = ""       // "Proton 10.0-4"
    private var graphicsWrapper = ""   // graphics-driver wrapper package, e.g. "GameNative", "bcn_layer 20260719"
    private var dxvkVersion = ""       // DXVK version, appended to a DXVK engine row
    private var vkd3dVersion = ""      // VKD3D version, appended to a VKD3D engine row

    // ---- Live data (updated on the refresh coroutine, read on draw) --------
    private var snap: HudMetrics.Snapshot? = null
    private var fpsNow = 0f
    private var fpsAvg = 0f
    private var lows: FpsCounter.FrametimeLows = FpsCounter.FrametimeLows.EMPTY
    private val graphSamples = ArrayDeque<Float>()

    // ---- Colors (mockup) --------------------------------------------------
    private val colGpu = 0xFF5EE08A.toInt()
    private val colCpu = 0xFF58A6FF.toInt()
    private val colVram = 0xFFC98BFF.toInt()
    private val colRam = 0xFFFF7BC0.toInt()
    private val colBat = 0xFFFFAB5E.toInt()
    private val colFps = 0xFFFF6B6B.toInt()
    private val colGraph = 0xFF5EE08A.toInt()
    private val colValue = 0xFFF2F5F9.toInt()
    private val colDim = 0xFF9AA4B2.toInt()
    private val colOff = 0xFF5C6370.toInt()   // a core the game is not using
    private val colDisp = 0xFF4DD0E1.toInt()   // display server (X11 / Wayland)
    private val colHdr = 0xFFFFD54F.toInt()    // HDR on screen
    private val colUps = 0xFF64FFDA.toInt()    // NeuralScale upscaler
    private val colCharge = 0xFF5CE07A.toInt() // on a charger (shown instead of the watts)

    // ---- Paints -----------------------------------------------------------
    // Bold sans for every size (the neon look, user mockups 2026-12-15).
    private val hudFace: Typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
    private val measurePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { typeface = hudFace }
    private val drawPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { typeface = hudFace }
    private val iconPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE; strokeCap = Paint.Cap.ROUND
    }
    private val graphPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE; strokeCap = Paint.Cap.ROUND; strokeJoin = Paint.Join.ROUND
        color = colGraph
    }

    // ---- Built geometry ---------------------------------------------------
    private class Glyph(val x: Float, val baseline: Float, val text: String, val color: Int, val sizePx: Float)
    private class Span(val text: String, val color: Int, val sizePx: Float)
    /**
     * A "label + value-run" row for the aligned grid sizes (Full / Mega). When [inline] is true the row
     * opts OUT of the shared label column — its value run is placed directly after the label — so a long
     * label (the graphics-wrapper on the FPS row) can't widen the column and shove every value right.
     */
    private class HudRow(val label: Span, val vals: List<Span>, val inline: Boolean = false)
    private val glyphs = ArrayList<Glyph>()
    private var graphRect: RectF? = null
    private var contentW = 0f
    private var contentH = 0f

    // ---- Listeners --------------------------------------------------------
    private var onMovedListener: BiConsumer<Float, Float>? = null
    private var onSizeCycledListener: Consumer<String>? = null
    private var onLockChangedListener: Consumer<Boolean>? = null
    fun setOnMovedListener(l: BiConsumer<Float, Float>?) { onMovedListener = l }
    fun setOnSizeCycledListener(l: Consumer<String>?) { onSizeCycledListener = l }
    fun setOnLockChangedListener(l: Consumer<Boolean>?) { onLockChangedListener = l }

    private val lockController = HudLockController(context, this, object : HudLockController.Callbacks {
        override fun onTap() { cycleSize() }
        override fun onMoved(x: Float, y: Float) { onMovedListener?.accept(x, y) }
        override fun onLockChanged(locked: Boolean) { onLockChangedListener?.accept(locked) }
    })

    // ---- Public surface (symmetric with the other overlays) ---------------
    fun setEngineLabel(s: String?) { engineLabel = s ?: ""; post { rebuildAndInvalidate() } }
    fun setGpuModel(s: String?) { gpuModel = s ?: ""; post { rebuildAndInvalidate() } }
    /** This session's Wayland GPU-name spoof (null / empty = none, the default): the GPU row names it
     *  in place of the real model, marked so it can't be read as the chip that is really rendering. */
    fun setGpuSpoofName(s: String?) { gpuSpoofName = s ?: ""; post { rebuildAndInvalidate() } }
    fun setDisplayServer(s: String?) { displayServer = s ?: ""; post { rebuildAndInvalidate() } }
    /** The cores the game may use (bit n = core n); 0 = all. Per-core rows of other cores are drawn greyed out. */
    fun setGameCores(mask: Int) { gameCoreMask = mask; post { rebuildAndInvalidate() } }
    /** [FusionHdr] code; [FusionHdr.NONE] (the default) draws no HDR line anywhere. Any thread. */
    fun setHdrState(state: Int) {
        val v = if (state in FusionHdr.ON..FusionHdr.NOT_ON_THIS_SCREEN) state else FusionHdr.NONE
        post { if (v != hdrState) { hdrState = v; rebuildAndInvalidate() } }
    }
    fun setWineVersion(s: String?) { wineVersion = s ?: ""; post { rebuildAndInvalidate() } }
    fun setGraphicsWrapper(s: String?) { graphicsWrapper = s ?: ""; post { rebuildAndInvalidate() } }
    fun setDxWrapper(dxvk: String?, vkd3d: String?) {
        dxvkVersion = dxvk ?: ""; vkd3dVersion = vkd3d ?: ""; post { rebuildAndInvalidate() }
    }

    /** Fusion has no orientation (tap cycles size instead); kept for a symmetric host surface. */
    fun setVertical(vertical: Boolean) { /* no-op */ }
    fun isVertical(): Boolean = false

    private fun cycleSize() {
        size = size.next()
        onSizeCycledListener?.accept(size.token)
        rebuildAndInvalidate()
    }

    fun applyConfig(configString: String?) {
        if (configString.isNullOrEmpty()) return
        val cfg = KeyValueSet(configString)

        size = FusionSize.from(cfg.get("hudSize", "pill"))
        showFPS = cfg.get("showFPS", "1") == "1"
        showEngine = cfg.get("showEngine", "1") == "1"
        showGpuModel = cfg.get("showGpuModel", "1") == "1"
        showCPU = cfg.get("showCPUUsage", cfg.get("showCPULoad", "1")) == "1"
        showGPU = cfg.get("showGPULoad", "1") == "1"
        showCpuTemp = cfg.get("showTemp", "1") == "1"
        showGpuTemp = cfg.get("showGpuTemp", "0") == "1"
        showVram = cfg.get("showVram", "1") == "1"
        showRAM = cfg.get("showRAM", "1") == "1"
        showBattery = cfg.get("showBattery", "1") == "1"
        showPower = cfg.get("showPower", "1") == "1"
        showBatteryTemp = cfg.get("showBatteryTemp", "0") == "1"
        showGpuTempPill = cfg.get("showGpuTemp", "1") == "1"
        showBatteryTempPill = cfg.get("showBatteryTemp", "1") == "1"
        showGraph = cfg.get("showFPSGraph", "0") == "1"
        showLow001 = cfg.get("showLow001", "1") == "1"
        fpsDecimal = cfg.get("fpsDecimal", "1") == "1"
        showClockTime = cfg.get("showClock", "1") == "1"   // Fusion clock defaults ON
        showPerCore = cfg.get("showPerCore", "1") == "1"
        showSwap = cfg.get("showSwap", "1") == "1"
        showNet = cfg.get("showNet", "1") == "1"
        showResolution = cfg.get("showResolution", "1") == "1"
        showProton = cfg.get("showProton", "1") == "1"
        showWrapper = cfg.get("showWrapper", "1") == "1"
        showDxVer = cfg.get("showDxVer", "1") == "1"
        showSession = cfg.get("showSession", "1") == "1"
        tempDisplay = HudMetrics.TempDisplay.from(cfg)
        lockController.setLocked(cfg.get("hudLocked", "0") == "1")

        colorIntensity = when (cfg.get("hudColor", "vivid")) {
            "soft" -> 0.72f; "mid" -> 0.88f; else -> 1.0f
        }
        outlineIntensity = (parseOutline(cfg.get("hudOutline", "40")) / 100f).coerceIn(0f, 1f)
        outlineFollowAccent = cfg.get("hudOutlineAccent", "1") == "1"
        scale = (parseIntOr(cfg.get("hudScale", "100"), 100).coerceIn(50, 200)) / 100f
        bgOpacity = (parseIntOr(cfg.get("hudOpacity", "80"), 80).coerceIn(0, 100)) / 100f

        rebuildAndInvalidate()
    }

    // ---- Lifecycle: self-refresh ------------------------------------------
    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        startUpdates()
    }

    override fun onDetachedFromWindow() {
        updateJob?.cancel(); updateJob = null
        neonFrame = null; neonFrameKey = null
        super.onDetachedFromWindow()
    }

    private fun startUpdates() {
        if (updateJob?.isActive == true) return
        updateJob = scope.launch {
            while (isActive) {
                val rawFps = fpsCounter?.currentFPS ?: fpsProvider()
                val fps = if (rawFps.isFinite()) rawFps.coerceAtLeast(0f) else 0f
                val counter = fpsCounter
                var upscalerNow: NeuralScaleStatus? = null
                val collected = withContext(Dispatchers.IO) {
                    upscalerNow = runCatching {
                        if (NeuralScaleLive.isSessionActive(context)) NeuralScaleLive.status(context) else null
                    }.getOrNull()
                    Triple(
                        metrics.snapshot(),
                        counter?.frametimeLows ?: FpsCounter.FrametimeLows.EMPTY,
                        counter?.avgFPS ?: 0f,
                    )
                }
                snap = collected.first
                upscaler = upscalerNow
                lows = collected.second
                fpsAvg = collected.third
                fpsNow = fps
                appendGraphSample(1000f / max(fps, 1f))
                rebuildAndInvalidate()
                delay(1000)
            }
        }
    }

    private fun appendGraphSample(ms: Float) {
        if (graphSamples.size >= GRAPH_CAP) graphSamples.removeFirst()
        graphSamples.addLast(if (ms.isFinite() && ms > 0f) ms else Float.NaN)
    }

    private fun rebuildAndInvalidate() {
        rebuild()
        requestLayout()
        invalidate()
    }

    // ---- Text helpers -----------------------------------------------------
    private fun blend(color: Int): Int {
        val i = colorIntensity.coerceIn(0f, 1f)
        if (i >= 0.999f) return color
        val hsv = FloatArray(3)
        Color.colorToHSV(color, hsv)
        hsv[1] *= i
        return Color.HSVToColor(Color.alpha(color), hsv)
    }

    private fun sp(v: Float) = v * density * scale
    private fun measure(text: String, sizePx: Float): Float { measurePaint.textSize = sizePx; return measurePaint.measureText(text) }
    private fun lineH(sizePx: Float): Float { measurePaint.textSize = sizePx; val fm = measurePaint.fontMetrics; return fm.descent - fm.ascent }
    private fun ascent(sizePx: Float): Float { measurePaint.textSize = sizePx; return measurePaint.fontMetrics.ascent }

    private fun runWidth(spans: List<Span>): Float {
        var w = 0f
        for (s in spans) w += measure(s.text, s.sizePx)
        return w
    }

    private fun placeRun(startX: Float, baseline: Float, spans: List<Span>): Float {
        var x = startX
        for (s in spans) {
            glyphs.add(Glyph(x, baseline, s.text, blend(s.color), s.sizePx))
            x += measure(s.text, s.sizePx)
        }
        return x
    }

    private fun one(v: Float): String =
        if (fpsDecimal) String.format(Locale.US, "%.1f", v) else v.roundToInt().toString()

    // Shows "30->118" while something downstream of the game is adding frames.
    // The game's own rate stays visible next to the panel rate, because the gap
    // between the two is precisely what frame generation is doing.
    private fun fpsText(v: Float): String =
        if (differs(v)) "${one(v)}\u2192${one(presentedFps)}" else one(v)

    // Either direction: up = frames added (LSFG Native), down = frames lost
    // between the guest and the panel, which is the failure win-fg can hit
    // and which a single number hides completely.
    private fun differs(v: Float): Boolean =
        presentedFps > 0f && kotlin.math.abs(presentedFps - v) > maxOf(1f, v * 0.10f)

    private fun fmt1(v: Float): String = String.format(Locale.US, "%.1f", v)

    /** The power figure: "4.8W", or "⚡ Charging" on a charger, where the battery's watts are the charge rate
     *  and not what the game draws. null when power is hidden or unknown. */
    private fun powerSpans(s: HudMetrics.Snapshot, px: Float, col: Int, word: String = " Charging"): List<Span>? = when {
        !showPower -> null
        s.battery.charging -> listOf(Span(BOLT, colCharge, px), Span(word, colCharge, px))
        s.battery.watts > 0f -> listOf(Span("${fmt1(s.battery.watts)}W", col, px))
        else -> null
    }
    private fun lowText(v: Float): String? = if (v <= 0f) null else fmt1(v)

    // number (white, or "—" muted when null) + unit (muted, smaller)
    private fun numUnit(num: String?, unit: String, numPx: Float, unitPx: Float): List<Span> =
        if (num == null) listOf(Span("—", colDim, numPx), Span(unit, colDim, unitPx))
        else listOf(Span(num, colValue, numPx), Span(unit, colDim, unitPx))

    // "0.2GiB"/"75%"/"1938MHz" → white number + muted suffix
    private fun valueUnit(text: String, numPx: Float, unitPx: Float): List<Span> {
        val i = text.indexOfFirst { !(it.isDigit() || it == '.' || it == '-') }
        return if (i <= 0) listOf(Span(text, colValue, numPx))
        else listOf(Span(text.substring(0, i), colValue, numPx), Span(text.substring(i), colDim, unitPx))
    }

    private fun tempSpans(c: Int?, sensor: HudMetrics.TempSensor, numPx: Float, unitPx: Float): List<Span> {
        if (c == null) return emptyList()
        val txt = HudMetrics.formatTemp(c.toFloat(), tempDisplay, false) // "81°C"
        val col = HudMetrics.tempColor(
            c.toFloat(), metrics.resolveThresholds(sensor, tempDisplay), tempDisplay, colValue)
        val i = txt.indexOf('°')
        return if (i <= 0) listOf(Span(txt, col, numPx))
        else listOf(Span(txt.substring(0, i), col, numPx), Span(txt.substring(i), colDim, unitPx))
    }


    // ---- Wayland HDR state (one line of its own; nothing at all for FusionHdr.NONE) ----
    /** The state as a full line: "HDR", "HDR (no headroom)", "HDR off", "HDR ready", "HDR tone-mapped",
     *  "HDR not on this screen". */
    private fun hdrLine(px: Float): List<Span> = when (hdrState) {
        FusionHdr.ON -> listOf(Span("HDR", colHdr, px))
        FusionHdr.NO_HEADROOM -> listOf(Span("HDR", colHdr, px), Span(" (no headroom)", colBat, px))
        FusionHdr.OFF -> listOf(Span("HDR off", colDim, px))
        FusionHdr.READY -> listOf(Span("HDR ready", colDim, px))
        FusionHdr.TONEMAPPED -> listOf(Span("HDR", colDim, px), Span(" tone-mapped", colBat, px))
        FusionHdr.NOT_ON_THIS_SCREEN -> listOf(Span("HDR", colDim, px), Span(" not on this screen", colBat, px))
        else -> emptyList()
    }
    /** The value after an "HDR" label (Full / Mega): "on", "no headroom", "off", "ready", "tone-mapped",
     *  "not on this screen". */
    private fun hdrValue(px: Float): List<Span> = when (hdrState) {
        FusionHdr.ON -> listOf(Span("on", colHdr, px))
        FusionHdr.NO_HEADROOM -> listOf(Span("no headroom", colBat, px))
        FusionHdr.OFF -> listOf(Span("off", colDim, px))
        FusionHdr.READY -> listOf(Span("ready", colDim, px))
        FusionHdr.TONEMAPPED -> listOf(Span("tone-mapped", colBat, px))
        FusionHdr.NOT_ON_THIS_SCREEN -> listOf(Span("not on this screen", colBat, px))
        else -> emptyList()
    }

    // ---- NeuralScale upscaler (one line of its own; nothing when the session runs without it) ----
    /** "FSR 4.1 Lite (NPU)  960×540→1920×1080  1.2ms GPU  0.8ms NPU" (compact: "540p→1080p"), "… GPU fallback", "… idle". */
    private fun upscalerValue(px: Float, compact: Boolean = false): List<Span> {
        val st = upscaler ?: return emptyList()
        val out = ArrayList<Span>()
        val sep = if (compact) " " else "  "
        out += Span(st.engineLabel, colUps, px)
        if (!st.active) {
            out += Span(sep + "idle", colDim, px)
            return out
        }
        upscalerSizes(st, compact)?.let { out += Span(sep + it, colValue, px) }
        st.gpuMs?.let { out += Span(sep + fmt1(it), colValue, px); out += Span("ms GPU", colDim, px) }
        st.npuMs?.let { out += Span(sep + fmt1(it), colValue, px); out += Span("ms NPU", colDim, px) }
        if (st.gpuFallback) out += Span(sep + (if (compact) "fallback" else "GPU fallback"), colBat, px)
        return out
    }
    /** The pill's two upscaler lines: "FSR 4.1 Lite · NPU" (the engine label's mark after a dot) and
     *  "479→720p · GPU 3.6 · NPU 5.3 ms" ("idle" / "GPU fallback" in place of the timings). */
    private fun upscalerPillLines(px: Float): List<List<Span>> {
        val st = upscaler ?: return emptyList()
        val label = st.engineLabel
        val m = Regex("^(.*?)\\s*\\(([^)]*)\\)\\s*$").find(label)
        val first = if (m != null) listOf(Span(m.groupValues[1], colUps, px), Span(" · ", colDim, px), Span(m.groupValues[2], colUps, px))
                    else listOf(Span(label, colUps, px))
        if (!st.active) return listOf(first, listOf(Span("idle", colDim, px)))
        val second = ArrayList<Span>()
        val r = st.renderSize?.takeIf { it.isNotEmpty() }
        val o = st.outputSize?.takeIf { it.isNotEmpty() }
        if (r != null && o != null) {
            second += Span(NeuralScaleUi.sizeLabel(r, heightOnly = true).removeSuffix("p") + "→" + NeuralScaleUi.sizeLabel(o, heightOnly = true), colValue, px)
        }
        var ms = false
        st.gpuMs?.let { if (second.isNotEmpty()) second += Span(" · ", colDim, px); second += Span("GPU ", colDim, px); second += Span(fmt1(it), colValue, px); ms = true }
        st.npuMs?.let { if (second.isNotEmpty()) second += Span(" · ", colDim, px); second += Span("NPU ", colDim, px); second += Span(fmt1(it), colValue, px); ms = true }
        if (ms) second += Span(" ms", colDim, px)
        if (st.gpuFallback) { if (second.isNotEmpty()) second += Span(" · ", colDim, px); second += Span("GPU fallback", colBat, px) }
        return if (second.isEmpty()) listOf(first) else listOf(first, second)
    }
    private fun upscalerSub(): String? {
        val st = upscaler ?: return null
        if (!st.active) return "idle"
        val parts = listOfNotNull(upscalerSizes(st, compact = false), st.gpuMs?.let { "${fmt1(it)}ms GPU" },
            st.npuMs?.let { "${fmt1(it)}ms NPU" }, if (st.gpuFallback) "GPU fallback" else null)
        return parts.joinToString(" · ").ifEmpty { null }
    }
    /** The size the game renders at and the size it is upscaled to: "960×540→1920×1080", compact "540p→1080p"; null when unknown. */
    private fun upscalerSizes(st: NeuralScaleStatus, compact: Boolean): String? {
        val r = st.renderSize?.takeIf { it.isNotEmpty() } ?: return null
        val o = st.outputSize?.takeIf { it.isNotEmpty() } ?: return null
        return NeuralScaleUi.sizeLabel(r, heightOnly = compact) + "→" + NeuralScaleUi.sizeLabel(o, heightOnly = compact)
    }

    // ---- GPU model (with the Wayland GPU-name spoof) ----
    /** What the GPU row names: the spoofed GPU when this session reports one, else the real model. */
    private fun gpuNameText(): String = gpuSpoofName.ifBlank { gpuModel }
    /** The GPU row's value run. A spoofed name carries a marker in the same warning colour the HDR line
     *  qualifies its state with, so the row can't be read as the chip that is really rendering:
     *  "GeForce GTX 1080 (spoof)", and where the line is tightest (the pill) "GeForce GTX 1080 spoof". */
    private fun gpuModelSpans(px: Float, color: Int, compact: Boolean = false): List<Span> {
        val name = Span(gpuNameText(), color, px)
        if (gpuSpoofName.isBlank()) return listOf(name)
        return listOf(name, Span(if (compact) " spoof" else " (spoof)", colBat, px))
    }

    private val inkRect = android.graphics.Rect()
    /** Height of a digit at [px] (cap-height based spacing keeps the Pill's left column tight). */
    private fun capH(px: Float): Float {
        measurePaint.textSize = px
        measurePaint.getTextBounds("8", 0, 1, inkRect)
        return -inkRect.top.toFloat()
    }

    // ---- Layout builders --------------------------------------------------
    private fun rebuild() {
        glyphs.clear(); graphRect = null; neonPanel = null; neonClocks = emptyList(); neonBars = emptyList()
        neonStyleNow = neonStyle()
        val s = snap
        if (s == null) { contentW = 0f; contentH = 0f; return }
        when (size) {
            FusionSize.FULL -> buildFull(s)
            FusionSize.TILES -> buildTiles(s)
            FusionSize.PILL -> buildPill(s)
            FusionSize.MINIMAL -> buildMinimal(s)
            FusionSize.MEGA -> buildMega(s)
            FusionSize.BAR -> buildBar(s)
        }
    }

    // ---- Shared small-info helpers ----------------------------------------
    private fun clockTimeString(): String = DateFormat.getTimeFormat(context).format(Date())

    private fun elapsedString(): String {
        val sec = (fpsCounter?.sessionLengthSec ?: 0f).toInt().coerceAtLeast(0)
        val h = sec / 3600; val m = (sec % 3600) / 60; val s = sec % 60
        return if (h > 0) String.format(Locale.US, "%d:%02d:%02d", h, m, s)
        else String.format(Locale.US, "%02d:%02d", m, s)
    }

    /**
     * The FPS row's API/engine label — the DX→Vulkan translator ([engineLabel]: "DXVK"/"VKD3D"/"Zink"),
     * gated by the "Engine" chip. This is short and shows in EVERY size. Falls back to a bare "FPS" when
     * the toggle is off or no engine label is set. (The graphics WRAPPER is separate — Mega-only, drawn
     * below the frametime graph — not on the FPS row.)
     */
    private fun apiLabel(): String =
        if (showEngine && engineLabel.isNotBlank()) engineLabel else "FPS"

    /** The DX-wrapper version WITH its engine name (e.g. "DXVK 2.4.1", "VKD3D 2.14"), or "" if none.
     *  Used for the Mega stack line below the graph. */
    private fun dxVersionLabeled(): String = when {
        engineLabel.contains("VKD3D", true) && vkd3dVersion.isNotBlank() -> "VKD3D $vkd3dVersion"
        engineLabel.contains("DXVK", true) && dxvkVersion.isNotBlank() -> "DXVK $dxvkVersion"
        else -> ""
    }

    /** The DX-wrapper version for the current engine, or "" (used for the Tiles "API" tile sub-line). */
    private fun dxVersion(): String = when {
        engineLabel.contains("VKD3D", true) -> vkd3dVersion
        engineLabel.contains("DXVK", true) -> dxvkVersion
        else -> ""
    }

    /** Resolution + refresh, e.g. "1280x720 @ 120Hz". Read from the current display (Main thread). */
    private fun resolutionString(): String {
        val dm = resources.displayMetrics
        val hz = (display?.refreshRate ?: 0f)
        val base = "${dm.widthPixels}x${dm.heightPixels}"
        return if (hz >= 1f) "$base @ ${hz.roundToInt()}Hz" else base
    }

    // ==== Neon look (user mockups 2026-12-15): every size is a cut-corner neon panel ==============
    // The frame (background, glow, stripes, dividers, lines under headers, tile boxes) is drawn once
    // into [neonFrame] on a software canvas, so the blur also works on Android 8/9, and is redrawn only
    // when its geometry or the look settings change. Text, clock icons, core bars and the graph are
    // drawn live on top. Everything is in PANEL coordinates; the panel sits [NeonPanel.inset] in from the
    // view's edges so the glow has room.
    private data class NSeg(val x0: Float, val y0: Float, val x1: Float, val y1: Float)
    private data class NTile(val l: Float, val t: Float, val r: Float, val b: Float, val color: Int)
    private data class NStripe(val x: Float, val top: Boolean)
    private data class NBar(val l: Float, val t: Float, val r: Float, val b: Float, val frac: Float, val color: Int)
    private data class NeonPanel(
        val inset: Float, val w: Float, val h: Float, val chamfer: Float,
        val dividers: List<NSeg>, val underlines: List<NSeg>, val stripes: List<NStripe>,
        val accents: List<NSeg>, val tiles: List<NTile>,
    )
    private data class NeonStyle(val bgAlpha: Int, val strokeW: Float, val colA: Int, val colB: Int)
    /** A stripe set to place: [anchor] = STRIPE_AT (v = content x, moves with the content),
     *  STRIPE_LEFT / STRIPE_RIGHT (next to a cut corner), STRIPE_MID (v = fraction of the width),
     *  STRIPE_BEFORE_ACCENT (bottom edge, left of the thick bottom-right accent). */
    private data class StripeAt(val top: Boolean, val anchor: Int, val v: Float = 0f)

    /** What a size's builder collects while it lays out; [publishNeon] turns it into the panel. */
    private class NeonDraft {
        val dividers = ArrayList<NSeg>(); val underlines = ArrayList<NSeg>(); val accents = ArrayList<NSeg>()
        val tiles = ArrayList<NTile>(); val bars = ArrayList<NBar>(); val clocks = ArrayList<FloatArray>()
        val stripes = ArrayList<StripeAt>()
        var graph: RectF? = null
    }

    private var neonPanel: NeonPanel? = null
    private var neonClocks: List<FloatArray> = emptyList()   // cx, cy, r
    private var neonBars: List<NBar> = emptyList()
    private var neonStyleNow: NeonStyle? = null
    private var neonFrame: Bitmap? = null
    private var neonFrameKey: Pair<NeonPanel, NeonStyle>? = null
    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }

    private fun neonStyle(): NeonStyle {
        val strokeW = if (outlineIntensity > 0f) sp(1.1f) + outlineIntensity * sp(1.6f) else 0f
        // "Outline color: accent" = the app theme accent, fading into a second shade of it along the
        // bottom (user 2026-12-15: "follow the app theme accent, 2 toned"); "grey" = a grey frame.
        val a: Int; val b: Int
        if (outlineFollowAccent) {
            a = AppThemeState.getCurrentAccentArgb() or 0xFF000000.toInt()
            b = secondTone(a)
        } else {
            a = Color.rgb(200, 200, 200); b = Color.rgb(165, 165, 165)
        }
        return NeonStyle((bgOpacity.coerceIn(0f, 1f) * 255f).roundToInt(), strokeW, blend(a), blend(b))
    }

    /** The accent's second shade: hue turned 35° (cyan -> green, blue -> cyan, purple -> blue), kept
     *  saturated and bright enough for the fade to show. A grey accent stays grey. */
    private fun secondTone(c: Int): Int {
        val hsv = FloatArray(3)
        Color.colorToHSV(c, hsv)
        hsv[0] = (hsv[0] - 35f + 360f) % 360f
        if (hsv[1] > 0.08f) hsv[1] = max(hsv[1], 0.55f)
        hsv[2] = max(hsv[2], 0.85f)
        return Color.HSVToColor(hsv)
    }

    private fun neonChamfer(h: Float): Float = min(h * 0.2f, sp(24f))

    /** How far in from the left/right edge anything in the band [top, bottom] must start so it clears
     *  the cut corners, the inner line and a small margin (panel height [h]). */
    private fun neonNeed(top: Float, bottom: Float, h: Float, chamfer: Float): Float {
        val clear = (neonStyleNow?.strokeW ?: 0f) + sp(3f) + sp(2.5f)
        val d = min(top, h - bottom)
        return max(clear, chamfer + clear * 1.4142f - d)
    }

    /** Shifts everything placed so far right until it clears the corners, and widens to match.
     *  Returns (shift, final panel width). Things placed after this are not moved. */
    private fun fitNeon(d: NeonDraft, w0: Float, h: Float, chamfer: Float): Pair<Float, Float> {
        val boxes = ArrayList<RectF>()
        for (g in glyphs) {
            measurePaint.textSize = g.sizePx
            measurePaint.getTextBounds(g.text, 0, g.text.length, inkRect)
            if (inkRect.isEmpty) continue
            boxes += RectF(g.x + inkRect.left, g.baseline + inkRect.top, g.x + inkRect.right, g.baseline + inkRect.bottom)
        }
        for (c in d.clocks) boxes += RectF(c[0] - c[2], c[1] - c[2], c[0] + c[2], c[1] + c[2])
        for (t in d.tiles) boxes += RectF(t.l, t.t, t.r, t.b)
        for (b in d.bars) boxes += RectF(b.l, b.t, b.r, b.b)
        d.graph?.let { boxes += RectF(it) }
        var shift = 0f
        for (b in boxes) shift = max(shift, neonNeed(b.top, b.bottom, h, chamfer) - b.left)
        var w = w0 + shift
        for (b in boxes) w = max(w, b.right + shift + neonNeed(b.top, b.bottom, h, chamfer))
        if (shift > 0f) {
            val moved = glyphs.map { Glyph(it.x + shift, it.baseline, it.text, it.color, it.sizePx) }
            glyphs.clear(); glyphs.addAll(moved)
            for (c in d.clocks) c[0] += shift
            d.tiles.replaceAll { it.copy(l = it.l + shift, r = it.r + shift) }
            d.bars.replaceAll { it.copy(l = it.l + shift, r = it.r + shift) }
            d.dividers.replaceAll { it.copy(x0 = it.x0 + shift, x1 = it.x1 + shift) }
            d.underlines.replaceAll { it.copy(x0 = it.x0 + shift, x1 = it.x1 + shift) }
            d.graph?.offset(shift, 0f)
            d.stripes.replaceAll { if (it.anchor == STRIPE_AT) it.copy(v = it.v + shift) else it }
        }
        return Pair(shift, w)
    }

    private fun publishNeon(d: NeonDraft, w: Float, h: Float, chamfer: Float) {
        val sw = stripesWidth()
        val stripes = d.stripes.map { s ->
            val x = when (s.anchor) {
                STRIPE_AT -> s.v
                STRIPE_LEFT -> chamfer + sp(10f)
                STRIPE_RIGHT -> w - chamfer - sp(10f) - sw
                STRIPE_MID -> w * s.v
                else -> w - chamfer - w * 0.2f - sp(12f) - sw
            }
            NStripe(x, s.top)
        }.filter { it.x >= chamfer + sp(4f) && it.x + sw <= w - chamfer - sp(4f) }
        val inset = sp(7f)
        neonPanel = NeonPanel(inset, w, h, chamfer, d.dividers.toList(), d.underlines.toList(), stripes,
            d.accents.toList(), d.tiles.toList())
        neonClocks = d.clocks.toList()
        neonBars = d.bars.toList()
        graphRect = d.graph
        contentW = w + 2f * inset
        contentH = h + 2f * inset
    }

    // ---- shared pieces ----
    private fun clockW(px: Float): Float = 2f * px * 0.4f + sp(5f) + measure(clockTimeString(), px)
    /** Clock icon + time, left edge at [x], on [baseline]. */
    private fun placeClock(d: NeonDraft, x: Float, baseline: Float, px: Float) {
        val r = px * 0.4f
        d.clocks += floatArrayOf(x + r, baseline - capH(px) / 2f, r)
        placeRun(x + 2f * r + sp(5f), baseline, listOf(Span(clockTimeString(), colValue, px)))
    }
    /** Right edge for something in the band [top, bottom] of a panel w x h (keeps [minPad] at least). */
    private fun rightEdge(w: Float, h: Float, chamfer: Float, top: Float, bottom: Float, minPad: Float): Float =
        w - max(minPad, neonNeed(top, bottom, h, chamfer))

    /** "Adreno 830 · 4.8W": GPU name and watts, the header line of the bigger sizes. */
    private fun headerSpans(s: HudMetrics.Snapshot, px: Float, watts: Boolean = true, compact: Boolean = false): List<Span>? {
        val l = ArrayList<Span>()
        if (showGpuModel && gpuNameText().isNotBlank()) l += gpuModelSpans(px, colValue, compact)
        if (watts) powerSpans(s, px, colValue)?.let {
            if (l.isNotEmpty()) l += Span(" · ", colDim, px)
            l += it
        }
        return l.ifEmpty { null }
    }
    /** "⚡ Charging" for the header line of Full / Pill / Mega, where it sits at the line's right end
     *  (then those pass watts = false to [headerSpans]). null when not on a charger or power is hidden. */
    private fun headerCharge(s: HudMetrics.Snapshot, px: Float): List<Span>? =
        if (s.battery.charging) powerSpans(s, px, colValue) else null
    /** Pushes the run [spans], placed from glyph [first] at draft x [x] before [fitNeon] (which made room
     *  for it there and moved it by [shift]), right so it ends at [edge]. Never moves it left of its draft
     *  place. Returns its final left x. */
    private fun pushRight(first: Int, spans: List<Span>, x: Float, shift: Float, edge: Float): Float {
        val from = x + shift
        val dx = edge - runWidth(spans) - from
        if (dx <= 0f) return from
        for (i in first until first + spans.size) {
            val g = glyphs[i]
            glyphs[i] = Glyph(g.x + dx, g.baseline, g.text, g.color, g.sizePx)
        }
        return from + dx
    }
    private fun pctSpans(v: Int?, col: Int, px: Float): List<Span> = listOf(Span("${v ?: "—"}%", col, px))
    private fun mhzSpans(v: Int?, px: Float): List<Span> =
        if (v == null || v <= 0) listOf(Span("—", colDim, px))
        else listOf(Span(v.toString(), colValue, px), Span("MHz", colDim, px * 0.7f))
    /** Frame time; no frames coming in = a dash, not "1000.0ms". */
    private fun msSpans(px: Float, unitPx: Float = px * 0.8f): List<Span> =
        if (fpsNow > 0f) listOf(Span(fmt1(1000f / fpsNow), colValue, px), Span("ms", colValue, unitPx))
        else listOf(Span("—", colDim, px), Span(" ms", colDim, unitPx))

    /** Temperatures: the unit takes the number's colour, a little smaller. */
    private fun pillTemp(c: Int?, sensor: HudMetrics.TempSensor, px: Float, unitPx: Float): List<Span> {
        val t = tempSpans(c, sensor, px, unitPx)
        return if (t.size == 2) listOf(t[0], Span(t[1].text, t[0].color, t[1].sizePx)) else t
    }

    /**
     * A row of the aligned grid (Full / Mega): a label, then cells. Cell 0 (the %) is right-aligned,
     * the rest left-aligned, with a dim dot before every cell that follows another. A row's last cell
     * may run past its column, so a long one (RAM "6.3/14.8GiB") doesn't push every row's next column
     * right. A [free] row puts its one run straight after the label column.
     */
    private class GridRow(val label: Span, val cells: List<List<Span>?>, val free: Boolean = false)

    private fun layoutGrid(rows: List<GridRow>, x: Float, y0: Float, px: Float, rowGap: Float, cellGap: Float): Pair<Float, Float> {
        if (rows.isEmpty()) return Pair(y0, x)
        val labelW = rows.maxOf { measure(it.label.text, px) }
        val nCols = rows.maxOf { if (it.free) 0 else it.cells.size }
        val colW = FloatArray(nCols)
        val used = BooleanArray(nCols)
        for (r in rows) if (!r.free) {
            val last = r.cells.indexOfLast { it != null }
            for ((i, c) in r.cells.withIndex()) if (c != null) {
                used[i] = true
                if (i == 0 || i < last) colW[i] = max(colW[i], runWidth(c))
            }
        }
        if (nCols > 0 && used[0]) colW[0] = max(colW[0], measure("100%", px))
        val dotW = measure("·", px)
        val colX = FloatArray(nCols)          // column 0: its right edge; the others: their left edge
        var cx = x + labelW + cellGap
        for (i in 0 until nCols) {
            if (!used[i]) { colX[i] = cx; continue }
            if (i == 0) { cx += colW[0]; colX[0] = cx }
            else { cx += cellGap + dotW + cellGap; colX[i] = cx; cx += colW[i] }
        }
        val lh = lineH(px); val asc = ascent(px)
        var y = y0; var right = x
        for (r in rows) {
            val base = y - asc
            placeRun(x, base, listOf(r.label))
            if (r.free) {
                r.cells.firstOrNull { it != null }?.let { right = max(right, placeRun(x + labelW + cellGap, base, it)) }
            } else {
                var any = false
                for ((i, c) in r.cells.withIndex()) {
                    if (c == null) continue
                    if (i == 0) right = max(right, placeRun(colX[0] - runWidth(c), base, c))
                    else {
                        if (any) placeRun(colX[i] - cellGap - dotW, base, listOf(Span("·", colDim, px)))
                        right = max(right, placeRun(colX[i], base, c))
                    }
                    any = true
                }
            }
            y += lh + rowGap
        }
        return Pair(y - rowGap, right)
    }

    /** GPU / CPU grid rows: %, temperature (when on), clock. */
    private fun gpuCpuRows(s: HudMetrics.Snapshot, px: Float, unitPx: Float): List<GridRow> {
        val rows = ArrayList<GridRow>()
        if (showGPU) rows += GridRow(Span("GPU", colGpu, px), listOf(pctSpans(s.gpuPercent, colGpu, px),
            if (showGpuTemp) pillTemp(s.gpuTempC, HudMetrics.TempSensor.GPU, px, unitPx).ifEmpty { null } else null,
            mhzSpans(s.gpuClockMhz, px)))
        if (showCPU) rows += GridRow(Span("CPU", colCpu, px), listOf(pctSpans(s.cpuPercent, colCpu, px),
            if (showCpuTemp) pillTemp(s.cpuTempC, HudMetrics.TempSensor.CPU, px, unitPx).ifEmpty { null } else null,
            mhzSpans(s.cpuClockMhz, px)))
        return rows
    }

    /** "6.3/14.8GiB" */
    private fun usedTotal(used: String, total: String?, px: Float, unitPx: Float): List<Span> {
        val l = ArrayList<Span>()
        val u = valueUnit(used, px, unitPx)
        if (total == null) return u
        // drop the unit after the used figure when both share it ("6.3/14.8GiB")
        val t = valueUnit(total, px, unitPx)
        if (u.size == 2 && t.size == 2 && u[1].text == t[1].text) l += u[0] else l += u
        l += Span("/", colDim, px); l += t
        return l
    }

    /**
     * The big FPS block of Full and Mega: API caption, big FPS, frame time; the AVG / 1% / 0.1% / 0.01%
     * column to its right. Returns (bottom, right, x of the gap between the two) — top-left at [x], [y].
     */
    private fun fpsBlock(x: Float, y: Float, px: Float, bigPx: Float, lowPx: Float): Triple<Float, Float, Float> {
        val apiStr = apiLabel(); val hasApi = apiStr != "FPS"
        val generating = differs(fpsNow)
        val fpx = if (generating) bigPx * 0.55f else bigPx
        var yy = y
        var blockR = x
        if (hasApi) { yy += capH(px); blockR = max(blockR, placeRun(x, yy, listOf(Span(apiStr, colFps, px)))); yy += sp(7f) }
        yy += capH(fpx)
        var e = placeRun(x, yy, listOf(Span(fpsText(fpsNow), colValue, fpx)))
        e = placeRun(e, yy, listOf(Span(" fps", colDim, bigPx * 0.36f * (if (generating) 0.8f else 1f))))
        blockR = max(blockR, e)
        yy += sp(6f) + capH(px)
        blockR = max(blockR, placeRun(x, yy, msSpans(px)))
        val lowRows = ArrayList<Pair<String, String?>>()
        lowRows += "AVG" to fmt1(fpsAvg)
        lowRows += "1%" to lowText(lows.low1Fps)
        lowRows += "0.1%" to lowText(lows.low01Fps)
        if (showLow001) lowRows += "0.01%" to lowText(lows.low001Fps)
        val keyW = lowRows.maxOf { measure(it.first, lowPx) }
        val gapX = blockR + sp(11f)
        val lx = blockR + sp(22f)
        val lh = lineH(lowPx); val lasc = ascent(lowPx)
        var ly = y; var right = lx
        for ((k, v) in lowRows) {
            val base = ly - lasc
            placeRun(lx, base, listOf(Span(k, colDim, lowPx)))
            val vs = if (v == null) listOf(Span("—", colDim, lowPx)) else listOf(Span(v, colValue, lowPx), Span("fps", colDim, lowPx * 0.7f))
            right = max(right, placeRun(lx + keyW + sp(8f), base, vs))
            ly += lh + sp(2.5f)
        }
        return Triple(max(yy + sp(3f), ly - sp(2.5f)), right, gapX)
    }

    // ---- Minimal ----------------------------------------------------------------------------------
    private fun buildMinimal(s: HudMetrics.Snapshot) {
        val bigPx = sp(40f); val bigUnitPx = bigPx * 0.32f; val px = sp(11.5f); val lowPx = sp(10.5f); val hdrPx = sp(10f)
        val pad = sp(14f); val gh = sp(20f)
        val generating = differs(fpsNow)
        val fpsRun = listOf(Span(fpsText(fpsNow), colValue, if (generating) bigPx * 0.55f else bigPx),
            Span(" fps", colDim, if (generating) bigUnitPx * 0.8f else bigUnitPx))
        val apiStr = apiLabel(); val hasApi = apiStr != "FPS"
        val low = ArrayList<Span>()
        fun addLow(k: String, v: Float) {
            if (low.isNotEmpty()) low += Span("  ·  ", colDim, lowPx)
            low += Span("$k ", colDim, lowPx); low += Span(lowText(v) ?: "—", colFps, lowPx)
        }
        addLow("1%", lows.low1Fps); addLow("0.1%", lows.low01Fps); if (showLow001) addLow("0.01%", lows.low001Fps)
        val foot = ArrayList<Span>()
        if (displayServer.isNotBlank()) { foot += Span(displayServer, colDisp, px); foot += Span(" · ", colDim, px) }
        foot += msSpans(px)
        val hdr = if (hdrState != FusionHdr.NONE) hdrLine(hdrPx) else null

        // vertical layout first (the corners depend on the height)
        val capS = capH(px)
        var y = pad + sp(2f)
        var yCap = 0f
        if (hasApi) { y += capS; yCap = y; y += sp(8f) }
        y += capH(fpsRun[0].sizePx); val yFps = y
        y += sp(10f) + capH(lowPx); val yLow = y
        var gTop = -1f
        if (showGraph) { y += sp(8f); gTop = y; y += gh }
        y += sp(8f); val yDiv = y
        y += sp(6f) + capS; val yFoot = y
        var yHdr = -1f
        if (hdr != null) { y += sp(5f) + capH(hdrPx); yHdr = y }
        val h = y + pad
        val chamfer = neonChamfer(h)

        val gx0 = chamfer * 0.6f + sp(8f)
        var fx = max(gx0 + sp(4f), neonNeed(yFoot - capS - sp(2f), yFoot + sp(3f), h, chamfer))
        if (yHdr >= 0f) fx = max(fx, neonNeed(yHdr - capH(hdrPx) - sp(2f), yHdr + sp(3f), h, chamfer))
        val footW = runWidth(foot) + (if (showClockTime) sp(14f) + clockW(px) else 0f)
        val innerW = maxOf(runWidth(fpsRun), runWidth(low), if (showGraph) sp(150f) else 0f,
            if (hasApi) measure(apiStr, px) else 0f, hdr?.let { runWidth(it) } ?: 0f)
        val w = max(innerW + 2f * pad + sp(24f), 2f * fx + max(footW, hdr?.let { runWidth(it) } ?: 0f))

        val d = NeonDraft()
        val cx = w / 2f
        if (hasApi) placeRun(cx - measure(apiStr, px) / 2f, yCap, listOf(Span(apiStr, colFps, px)))
        placeRun(cx - runWidth(fpsRun) / 2f, yFps, fpsRun)
        placeRun(cx - runWidth(low) / 2f, yLow, low)
        if (gTop >= 0f) d.graph = RectF(gx0, gTop, w - gx0, gTop + gh)
        d.dividers += NSeg(gx0, yDiv, w - gx0, yDiv)
        placeRun(fx, yFoot, foot)
        if (showClockTime) placeClock(d, w - fx - clockW(px), yFoot, px)
        if (hdr != null) placeRun(fx, yHdr, hdr)
        d.stripes += StripeAt(true, STRIPE_LEFT); d.stripes += StripeAt(false, STRIPE_RIGHT)
        publishNeon(d, w, h, chamfer)
    }

    // ---- Full -------------------------------------------------------------------------------------
    private fun buildFull(s: HudMetrics.Snapshot) {
        val px = sp(11.5f); val unitPx = px * 0.7f; val lowPx = sp(10.5f); val bigPx = sp(30f); val smallPx = sp(9.5f)
        val padX = sp(21f); val padY = sp(17f); val rowGap = sp(3.5f); val cellGap = sp(7f); val gh = sp(26f)
        val lh = lineH(px); val asc = ascent(px)
        val d = NeonDraft()
        var y = padY
        var right = padX + sp(150f)
        // On a charger "⚡ Charging" goes to the header line's right end: drafted after the GPU name here
        // (so the fit below makes room), pushed to the right edge once the width is known.
        val charge = headerCharge(s, px)
        val header = headerSpans(s, px, watts = charge == null)
        var chargeAt = -1; var chargeX = 0f; var headBase = 0f; var headUnderY = 0f
        if (header != null || charge != null) {
            headBase = y - asc; headUnderY = y + lh + sp(2f)
            var end = header?.let { placeRun(padX, headBase, it) } ?: padX
            if (charge == null) d.underlines += NSeg(padX, headUnderY, end, headUnderY)
            else {
                chargeX = if (header != null) end + sp(12f) else padX
                chargeAt = glyphs.size
                end = placeRun(chargeX, headBase, charge)
            }
            right = max(right, end)
            y += lh + sp(4f) + rowGap
        }
        val rows = ArrayList<GridRow>(gpuCpuRows(s, px, unitPx))
        if (showVram) s.vramText()?.let { rows += GridRow(Span("VRAM", colVram, px), listOf(valueUnit(it, px, unitPx)), free = true) }
        if (showRAM) rows += GridRow(Span("RAM", colRam, px), listOf(
            listOf(Span("${s.ramPercent.roundToInt()}%", colRam, px)), usedTotal(s.ramUsedText(), s.ramTotalText(), px, unitPx)))
        run {
            val bp = if (showBattery) s.battery.percent else null
            val bt = if (showBatteryTemp) pillTemp(s.battery.tempC, HudMetrics.TempSensor.BATTERY, px, unitPx) else emptyList()
            if (bp != null || bt.isNotEmpty())
                rows += GridRow(Span("BAT", colBat, px), listOf(bp?.let { pctSpans(it, colBat, px) }, bt.ifEmpty { null }))
        }
        if (rows.isNotEmpty()) { val (b, r) = layoutGrid(rows, padX, y, px, rowGap, cellGap); y = b + rowGap; right = max(right, r) }
        val info = ArrayList<List<Span>>()
        if (displayServer.isNotBlank() || showResolution) info += ArrayList<Span>().apply {
            if (displayServer.isNotBlank()) add(Span(displayServer, colDisp, px))
            if (showResolution) { if (isNotEmpty()) add(Span(" · ", colDim, px)); add(Span(resolutionString(), colValue, px)) }
        }
        if (hdrState != FusionHdr.NONE) info += hdrLine(px)
        if (upscaler != null) info.addAll(upscalerPillLines(px))
        for (l in info) { right = max(right, placeRun(padX, y - asc, l)); y += lh + rowGap }

        val fullDivs = ArrayList<Float>()
        if (showFPS) {
            val divY = y + sp(2f); fullDivs += divY; y = divY + sp(9f)
            val (bottom, r, gapX) = fpsBlock(padX, y, px, bigPx, lowPx)
            d.dividers += NSeg(gapX, y + sp(1f), gapX, bottom)
            right = max(right, r)
            y = bottom + sp(9f)
        }
        val stat = listOf(Span("min ${fmt1(lows.minMs)} · max ${fmt1(lows.maxMs)} ", colDim, smallPx), Span("ms", colDim, smallPx * 0.8f))
        var gTop = -1f; var ftBase = 0f
        if (showFPS && showGraph) {
            ftBase = y + capH(smallPx)
            placeRun(padX, ftBase, listOf(Span("Frametime", colFps, smallPx)))
            right = max(right, padX + measure("Frametime", smallPx) + sp(16f) + runWidth(stat))
            y = ftBase + sp(5f); gTop = y; y += gh + sp(8f)
        }
        var clockBase = -1f
        if (showClockTime) { clockBase = y + capH(px); y = clockBase; right = max(right, padX + clockW(px)) }
        else y -= sp(6f)
        val h = y + padY
        val chamfer = neonChamfer(h)
        val (shift, w) = fitNeon(d, right + padX, h, chamfer)
        val x0 = padX + shift
        if (chargeAt >= 0 && charge != null) {
            val cx = pushRight(chargeAt, charge, chargeX, shift,
                rightEdge(w, h, chamfer, headBase - capH(px) - sp(2f), headBase + sp(3f), padX))
            d.underlines += NSeg(x0, headUnderY, cx + runWidth(charge), headUnderY)
        }
        for (dy in fullDivs) d.dividers += NSeg(x0, dy, w - padX, dy)
        if (gTop >= 0f) {
            d.graph = RectF(x0, gTop, w - padX, gTop + gh)
            placeRun(w - padX - runWidth(stat), ftBase, stat)
        }
        if (clockBase >= 0f) {
            val re = rightEdge(w, h, chamfer, clockBase - capH(px) - sp(2f), clockBase + sp(3f), padX)
            placeClock(d, re - clockW(px), clockBase, px)
        }
        d.stripes += StripeAt(true, STRIPE_MID, 0.5f); d.stripes += StripeAt(false, STRIPE_LEFT)
        d.accents += NSeg(w, h * 0.55f, w, h * 0.75f)
        publishNeon(d, w, h, chamfer)
    }

    // ---- Tiles ------------------------------------------------------------------------------------
    private fun buildTiles(s: HudMetrics.Snapshot) {
        val keyPx = sp(9f); val valPx = sp(17f); val subPx = sp(9.5f); val px = sp(11.5f)
        val pad = sp(17f); val tileGap = sp(7f); val innerPad = sp(9f)

        class TileSpec(val key: String, val col: Int, val value: List<Span>, val sub: List<Span>?, val wide: Boolean = false)
        fun subOf(text: String?): List<Span>? = text?.let { listOf(Span(it, colDim, subPx)) }
        fun dotJoin(parts: List<List<Span>>): List<Span>? {
            if (parts.isEmpty()) return null
            val l = ArrayList<Span>()
            for (p in parts) { if (l.isNotEmpty()) l += Span("  ·  ", colDim, subPx); l += p }
            return l
        }
        val tiles = ArrayList<TileSpec>()
        if (showFPS) {
            tiles += TileSpec("FPS", colFps, listOf(Span(fpsText(fpsNow), colValue, valPx), Span(" fps", colDim, valPx * 0.5f)),
                subOf("${fmt1(fpsAvg)} avg · ${lowText(lows.low1Fps) ?: "—"} 1%"))
            tiles += TileSpec("FRAME", colDim, msSpans(valPx, valPx * 0.5f), subOf("${fmt1(lows.minMs)} – ${fmt1(lows.maxMs)} ms"))
        }
        if (showGPU) tiles += TileSpec("GPU", colGpu, numUnit(s.gpuPercent?.toString(), "%", valPx, valPx * 0.5f), dotJoin(listOfNotNull(
            if (showGpuTemp) pillTemp(s.gpuTempC, HudMetrics.TempSensor.GPU, subPx, subPx * 0.8f).ifEmpty { null } else null,
            s.gpuClockMhz?.let { listOf(Span("${it}MHz", colDim, subPx)) })))
        if (showCPU) tiles += TileSpec("CPU", colCpu, numUnit(s.cpuPercent?.toString(), "%", valPx, valPx * 0.5f), dotJoin(listOfNotNull(
            if (showCpuTemp) pillTemp(s.cpuTempC, HudMetrics.TempSensor.CPU, subPx, subPx * 0.8f).ifEmpty { null } else null,
            s.cpuClockMhz?.let { listOf(Span("${it}MHz", colDim, subPx)) })))
        if (showVram) s.vramText()?.let { tiles += TileSpec("VRAM", colVram, valueUnit(it, valPx, valPx * 0.5f), null) }
        if (showRAM) tiles += TileSpec("RAM", colRam, numUnit(s.ramPercent.roundToInt().toString(), "%", valPx, valPx * 0.5f),
            subOf("${s.ramUsedText()} / ${s.ramTotalText()}"))
        run {
            val bp = if (showBattery) s.battery.percent else null
            val bt = if (showBatteryTemp) pillTemp(s.battery.tempC, HudMetrics.TempSensor.BATTERY, subPx, subPx * 0.8f) else emptyList()
            val bw = powerSpans(s, subPx, colDim, " charging")
            if (bp != null || bt.isNotEmpty() || bw != null)
                tiles += TileSpec("BAT", colBat, numUnit(bp?.toString(), "%", valPx, valPx * 0.5f), dotJoin(listOfNotNull(bt.ifEmpty { null }, bw)))
        }
        if (showEngine && engineLabel.isNotBlank())
            tiles += TileSpec("API", colFps, listOf(Span(engineLabel, colValue, valPx * 0.82f)), subOf(dxVersion().ifBlank { null }))
        if (displayServer.isNotBlank())
            tiles += TileSpec("DISPLAY", colDisp, listOf(Span(displayServer, colValue, valPx * 0.82f)),
                if (hdrState != FusionHdr.NONE) hdrLine(subPx) else if (showResolution) subOf(resolutionString()) else null)
        upscaler?.let { st -> tiles += TileSpec("UPSCALER", colUps, listOf(Span(st.engineLabel, colValue, valPx * 0.82f)), subOf(upscalerSub()), wide = true) }
        // The GPU name heads the panel (the watts live in the BAT tile here).
        val header = headerSpans(s, px, watts = false)
        if (tiles.isEmpty() && header == null) { contentW = 0f; contentH = 0f; return }

        fun tileW(t: TileSpec) = max(max(measure(t.key, keyPx), runWidth(t.value)), t.sub?.let { runWidth(it) } ?: 0f) + innerPad * 2
        var normalW = sp(100f)
        for (t in tiles) normalW = if (t.wide) max(normalW, (tileW(t) - tileGap) / 2f) else max(normalW, tileW(t))
        val fullW = normalW * 2 + tileGap
        val tileH = sp(8f) + capH(keyPx) + sp(8f) + capH(valPx) + sp(7f) + capH(subPx) + sp(9f)

        val d = NeonDraft()
        val lh = lineH(px)
        var y = pad
        var right = pad + fullW
        if (header != null) {
            val end = placeRun(pad + sp(4f), y - ascent(px), header); right = max(right, end)
            d.underlines += NSeg(pad + sp(4f), y + lh + sp(2f), end, y + lh + sp(2f))
            y += lh + sp(9f)
        }
        fun place(t: TileSpec, tx: Float, ty: Float, tw: Float) {
            d.tiles += NTile(tx, ty, tx + tw, ty + tileH, t.col)
            var b = ty + sp(8f) + capH(keyPx)
            placeRun(tx + innerPad, b, listOf(Span(t.key, t.col, keyPx)))
            b += sp(8f) + capH(valPx)
            placeRun(tx + innerPad, b, t.value)
            t.sub?.let { b += sp(7f) + capH(subPx); placeRun(tx + innerPad, b, it) }
        }
        var x = pad; var col = 0
        for (t in tiles) {
            if (t.wide) {
                if (col != 0) { y += tileH + tileGap; col = 0; x = pad }
                place(t, pad, y, fullW)
                y += tileH + tileGap
            } else {
                place(t, x, y, normalW)
                col++; x += normalW + tileGap
                if (col == 2) { col = 0; x = pad; y += tileH + tileGap }
            }
        }
        if (col != 0) y += tileH + tileGap
        y -= tileGap
        var clockBase = -1f
        if (showClockTime) { y += sp(9f); clockBase = y + capH(px); y = clockBase; right = max(right, pad + clockW(px)) }
        val h = y + pad + sp(2f)
        val chamfer = neonChamfer(h)
        val (_, w) = fitNeon(d, right + pad, h, chamfer)
        if (clockBase >= 0f) {
            val re = rightEdge(w, h, chamfer, clockBase - capH(px) - sp(2f), clockBase + sp(3f), pad)
            placeClock(d, re - clockW(px), clockBase, px)
        }
        d.stripes += StripeAt(true, STRIPE_RIGHT); d.stripes += StripeAt(false, STRIPE_LEFT)
        d.accents += NSeg(w, h * 0.3f, w, h * 0.42f)
        publishNeon(d, w, h, chamfer)
    }

    // ---- Pill -------------------------------------------------------------------------------------
    // Left: API caption, big FPS, clock with an icon. Right, past a divider: GPU name · watts (on a
    // charger: GPU name, "⚡ Charging" at the line's right end) over a thin line, then GPU / CPU / BAT
    // as aligned columns (name, %, ·, temperature), then display server · frame time, the optional HDR
    // line and the upscaler's two lines.
    // Row order (user, 2026-12-15): GPU name · watts / GPU % · GPU temp / CPU % · CPU temp /
    // battery % · battery temp / display server · frame time. GPU and battery temperature show here
    // unless switched off (showGpuTempPill / showBatteryTempPill).
    // Third section (user, 2026-12-21), only while one of its switches is on: RAM and VRAM level with
    // the GPU and CPU rows, the FPS graph below them.
    /** "6.3GiB" as "6.3G", the unit small. */
    private fun memSpans(text: String, px: Float): List<Span> = valueUnit(text.replace("iB", ""), px, px * 0.7f)

    private class PillCell(val label: Span, val value: Span?, val temp: List<Span>)

    private fun buildPill(s: HudMetrics.Snapshot) {
        val bigPx = sp(36f); val bigUnitPx = bigPx * 0.36f; val stkPx = sp(11.5f)
        val tempUnitPx = stkPx * 0.7f
        val padX = sp(14f); val padY = sp(11f)
        val colGap = sp(13f); val rowGap = sp(3.5f); val cellGap = sp(6f); val lineGapL = sp(7f)
        val underGap = sp(4f)
        val stkH = lineH(stkPx); val stkAsc = ascent(stkPx)

        // ---- left column: API caption / big FPS / clock ----
        val generating = differs(fpsNow)
        val fpsPx = if (generating) bigPx * 0.55f else bigPx
        val unitPx = if (generating) bigUnitPx * 0.8f else bigUnitPx
        val fpsStr = fpsText(fpsNow)
        val fpsUnit = Span(" fps", colDim, unitPx)
        // A floor under the number's width so the panel does not twitch as the FPS goes 9 -> 10 -> 9.
        val fpsFloor = if (generating) 0f else measure(if (fpsDecimal) "88.8" else "88", fpsPx)
        val fpsW = max(measure(fpsStr, fpsPx), fpsFloor) + measure(fpsUnit.text, unitPx)
        val apiStr = apiLabel(); val hasApi = apiStr != "FPS"
        val capStk = capH(stkPx); val capBig = capH(fpsPx)
        var leftH = capBig
        if (hasApi) leftH += capStk + lineGapL
        if (showClockTime) leftH += lineGapL + capStk
        val leftW = maxOf(if (hasApi) measure(apiStr, stkPx) else 0f, fpsW, if (showClockTime) clockW(stkPx) else 0f)

        // ---- right column ----
        // On a charger "⚡ Charging" goes to the header line's right end (pushed there after the fit).
        val charge = headerCharge(s, stkPx)
        val header = headerSpans(s, stkPx, watts = charge == null, compact = true)
        val hasHeader = header != null || charge != null
        val grid = ArrayList<PillCell>()
        if (showGPU || (showGpuTempPill && s.gpuTempC != null)) grid += PillCell(
            Span("GPU", colGpu, stkPx),
            if (showGPU) Span("${s.gpuPercent ?: "—"}%", colGpu, stkPx) else null,
            if (showGpuTempPill) pillTemp(s.gpuTempC, HudMetrics.TempSensor.GPU, stkPx, tempUnitPx) else emptyList())
        if (showCPU || (showCpuTemp && s.cpuTempC != null)) grid += PillCell(
            Span("CPU", colCpu, stkPx),
            if (showCPU) Span("${s.cpuPercent ?: "—"}%", colCpu, stkPx) else null,
            if (showCpuTemp) pillTemp(s.cpuTempC, HudMetrics.TempSensor.CPU, stkPx, tempUnitPx) else emptyList())
        val batPct = if (showBattery) s.battery.percent else null
        val batTemp = if (showBatteryTempPill) s.battery.tempC else null
        if (batPct != null || batTemp != null) grid += PillCell(
            Span("BAT", colBat, stkPx),
            batPct?.let { Span("$it%", colBat, stkPx) },
            pillTemp(batTemp, HudMetrics.TempSensor.BATTERY, stkPx, tempUnitPx))
        val tail = ArrayList<List<Span>>()
        tail += ArrayList<Span>().apply {
            if (displayServer.isNotBlank()) { add(Span(displayServer, colDisp, stkPx)); add(Span(" · ", colDim, stkPx)) }
            addAll(msSpans(stkPx))
        }
        if (hdrState != FusionHdr.NONE) tail += hdrLine(stkPx)
        if (upscaler != null) tail.addAll(upscalerPillLines(stkPx))

        // grid columns: name | % (right-aligned) | · | temperature
        val dot = "·"
        val labelW = grid.maxOfOrNull { measure(it.label.text, stkPx) } ?: 0f
        val hasVal = grid.any { it.value != null }
        val valW = if (!hasVal) 0f else max(grid.maxOf { c -> c.value?.let { measure(it.text, stkPx) } ?: 0f }, measure("100%", stkPx))
        val hasTemp = grid.any { it.temp.isNotEmpty() }
        val tempFloor = runWidth(listOf(Span("88", 0, stkPx), Span("°C", 0, tempUnitPx)))
        val tempW = if (!hasTemp) 0f else max(grid.maxOf { runWidth(it.temp) }, tempFloor)
        val xValR = labelW + cellGap + valW
        val xDot = (if (hasVal) xValR else labelW) + cellGap
        val xTemp = xDot + measure(dot, stkPx) + cellGap
        val gridW = when { hasTemp -> xTemp + tempW; hasVal -> xValR; else -> labelW }
        val statsW = max(gridW, tail.maxOfOrNull { runWidth(it) } ?: 0f)
        val nameW = header?.let { runWidth(it) } ?: 0f
        // On a charger the line holds the GPU name, a gap and "⚡ Charging".
        val headerW = if (charge == null) nameW else (if (header != null) nameW + sp(12f) else 0f) + runWidth(charge)
        // A GPU name much wider than the stats (a Wayland spoof such as "Radeon RX 6800/6800 XT /
        // 6900 XT spoof") would stretch the panel around empty space: it gets a line across the top.
        val nameOnTop = hasHeader && headerW > statsW * 1.25f
        val headerInColumn = hasHeader && !nameOnTop
        val mainW = if (headerInColumn) max(statsW, headerW) else statsW
        val rows = grid.size + tail.size + (if (headerInColumn) 1 else 0)
        var rightH = rows * stkH + (rows - 1).coerceAtLeast(0) * rowGap
        if (headerInColumn) rightH += underGap

        // ---- third section: RAM / VRAM, then the FPS graph ----
        val mem = ArrayList<Pair<Span, List<Span>>>()
        if (showRAM) mem += Span("RAM", colRam, stkPx) to memSpans(s.ramUsedText(), stkPx)
        if (showVram) s.vramText()?.let { mem += Span("VRAM", colVram, stkPx) to memSpans(it, stkPx) }
        val hasGraph = showFPS && showGraph
        val hasMem = mem.isNotEmpty()
        val memW = if (!hasMem) 0f else mem.maxOf { measure(it.first.text, stkPx) } + cellGap +
            max(mem.maxOf { runWidth(it.second) }, runWidth(memSpans("88.8GiB", stkPx)))
        val extraW = if (hasMem) memW else if (hasGraph) sp(60f) else 0f
        // Row tops of the middle column, counted from its top (its header line is not a row here).
        val rowPitch = stkH + rowGap
        val rowTop0 = if (headerInColumn) stkH + underGap + rowGap else 0f
        val graphRow = mem.size
        val graphEndRow = (grid.size + tail.size - 1).coerceIn(graphRow + 1, graphRow + 2)
        val graphInset = if (hasMem) sp(3f) else 0f
        val extraH = when {
            hasGraph -> rowTop0 + graphEndRow * rowPitch + stkH
            hasMem -> rowTop0 + (mem.size - 1) * rowPitch + stkH
            else -> 0f
        }
        val rightW = if (extraW > 0f) mainW + colGap + extraW else mainW
        val blockH = max(rightH, extraH)
        val topLineH = if (nameOnTop) stkH + underGap + rowGap else 0f

        val innerH = max(leftH, blockH)
        val h = padY + topLineH + innerH + padY
        val chamfer = neonChamfer(h)
        val leftX = padX
        val dividerX = leftX + leftW + colGap
        val rightX = dividerX + colGap
        var w = rightX + rightW + padX
        if (nameOnTop) w = max(w, padX + headerW + padX)
        val d = NeonDraft()

        // ---- place the left column ----
        var y = padY + topLineH + (innerH - leftH) / 2f
        if (hasApi) { y += capStk; placeRun(leftX, y, listOf(Span(apiStr, colFps, stkPx))); y += lineGapL }
        y += capBig
        val afterNum = placeRun(leftX, y, listOf(Span(fpsStr, colValue, fpsPx)))
        placeRun(afterNum, y, listOf(fpsUnit))
        if (showClockTime) { y += lineGapL + capStk; placeClock(d, leftX, y, stkPx) }

        // ---- place the right column ----
        var topUnderY = -1f
        var chargeAt = -1; var chargeX = 0f; var chargeBase = 0f; var chargeUnderY = -1f
        if (nameOnTop) {
            val base = padY - stkAsc
            val end = header?.let { placeRun(padX, base, it) } ?: padX
            if (charge != null) {
                chargeX = if (header != null) end + sp(12f) else padX
                chargeAt = glyphs.size; chargeBase = base
                placeRun(chargeX, base, charge)
            }
            topUnderY = padY + stkH + underGap * 0.5f
        }
        val blockY = padY + topLineH + (innerH - blockH) / 2f
        var ry = blockY
        if (headerInColumn) {
            val base = ry - stkAsc
            val end = header?.let { placeRun(rightX, base, it) } ?: rightX
            val uy = ry + stkH + underGap * 0.5f
            if (charge == null) d.underlines += NSeg(rightX, uy, rightX + headerW, uy)
            else {
                chargeX = if (header != null) end + sp(12f) else rightX
                chargeAt = glyphs.size; chargeBase = base; chargeUnderY = uy
                placeRun(chargeX, base, charge)
            }
            ry += stkH + underGap + rowGap
        }
        for (cell in grid) {
            val base = ry - stkAsc
            placeRun(rightX, base, listOf(cell.label))
            cell.value?.let { v -> placeRun(rightX + xValR - measure(v.text, stkPx), base, listOf(v)) }
            if (cell.value != null && cell.temp.isNotEmpty()) placeRun(rightX + xDot, base, listOf(Span(dot, colDim, stkPx)))
            if (cell.temp.isNotEmpty()) placeRun(rightX + xTemp, base, cell.temp)
            ry += stkH + rowGap
        }
        for (l in tail) { placeRun(rightX, ry - stkAsc, l); ry += stkH + rowGap }

        if (extraW > 0f) {
            val ex = rightX + mainW + colGap
            mem.forEachIndexed { i, (label, value) ->
                val base = blockY + rowTop0 + i * rowPitch - stkAsc
                placeRun(ex, base, listOf(label))
                placeRun(ex + extraW - runWidth(value), base, value)
            }
            if (hasGraph) d.graph = RectF(ex, blockY + rowTop0 + graphRow * rowPitch + graphInset,
                ex + extraW, blockY + rowTop0 + graphEndRow * rowPitch + stkH - graphInset)
            val gapX = ex - colGap / 2f
            d.dividers += NSeg(gapX, topLineH + padY * 0.9f, gapX, h - padY * 0.9f)
        }

        d.dividers += NSeg(dividerX, topLineH + padY * 0.6f, dividerX, h - padY * 0.6f)
        d.stripes += StripeAt(true, STRIPE_AT, dividerX - sp(8f) - stripesWidth())
        d.stripes += StripeAt(false, STRIPE_LEFT)
        val (shift, wFit) = fitNeon(d, w, h, chamfer)
        if (topUnderY >= 0f) d.underlines += NSeg(padX + shift, topUnderY, wFit - padX, topUnderY)
        if (chargeAt >= 0 && charge != null) {
            val cx = pushRight(chargeAt, charge, chargeX, shift,
                if (extraW > 0f && !nameOnTop) rightX + shift + mainW
                else rightEdge(wFit, h, chamfer, chargeBase - capH(stkPx) - sp(2f), chargeBase + sp(3f), padX))
            if (chargeUnderY >= 0f) d.underlines += NSeg(rightX + shift, chargeUnderY, cx + runWidth(charge), chargeUnderY)
        }
        publishNeon(d, wFit, h, chamfer)
    }

    // ---- Mega -------------------------------------------------------------------------------------
    private fun buildMega(s: HudMetrics.Snapshot) {
        val px = sp(11.5f); val unitPx = px * 0.7f; val corePx = sp(10.5f); val lowPx = sp(10.5f)
        val bandPx = sp(10.3f); val smallPx = sp(9.5f); val bigPx = sp(30f)
        val padX = sp(22f); val padY = sp(19f); val rowGap = sp(3.2f); val cellGap = sp(6f); val colGap = sp(13f)
        val gh = sp(26f)
        val lh = lineH(px); val asc = ascent(px)
        val d = NeonDraft()
        var y = padY
        // On a charger "⚡ Charging" goes to the header line's right end, before the elapsed time: drafted
        // after the GPU name here (so the fit makes room), pushed right once the width is known.
        val charge = headerCharge(s, px)
        val header = headerSpans(s, px, watts = charge == null)
        val elapsed = if (showSession) listOf(Span("elapsed ", colDim, px * 0.85f), Span(elapsedString(), colValue, px * 0.85f)) else null
        var headerEnd = padX
        var underY = -1f
        val headerBase = y - asc
        var chargeAt = -1; var chargeX = 0f
        if (header != null || charge != null || elapsed != null) {
            if (header != null) headerEnd = placeRun(padX, headerBase, header)
            if (charge != null) {
                chargeX = if (header != null) headerEnd + sp(12f) else padX
                chargeAt = glyphs.size
                headerEnd = placeRun(chargeX, headerBase, charge)
            }
            underY = y + lh + sp(2f)
            y += lh + sp(4f) + rowGap
        }
        val top = y

        // ---- left: GPU / CPU, then the cores with a usage bar each ----
        var ly = top; var leftR = padX
        val grid = gpuCpuRows(s, px, unitPx)
        if (grid.isNotEmpty()) { val (b, r) = layoutGrid(grid, padX, ly, px, rowGap, cellGap); ly = b + rowGap + sp(3f); leftR = max(leftR, r) }
        var cores = 0
        if (showPerCore) {
            val pct = s.perCorePercent; val clk = s.perCoreClockMhz
            cores = max(pct.size, clk.size)
            val ch = lineH(corePx); val ca = ascent(corePx)
            val labW = measure("C${max(cores - 1, 0)}", corePx)
            val barW = sp(34f); val pctW = measure("100%", corePx)
            for (i in 0 until cores) {
                // Not one of the game's cores (core pick / Prefer big cores): same row, greyed out.
                val off = gameCoreMask != 0 && (gameCoreMask shr i) and 1 == 0
                val base = ly - ca
                placeRun(padX, base, listOf(Span("C$i", if (off) colOff else colCpu, corePx)))
                val bx = padX + labW + sp(6f)
                val p = if (i < pct.size && pct[i] >= 0) pct[i] else null
                d.bars += NBar(bx, ly + ch * 0.29f, bx + barW, ly + ch * 0.71f, ((p ?: 0) / 100f).coerceIn(0f, 1f),
                    if (off) colOff else colCpu)
                val vc = if (off) colOff else colValue; val uc = if (off) colOff else colDim
                val pr = if (p != null) listOf(Span("$p", vc, corePx), Span("%", uc, corePx * 0.7f)) else listOf(Span("—", colDim, corePx))
                val pctEnd = bx + barW + sp(6f) + pctW
                placeRun(pctEnd - runWidth(pr), base, pr)
                val mz = if (i < clk.size && clk[i] > 0) listOf(Span("${clk[i]}", vc, corePx), Span("MHz", uc, corePx * 0.7f))
                         else listOf(Span("—", colDim, corePx))
                leftR = max(leftR, placeRun(pctEnd + sp(7f), base, mz))
                ly += ch + sp(1.6f)
            }
        }
        val hasLeft = grid.isNotEmpty() || cores > 0

        // ---- right: VRAM, RAM, SWP, NET, BAT, then the FPS block ----
        val divX = leftR + colGap
        val rx = if (hasLeft) leftR + colGap * 2 else padX
        val rrows = ArrayList<HudRow>()
        if (showVram) s.vramText()?.let { rrows += HudRow(Span("VRAM", colVram, px), valueUnit(it, px, unitPx)) }
        if (showRAM) rrows += HudRow(Span("RAM", colRam, px), usedTotal(s.ramUsedText(), s.ramTotalText(), px, unitPx) +
            listOf(Span("  ", colDim, px), Span("${s.ramPercent.roundToInt()}", colValue, px), Span("%", colDim, unitPx)))
        if (showSwap) s.swapUsedText()?.let { rrows += HudRow(Span("SWP", colVram, px), usedTotal(it, s.swapTotalText(), px, unitPx)) }
        if (showNet && s.netDownBps != null) {
            val dn = (s.netDownBps ?: 0L) / 1024L; val up = (s.netUpBps ?: 0L) / 1024L
            rrows += HudRow(Span("NET", colFps, px), listOf(Span("↓", colDim, px), Span(" $dn", colValue, px),
                Span("   ↑", colDim, px), Span(" $up", colValue, px), Span(" KB/s", colDim, unitPx)))
        }
        run {
            val v = ArrayList<Span>()
            if (showBattery) s.battery.percent?.let { v += Span("$it%", colBat, px) }
            if (showBatteryTemp) pillTemp(s.battery.tempC, HudMetrics.TempSensor.BATTERY, px, unitPx).let {
                if (it.isNotEmpty()) { if (v.isNotEmpty()) v += Span(" · ", colDim, px); v += it }
            }
            // The watts head the panel with the GPU name; with no header line they stay here.
            if (header == null && charge == null) powerSpans(s, px, colValue)?.let { if (v.isNotEmpty()) v += Span(" · ", colDim, px); v += it }
            if (v.isNotEmpty()) rrows += HudRow(Span("BAT", colBat, px), v)
        }
        var ry = top; var rightR = rx
        if (rrows.isNotEmpty()) { val (b, r) = layoutColumn(rrows, rx, ry, px, rowGap, sp(10f)); ry = b + rowGap; rightR = max(rightR, r) }
        if (showFPS) {
            val divY = ry + sp(2f)
            val (bottom, r, _) = fpsBlock(rx, divY + sp(8f), px, bigPx, lowPx)
            rightR = max(rightR, r)
            if (rrows.isNotEmpty()) d.dividers += NSeg(rx, divY, rightR, divY)
            ry = bottom + sp(3f)
        }
        if (hasLeft && (rrows.isNotEmpty() || showFPS)) d.dividers += NSeg(divX, top, divX, max(ly, ry) - sp(4f))

        // ---- bottom: RES · DISP · HDR · SCALE · Proton, the graph, DX version · wrapper + clock ----
        var yb = max(ly, ry) + sp(6f)
        val bandDivY = yb; yb += sp(7f)
        val contentR = maxOf(leftR, rightR, padX + sp(220f))
        val band = ArrayList<List<Span>>()
        if (showResolution) band.add(listOf(Span("RES ", colDim, bandPx), Span(resolutionString(), colValue, bandPx)))
        if (displayServer.isNotBlank()) band.add(listOf(Span("DISP ", colDim, bandPx), Span(displayServer, colDisp, bandPx)))
        if (hdrState != FusionHdr.NONE) band.add(listOf(Span("HDR ", colDim, bandPx)) + hdrValue(bandPx))
        if (upscaler != null) band.add(listOf(Span("SCALE ", colDim, bandPx)) + upscalerValue(bandPx, compact = true))
        if (showProton && wineVersion.isNotBlank()) band.add(listOf(Span(wineVersion, colVram, bandPx)))
        var bandR = padX
        if (band.isNotEmpty()) { val (bb, br) = layoutWrap(band, padX, yb, contentR - padX, bandPx, sp(3f)); yb = bb + sp(6f); bandR = br }
        var gTop = -1f
        if (showGraph) { gTop = yb; yb += gh + sp(8f) }
        val stack = ArrayList<Span>()
        val dxLine = dxVersionLabeled()
        if (showDxVer && dxLine.isNotBlank()) stack += Span(dxLine, colDim, smallPx)
        if (showWrapper && graphicsWrapper.isNotBlank()) { if (stack.isNotEmpty()) stack += Span(" · ", colDim, smallPx); stack += Span(graphicsWrapper, colDim, smallPx) }
        var lineBase = -1f
        if (stack.isNotEmpty() || showClockTime) {
            lineBase = yb + capH(px)
            if (stack.isNotEmpty()) placeRun(padX, lineBase, stack)
            yb = lineBase
        } else yb -= sp(6f)
        val h = yb + padY
        var w0 = max(maxOf(contentR, bandR), padX + runWidth(stack) + sp(16f) + (if (showClockTime) clockW(px) else 0f)) + padX
        w0 = max(w0, headerEnd + (elapsed?.let { sp(20f) + runWidth(it) } ?: 0f) + padX)
        val chamfer = neonChamfer(h)
        if (hasLeft) d.stripes += StripeAt(true, STRIPE_AT, divX - sp(8f) - stripesWidth())
        val (shift, w) = fitNeon(d, w0, h, chamfer)
        val x0 = padX + shift; val x1 = w - padX
        var underEnd = headerEnd + shift
        var elapsedX = -1f
        elapsed?.let {
            val ex = x1 - runWidth(it)
            placeRun(ex, headerBase, it)
            underEnd = ex - sp(10f)
            elapsedX = ex
        }
        if (chargeAt >= 0 && charge != null) {
            val edge = if (elapsedX >= 0f) elapsedX - sp(20f)
                else rightEdge(w, h, chamfer, headerBase - capH(px) - sp(2f), headerBase + sp(3f), padX)
            val cx = pushRight(chargeAt, charge, chargeX, shift, edge)
            if (elapsedX < 0f) underEnd = cx + runWidth(charge)
        }
        if (underY >= 0f && underEnd > x0) d.underlines += NSeg(x0, underY, underEnd, underY)
        d.dividers += NSeg(x0, bandDivY, x1, bandDivY)
        if (gTop >= 0f) d.graph = RectF(x0, gTop, x1, gTop + gh)
        if (showClockTime && lineBase >= 0f) {
            val re = rightEdge(w, h, chamfer, lineBase - capH(px) - sp(2f), lineBase + sp(3f), padX)
            placeClock(d, re - clockW(px), lineBase, px)
        }
        d.stripes += StripeAt(false, STRIPE_LEFT); d.stripes += StripeAt(false, STRIPE_BEFORE_ACCENT)
        publishNeon(d, w, h, chamfer)
    }

    // ---- Bar --------------------------------------------------------------------------------------
    // One thin strip with every reading in a line, sections split by dividers (user 2026-12-15:
    // "short size, metrics selectable as usual to be full as well"). Shares the switches of the other
    // sizes. Order: API · display server | FPS · ms | graph | GPU | CPU | RAM | BAT | HDR | upscaler | clock.
    private fun buildBar(s: HudMetrics.Snapshot) {
        val px = sp(11.5f); val unitPx = px * 0.7f; val bigPx = sp(19f)
        val h = sp(34f); val chamfer = h * 0.36f
        val pad = sp(14f) + chamfer * 0.5f; val sgap = sp(9f); val graphW = sp(56f)
        // a section is text, the graph (null spans) or the clock (empty spans)
        val secs = ArrayList<List<Span>?>()
        val clockSec: List<Span> = ArrayList()   // a marker of its own (compared by identity)
        if (showEngine && engineLabel.isNotBlank()) secs += ArrayList<Span>().apply {
            add(Span(engineLabel, colFps, px))
            if (displayServer.isNotBlank()) { add(Span(" · ", colDim, px)); add(Span(displayServer, colDisp, px)) }
        }
        if (showFPS) {
            val generating = differs(fpsNow)
            secs += listOf(Span(fpsText(fpsNow), colValue, if (generating) bigPx * 0.7f else bigPx), Span(" fps", colDim, sp(9.5f)),
                Span("   ", colDim, px)) + msSpans(px)
            if (showGraph) secs += null
        }
        if (showGPU || (showGpuTempPill && s.gpuTempC != null)) secs += ArrayList<Span>().apply {
            add(Span("GPU ", colGpu, px))
            if (showGPU) add(Span("${s.gpuPercent ?: "—"}%", colGpu, px))
            if (showGpuTempPill) pillTemp(s.gpuTempC, HudMetrics.TempSensor.GPU, px, unitPx).let {
                if (it.isNotEmpty()) { if (showGPU) add(Span(" · ", colDim, px)); addAll(it) }
            }
        }
        if (showCPU || (showCpuTemp && s.cpuTempC != null)) secs += ArrayList<Span>().apply {
            add(Span("CPU ", colCpu, px))
            if (showCPU) add(Span("${s.cpuPercent ?: "—"}%", colCpu, px))
            if (showCpuTemp) pillTemp(s.cpuTempC, HudMetrics.TempSensor.CPU, px, unitPx).let {
                if (it.isNotEmpty()) { if (showCPU) add(Span(" · ", colDim, px)); addAll(it) }
            }
        }
        if (showRAM) secs += listOf(Span("RAM ", colRam, px)) + usedTotal(s.ramUsedText(), s.ramTotalText(), px, unitPx)
        run {
            val l = ArrayList<Span>()
            if (showBattery) s.battery.percent?.let { l += Span("$it%", colBat, px) }
            if (showBatteryTempPill) pillTemp(s.battery.tempC, HudMetrics.TempSensor.BATTERY, px, unitPx).let {
                if (it.isNotEmpty()) { if (l.isNotEmpty()) l += Span(" · ", colDim, px); l += it }
            }
            powerSpans(s, px, colValue)?.let { if (l.isNotEmpty()) l += Span(" · ", colDim, px); l += it }
            if (l.isNotEmpty()) secs += listOf(Span("BAT ", colBat, px)) + l
        }
        if (hdrState != FusionHdr.NONE) secs += hdrLine(px)
        upscalerPillLines(px).firstOrNull()?.let { secs += it }
        if (showClockTime) secs += clockSec
        if (secs.isEmpty()) { contentW = 0f; contentH = 0f; return }

        val d = NeonDraft()
        var x = pad
        for ((i, sec) in secs.withIndex()) {
            when {
                sec == null -> {
                    d.graph = RectF(x, h * 0.2f, x + graphW, h * 0.8f)
                    x += graphW
                }
                sec === clockSec -> {
                    placeClock(d, x, h / 2f + capH(px) / 2f, px)
                    x += clockW(px)
                }
                else -> {
                    val big = sec.maxOfOrNull { it.sizePx } ?: px
                    x = placeRun(x, h / 2f + capH(big) / 2f, sec)
                }
            }
            if (i < secs.size - 1) {
                x += sgap
                d.dividers += NSeg(x, h * 0.22f, x, h * 0.78f)
                x += sgap
            }
        }
        d.stripes += StripeAt(true, STRIPE_LEFT); d.stripes += StripeAt(false, STRIPE_RIGHT)
        val (_, w) = fitNeon(d, x + pad, h, chamfer)
        publishNeon(d, w, h, chamfer)
    }

    /** Places a column of "label + value" rows; returns (bottomY, rightX). Appends glyphs. Rows flagged
     *  [HudRow.inline] opt out of the shared label column (value follows the label directly). */
    private fun layoutColumn(rows: List<HudRow>, x: Float, y0: Float,
                             rowPx: Float, lineGap: Float, lvGap: Float): Pair<Float, Float> {
        if (rows.isEmpty()) return Pair(y0, x)
        var labelCol = 0f
        for (r in rows) if (!r.inline) labelCol = max(labelCol, measure(r.label.text, rowPx))
        val h = lineH(rowPx); val asc = ascent(rowPx)
        var y = y0; var right = x
        for (r in rows) {
            val baseline = y - asc
            placeRun(x, baseline, listOf(r.label))
            val valX = if (r.inline) x + measure(r.label.text, rowPx) + lvGap
                       else x + labelCol + lvGap
            val end = placeRun(valX, baseline, r.vals)
            right = max(right, end)
            y += h + lineGap
        }
        return Pair(y - lineGap, right)
    }

    /** Places wrapping " · "-separated info fragments within maxWidth; returns (bottomY, rightX). */
    private fun layoutWrap(fragments: List<List<Span>>, x: Float, y0: Float, maxWidth: Float,
                           px: Float, lineGap: Float): Pair<Float, Float> {
        if (fragments.isEmpty()) return Pair(y0, x)
        val h = lineH(px); val asc = ascent(px)
        val sepW = measure(" · ", px)
        var cx = x; var y = y0; var right = x; var firstOnLine = true
        for (frag in fragments) {
            val w = runWidth(frag)
            if (!firstOnLine && (cx + sepW + w - x) > maxWidth) { y += h + lineGap; cx = x; firstOnLine = true }
            if (!firstOnLine) { placeRun(cx, y - asc, listOf(Span(" · ", colDim, px))); cx += sepW }
            val end = placeRun(cx, y - asc, frag)
            cx = end; right = max(right, end); firstOnLine = false
        }
        return Pair(y + h, right)
    }

    // ---- frame drawing ----------------------------------------------------------------------------
    private fun octagon(l: Float, t: Float, r: Float, b: Float, c: Float): Path = Path().apply {
        moveTo(l + c, t); lineTo(r - c, t); lineTo(r, t + c); lineTo(r, b - c)
        lineTo(r - c, b); lineTo(l + c, b); lineTo(l, b - c); lineTo(l, t + c); close()
    }

    /** Four slanted bars ("////") from [x0] along the edge at [edgeY]; they straddle the edge. */
    private fun addStripes(path: Path, x0: Float, edgeY: Float, top: Boolean) {
        val sw = sp(6.5f); val sg = sp(3.2f); val sh = sp(4.5f); val slant = sh * 0.9f
        val yt = if (top) edgeY - sh * 0.4f else edgeY - sh * 0.6f
        val yb = yt + sh
        for (i in 0 until 4) {
            val x = x0 + i * (sw + sg)
            path.moveTo(x, yb); path.lineTo(x + slant, yt); path.lineTo(x + slant + sw, yt); path.lineTo(x + sw, yb); path.close()
        }
    }
    private fun stripesWidth(): Float = 4 * sp(6.5f) + 3 * sp(3.2f) + sp(4.5f) * 0.9f
    private fun withAlpha(c: Int, a: Int): Int = Color.argb(a, Color.red(c), Color.green(c), Color.blue(c))

    private fun renderNeonFrame(np: NeonPanel, st: NeonStyle): Bitmap {
        val bmp = Bitmap.createBitmap(
            kotlin.math.ceil(np.w + 2f * np.inset).toInt().coerceAtLeast(1),
            kotlin.math.ceil(np.h + 2f * np.inset).toInt().coerceAtLeast(1),
            Bitmap.Config.ARGB_8888)
        val c = Canvas(bmp)
        c.translate(np.inset, np.inset)
        val w = np.w; val h = np.h; val ch = np.chamfer
        val outer = octagon(0f, 0f, w, h, ch)
        val p = Paint(Paint.ANTI_ALIAS_FLAG)

        // background, with a faint tint of the accent at the top
        p.style = Paint.Style.FILL
        p.color = Color.argb(st.bgAlpha, 3, 8, 12)
        c.drawPath(outer, p)
        if (st.bgAlpha > 0) {
            p.shader = LinearGradient(0f, 0f, 0f, h * 0.6f, withAlpha(st.colA, st.bgAlpha * 22 / 255),
                Color.TRANSPARENT, Shader.TileMode.CLAMP)
            c.drawPath(outer, p)
            p.shader = null
        }

        // tile boxes (Tiles): faint fill, outline in the tile's colour, a bright tick on the top edge
        for (t in np.tiles) {
            val box = octagon(t.l, t.t, t.r, t.b, sp(5f))
            p.style = Paint.Style.FILL
            p.color = Color.argb((st.bgAlpha * 14 / 255).coerceAtLeast(6), 255, 255, 255)
            c.drawPath(box, p)
            p.style = Paint.Style.STROKE; p.strokeWidth = max(1f, sp(0.9f)); p.color = withAlpha(t.color, 110)
            c.drawPath(box, p)
            p.strokeWidth = sp(1.8f); p.color = withAlpha(t.color, 235)
            c.drawLine(t.l + sp(5f), t.t, t.l + sp(5f) + min(sp(18f), (t.r - t.l) * 0.25f), t.t, p)
        }

        // lines under the header names, fading out to the right
        p.style = Paint.Style.STROKE; p.strokeWidth = max(1f, sp(0.9f))
        for (u in np.underlines) {
            if (u.x1 <= u.x0) continue
            p.shader = LinearGradient(u.x0, 0f, u.x1, 0f, Color.argb(150, 225, 236, 245), Color.argb(0, 225, 236, 245),
                Shader.TileMode.CLAMP)
            c.drawLine(u.x0, u.y0, u.x1, u.y1, p)
        }
        p.shader = null

        // dividers
        p.strokeWidth = max(1f, sp(1f))
        p.color = if (st.strokeW > 0f) withAlpha(st.colA, 95) else Color.argb(70, 200, 200, 200)
        for (dv in np.dividers) c.drawLine(dv.x0, dv.y0, dv.x1, dv.y1, p)

        if (st.strokeW <= 0f) return bmp   // outline slider at 0: no frame, no glow

        val shader = LinearGradient(0f, 0f, w * 0.35f, h,
            intArrayOf(st.colA, st.colA, st.colB), floatArrayOf(0f, 0.55f, 1f), Shader.TileMode.CLAMP)
        val stripes = Path()
        for (s in np.stripes) addStripes(stripes, s.x, if (s.top) 0f else h, s.top)

        // glow (blurred, under everything)
        val glow = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE; strokeWidth = st.strokeW * 2.4f; strokeJoin = Paint.Join.MITER
            this.shader = shader; alpha = 170; maskFilter = BlurMaskFilter(sp(4.5f), BlurMaskFilter.Blur.NORMAL)
        }
        c.drawPath(outer, glow)
        glow.style = Paint.Style.FILL; glow.alpha = 140
        c.drawPath(stripes, glow)

        // crisp frame
        val line = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE; strokeWidth = st.strokeW; strokeJoin = Paint.Join.MITER; this.shader = shader
        }
        c.drawPath(outer, line)
        // brighter, thicker accents: left edge under the top corner, bottom edge before the right corner
        val thick = Paint(line).apply { strokeWidth = st.strokeW * 2.4f; strokeCap = Paint.Cap.BUTT }
        c.drawLine(0f, ch + sp(3f), 0f, ch + h * 0.22f, thick)
        c.drawLine(w - ch - w * 0.2f, h, w - ch - sp(3f), h, thick)
        for (a in np.accents) c.drawLine(a.x0, a.y0, a.x1, a.y1, thick)
        // thin inner line
        val ii = st.strokeW + sp(3f)
        val innerLine = Paint(line).apply { strokeWidth = max(1f, st.strokeW * 0.45f); alpha = 120 }
        c.drawPath(octagon(ii, ii, w - ii, h - ii, max(0f, ch - ii * 0.5858f)), innerLine)
        // stripes
        c.drawPath(stripes, Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL; this.shader = shader })
        return bmp
    }

    private fun drawNeon(canvas: Canvas, np: NeonPanel) {
        val st = neonStyleNow ?: neonStyle()
        val key = Pair(np, st)
        val frame = neonFrame?.takeIf { neonFrameKey == key }
            ?: renderNeonFrame(np, st).also { neonFrame = it; neonFrameKey = key }
        canvas.drawBitmap(frame, 0f, 0f, null)
        canvas.save()
        canvas.translate(np.inset, np.inset)
        // core usage bars (Mega)
        for (b in neonBars) {
            fillPaint.color = Color.argb(22, 255, 255, 255)
            canvas.drawRect(b.l, b.t, b.r, b.b, fillPaint)
            if (b.frac > 0f) {
                fillPaint.color = withAlpha(blend(b.color), 230)
                canvas.drawRect(b.l, b.t, b.l + (b.r - b.l) * b.frac, b.b, fillPaint)
            }
        }
        graphRect?.let { drawGraph(canvas, it) }
        for (g in glyphs) {
            drawPaint.textSize = g.sizePx
            drawPaint.color = g.color
            canvas.drawText(g.text, g.x, g.baseline, drawPaint)
        }
        iconPaint.color = blend(colValue)
        for (ck in neonClocks) {
            val cx = ck[0]; val cy = ck[1]; val r = ck[2]
            iconPaint.strokeWidth = max(1f, r * 0.22f)
            canvas.drawCircle(cx, cy, r - iconPaint.strokeWidth / 2f, iconPaint)
            canvas.drawLine(cx, cy, cx, cy - r * 0.55f, iconPaint)
            canvas.drawLine(cx, cy, cx + r * 0.42f, cy, iconPaint)
        }
        canvas.restore()
    }

    // ---- Measure / draw ---------------------------------------------------
    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        setMeasuredDimension(
            resolveSize(contentW.roundToInt(), widthMeasureSpec),
            resolveSize(contentH.roundToInt(), heightMeasureSpec),
        )
    }

    override fun onDraw(canvas: Canvas) {
        val np = neonPanel
        if (contentW > 0f && contentH > 0f && np != null) drawNeon(canvas, np)
        lockController.drawBadge(canvas)
    }

    /** Frame-time graph: fixed 0-50 ms like MangoHud (longer frames are clipped at the top), faint
     *  guide lines, a soft fill under the line and a glow. */
    private fun drawGraph(canvas: Canvas, rect: RectF) {
        val values = graphSamples.toList().filter { it.isFinite() }
        fillPaint.color = Color.argb(18, 255, 255, 255)
        for (k in 0..2) {
            val gy = rect.top + rect.height() * k / 2f
            canvas.drawRect(rect.left, gy, rect.right, gy + max(1f, sp(0.6f)), fillPaint)
        }
        if (values.size < 2) return
        val step = rect.width() / (values.size - 1)
        val path = Path()
        for (i in values.indices) {
            val px = rect.left + i * step
            val py = rect.bottom - (values[i] / GRAPH_MAX_MS).coerceIn(0f, 1f) * rect.height()
            if (i == 0) path.moveTo(px, py) else path.lineTo(px, py)
        }
        val col = blend(colGraph)
        val fill = Path(path).apply { lineTo(rect.right, rect.bottom); lineTo(rect.left, rect.bottom); close() }
        fillPaint.color = withAlpha(col, 46)
        canvas.drawPath(fill, fillPaint)
        graphPaint.color = withAlpha(col, 70); graphPaint.strokeWidth = sp(3.6f)
        canvas.drawPath(path, graphPaint)
        graphPaint.color = col; graphPaint.strokeWidth = sp(1.6f)
        canvas.drawPath(path, graphPaint)
    }

    override fun onTouchEvent(event: MotionEvent): Boolean = lockController.onTouchEvent(event)

    private companion object {
        const val GRAPH_CAP = 60
        const val GRAPH_MAX_MS = 50f
        // StripeAt anchors
        const val STRIPE_AT = 0
        const val STRIPE_LEFT = 1
        const val STRIPE_RIGHT = 2
        const val STRIPE_MID = 3
        const val STRIPE_BEFORE_ACCENT = 4

        fun parseIntOr(s: String?, d: Int): Int = try { s?.trim()?.toInt() ?: d } catch (e: Exception) { d }

        fun parseOutline(v: String?): Int = when (v?.trim()?.lowercase(Locale.US)) {
            null -> 40; "off" -> 0; "soft" -> 40; "strong" -> 70
            else -> v.trim().toIntOrNull()?.coerceIn(0, 100) ?: 40
        }
    }
}
