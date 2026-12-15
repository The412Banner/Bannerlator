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
    private val colLo = 0xFFE4E8EE.toInt()
    private val colDisp = 0xFF4DD0E1.toInt()   // display server (X11 / Wayland)
    private val colHdr = 0xFFFFD54F.toInt()    // HDR on screen
    private val colUps = 0xFF64FFDA.toInt()    // NeuralScale upscaler

    // ---- Paints -----------------------------------------------------------
    // The Pill uses a bold sans face (its neon look, user mockup 2026-12-15); every other size keeps
    // the bold monospace it always had.
    private val monoFace: Typeface = Typeface.create(Typeface.MONOSPACE, Typeface.BOLD)
    private val pillFace: Typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
    private fun faceFor(sz: FusionSize): Typeface = if (sz == FusionSize.PILL) pillFace else monoFace
    private val measurePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { typeface = monoFace }
    private val drawPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { typeface = monoFace }
    private val iconPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE; strokeCap = Paint.Cap.ROUND
    }
    private val bgPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE }
    private val tilePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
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
    private val tileRects = ArrayList<RectF>()
    /**
     * The Pill's neon panel (user mockup 2026-12-15): a cut-corner frame with a glow, slanted stripes on
     * the top and bottom edges, a divider between the FPS side and the stats, and a line under the GPU
     * name. Everything here is in PANEL coordinates; the panel sits [inset] in from the view's edges so
     * the glow has room. The frame is drawn once into [neonFrame] (software canvas, so the blur works on
     * Android 8/9 too) and only redrawn when this geometry or the look settings change.
     */
    private data class NeonPill(
        val inset: Float, val w: Float, val h: Float, val chamfer: Float,
        val dividerX: Float, val dividerTop: Float, val dividerBottom: Float,
        val underX0: Float, val underX1: Float, val underY: Float,   // underX1 <= underX0: no underline
        val topStripesEnd: Float, val bottomStripesStart: Float, val stripesLimit: Float,
    )
    private data class NeonStyle(val bgAlpha: Int, val strokeW: Float, val colA: Int, val colB: Int)
    private var neonPill: NeonPill? = null
    private var neonClock: FloatArray? = null          // clock icon: cx, cy, r (panel coordinates)
    private var neonFrame: Bitmap? = null
    private var neonFrameKey: Pair<NeonPill, NeonStyle>? = null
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

    private fun gap(unitPx: Float) = Span("  ", colDim, unitPx)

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
    private fun hdrText(): String = hdrLine(1f).joinToString("") { it.text }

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
        glyphs.clear(); tileRects.clear(); graphRect = null; neonPill = null; neonClock = null
        measurePaint.typeface = faceFor(size)
        val s = snap
        if (s == null) { contentW = 0f; contentH = 0f; return }
        when (size) {
            FusionSize.FULL -> buildFull(s)
            FusionSize.TILES -> buildTiles(s)
            FusionSize.PILL -> buildPill(s)
            FusionSize.MINIMAL -> buildMinimal(s)
            FusionSize.MEGA -> buildMega(s)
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

    /** A subtle, low-emphasis time-of-day tucked into the bottom-right of any size. Grows contentH slightly. */
    private fun addSubtleClock(pad: Float, centerX: Float? = null) {
        if (!showClockTime) return
        val px = sp(9.5f)
        val t = clockTimeString()
        val w = measure(t, px)
        val footerTop = contentH - pad            // reuse the bottom padding band as the footer line
        val baseline = footerTop - ascent(px)
        // Default: right-aligned footer. When [centerX] is given (the pill) the clock centres on it —
        // placed under the FPS / slightly left of the pill's centre — clamped inside the panel.
        val x = if (centerX != null) (centerX - w / 2f).coerceIn(pad, (contentW - pad - w).coerceAtLeast(pad))
                else (contentW - pad - w).coerceAtLeast(pad)
        glyphs.add(Glyph(x, baseline, t, blend(colDim), px))
        contentH = footerTop + lineH(px) + pad * 0.5f
        contentW = max(contentW, pad + w + pad)
    }

    private fun buildFull(s: HudMetrics.Snapshot) {
        val rowPx = sp(12f); val unitPx = rowPx * 0.62f
        val pad = sp(10f); val lineGap = sp(4f); val lvGap = sp(8f)
        val rows = ArrayList<HudRow>()

        if (showGpuModel && gpuNameText().isNotBlank())
            rows.add(HudRow(Span("GPU", colGpu, rowPx), gpuModelSpans(rowPx, colValue)))
        if (displayServer.isNotBlank())
            rows.add(HudRow(Span("DISP", colDisp, rowPx), listOf(Span(displayServer, colValue, rowPx))))
        if (hdrState != FusionHdr.NONE)
            rows.add(HudRow(Span("HDR", colHdr, rowPx), hdrValue(rowPx)))
        if (upscaler != null)
            rows.add(HudRow(Span("SCALE", colUps, rowPx), upscalerValue(rowPx)))
        if (showGPU) {
            val v = ArrayList<Span>()
            v += numUnit(s.gpuPercent?.toString(), "%", rowPx, unitPx)
            if (showGpuTemp) tempSpans(s.gpuTempC, HudMetrics.TempSensor.GPU, rowPx, unitPx)
                .let { if (it.isNotEmpty()) { v += gap(unitPx); v += it } }
            v += gap(unitPx); v += numUnit(s.gpuClockMhz?.toString(), "MHz", rowPx, unitPx)
            rows.add(HudRow(Span("GPU", colGpu, rowPx), v))
        }
        if (showCPU) {
            val v = ArrayList<Span>()
            v += numUnit(s.cpuPercent?.toString(), "%", rowPx, unitPx)
            if (showCpuTemp) tempSpans(s.cpuTempC, HudMetrics.TempSensor.CPU, rowPx, unitPx)
                .let { if (it.isNotEmpty()) { v += gap(unitPx); v += it } }
            v += gap(unitPx); v += numUnit(s.cpuClockMhz?.toString(), "MHz", rowPx, unitPx)
            rows.add(HudRow(Span("CPU", colCpu, rowPx), v))
        }
        if (showVram && s.vramText() != null)
            rows.add(HudRow(Span("VRAM", colVram, rowPx), valueUnit(s.vramText()!!, rowPx, unitPx)))
        if (showRAM) {
            val v = ArrayList<Span>()
            v += valueUnit(s.ramUsedText(), rowPx, unitPx)
            v += gap(unitPx); v += numUnit(s.ramPercent.roundToInt().toString(), "%", rowPx, unitPx)
            rows.add(HudRow(Span("RAM", colRam, rowPx), v))
        }
        if (showBattery || showPower || showBatteryTemp) {
            val v = ArrayList<Span>(); var any = false
            if (showBattery && s.battery.percent != null) { v += numUnit(s.battery.percent.toString(), "%", rowPx, unitPx); any = true }
            if (showBatteryTemp) tempSpans(s.battery.tempC, HudMetrics.TempSensor.BATTERY, rowPx, unitPx)
                .let { if (it.isNotEmpty()) { if (any) v += gap(unitPx); v += it; any = true } }
            if (showPower && s.battery.watts > 0f) { if (any) v += gap(unitPx); v += numUnit(fmt1(s.battery.watts), "W", rowPx, unitPx); any = true }
            if (any) rows.add(HudRow(Span("BAT", colBat, rowPx), v))
        }
        if (showFPS) {
            val v = ArrayList<Span>()
            v += numUnit(fpsText(fpsNow), "FPS", rowPx, unitPx)
            v += gap(unitPx); v += numUnit(fmt1(1000f / max(fpsNow, 1f)), "ms", rowPx, unitPx)
            // Short API/engine label ("DXVK"/"VKD3D"/"Zink", else "FPS") — a normal aligned row.
            rows.add(HudRow(Span(apiLabel(), colFps, rowPx), v))
            rows.add(HudRow(Span("AVG", colLo, rowPx), numUnit(fmt1(fpsAvg), "FPS", rowPx, unitPx)))
            rows.add(HudRow(Span("1%", colLo, rowPx), numUnit(lowText(lows.low1Fps), "FPS", rowPx, unitPx)))
            rows.add(HudRow(Span("0.1%", colLo, rowPx), numUnit(lowText(lows.low01Fps), "FPS", rowPx, unitPx)))
            if (showLow001)
                rows.add(HudRow(Span("0.01%", colLo, rowPx), numUnit(lowText(lows.low001Fps), "FPS", rowPx, unitPx)))
        }

        var labelCol = 0f
        for (r in rows) if (!r.inline) labelCol = max(labelCol, measure(r.label.text, rowPx))
        val h = lineH(rowPx); val asc = ascent(rowPx)
        var y = pad; var maxRight = pad
        for (r in rows) {
            val baseline = y - asc
            placeRun(pad, baseline, listOf(r.label))
            val valX = if (r.inline) pad + measure(r.label.text, rowPx) + lvGap
                       else pad + labelCol + lvGap
            val end = placeRun(valX, baseline, r.vals)
            maxRight = max(maxRight, end)
            y += h + lineGap
        }

        if (showFPS && showGraph) {
            // Frametime min/max line + green graph. "Frametime" is far wider than the short-label grid
            // column, so place the stat AFTER the ACTUAL label width (not labelCol) — otherwise the two
            // overlap and render as "Frametimemin:.. max:..".
            val ftPx = unitPx * 1.15f
            val baseline = y - asc
            placeRun(pad, baseline, listOf(Span("Frametime", colFps, ftPx)))
            val stat = "min:${fmt1(lows.minMs)} max:${fmt1(lows.maxMs)}"
            val statX = pad + max(labelCol, measure("Frametime", ftPx)) + lvGap
            val end = placeRun(statX, baseline, listOf(Span(stat, colDim, unitPx)))
            maxRight = max(maxRight, end)
            y += h + lineGap
            val gh = sp(22f)
            val right = max(maxRight, pad + sp(160f))
            graphRect = RectF(pad, y, right, y + gh)
            maxRight = max(maxRight, right)
            y += gh
        }

        contentW = maxRight + pad
        contentH = y + pad
        addSubtleClock(pad)
    }

    private fun buildTiles(s: HudMetrics.Snapshot) {
        val keyPx = sp(10f); val valPx = sp(18f); val subPx = sp(10f); val unitPx = sp(11f)
        val pad = sp(9f); val innerPad = sp(8f); val tileGap = sp(6f); val lineGap = sp(4f)

        class Tile(val key: String, val keyColor: Int, val value: List<Span>, val sub: String?, val wide: Boolean)
        val tiles = ArrayList<Tile>()

        if (showFPS) tiles.add(Tile("FPS", colFps, listOf(Span(fpsText(fpsNow), colValue, valPx)),
            "${fmt1(fpsAvg)} avg · ${lowText(lows.low1Fps) ?: "—"} 1%", false))
        if (showFPS) tiles.add(Tile("FRAME", colDim, numUnit(fmt1(1000f / max(fpsNow, 1f)), "ms", valPx, unitPx),
            "${fmt1(lows.minMs)} – ${fmt1(lows.maxMs)}", false))
        if (showGPU) tiles.add(Tile("GPU", colGpu, numUnit(s.gpuPercent?.toString(), "%", valPx, unitPx),
            if (showGpuTemp && s.gpuTempC != null) "${s.gpuTempC}°C"
            else s.gpuClockMhz?.let { "${it}MHz" }, false))
        if (showCPU) tiles.add(Tile("CPU", colCpu, numUnit(s.cpuPercent?.toString(), "%", valPx, unitPx),
            listOfNotNull(if (showCpuTemp) s.cpuTempC?.let { "${it}°C" } else null,
                s.cpuClockMhz?.toString()).joinToString(" · ").ifBlank { null }, false))
        if (showVram && s.vramText() != null) tiles.add(Tile("VRAM", colVram, valueUnit(s.vramText()!!, valPx, unitPx), null, false))
        if (showRAM) tiles.add(Tile("RAM", colRam, numUnit(s.ramPercent.roundToInt().toString(), "%", valPx, unitPx),
            "${s.ramUsedText()} / ${s.ramTotalText()}", false))
        // API/engine tile — short translator name (DXVK/VKD3D/Zink) with the DX version on the sub-line;
        // a normal half-width tile that naturally fills the empty slot beside RAM. Gated by "Engine".
        if (showEngine && engineLabel.isNotBlank())
            tiles.add(Tile("API", colFps, listOf(Span(engineLabel, colValue, valPx)),
                dxVersion().ifBlank { null }, false))
        if (displayServer.isNotBlank())
            tiles.add(Tile("DISPLAY", colDisp, listOf(Span(displayServer, colValue, valPx)),
                if (hdrState != FusionHdr.NONE) hdrText() else null, false))
        if (showGpuModel && gpuNameText().isNotBlank())
            tiles.add(Tile("GPU", colGpu, gpuModelSpans(valPx, colValue), null, true))
        upscaler?.let { st ->
            tiles.add(Tile("UPSCALER", colUps, listOf(Span(st.engineLabel, colValue, valPx)), upscalerSub(), true))
        }
        if (showBattery || showPower || showBatteryTemp) {
            val parts = ArrayList<Span>(); var any = false
            if (showBattery && s.battery.percent != null) { parts += numUnit(s.battery.percent.toString(), "%", valPx, unitPx); any = true }
            if (showBatteryTemp && s.battery.tempC != null) { if (any) parts += gap(unitPx); parts += Span(" · ", colDim, subPx); parts += tempSpans(s.battery.tempC, HudMetrics.TempSensor.BATTERY, valPx, unitPx); any = true }
            if (showPower && s.battery.watts > 0f) { if (any) parts += Span(" · ", colDim, subPx); parts += numUnit(fmt1(s.battery.watts), "W", valPx, unitPx); any = true }
            if (any) tiles.add(Tile("BAT", colBat, parts, null, true))
        }
        if (tiles.isEmpty()) { contentW = 0f; contentH = 0f; return }

        val keyH = lineH(keyPx); val valH = lineH(valPx); val subH = lineH(subPx)
        fun tileW(t: Tile) = max(max(measure(t.key, keyPx), runWidth(t.value)),
            t.sub?.let { measure(it, subPx) } ?: 0f) + innerPad * 2
        var normalW = 0f
        for (t in tiles) if (!t.wide) normalW = max(normalW, tileW(t))
        if (normalW == 0f) for (t in tiles) normalW = max(normalW, tileW(t) / 2f)
        val tileH = innerPad * 2 + keyH + lineGap + valH + lineGap + subH // uniform (room for a sub line)
        val fullW = normalW * 2 + tileGap

        var x = pad; var y = pad; var col = 0
        fun place(t: Tile, tx: Float, ty: Float, tw: Float) {
            tileRects.add(RectF(tx, ty, tx + tw, ty + tileH))
            var by = ty + innerPad - ascent(keyPx)
            placeRun(tx + innerPad, by, listOf(Span(t.key, t.keyColor, keyPx)))
            by = ty + innerPad + keyH + lineGap - ascent(valPx)
            placeRun(tx + innerPad, by, t.value)
            if (t.sub != null) {
                by = ty + innerPad + keyH + lineGap + valH + lineGap - ascent(subPx)
                placeRun(tx + innerPad, by, listOf(Span(t.sub, colDim, subPx)))
            }
        }
        for (t in tiles) {
            if (t.wide) {
                if (col != 0) { y += tileH + tileGap; col = 0; x = pad }
                place(t, pad, y, fullW)
                y += tileH + tileGap; col = 0; x = pad
            } else {
                place(t, x, y, normalW)
                col++; x += normalW + tileGap
                if (col == 2) { col = 0; x = pad; y += tileH + tileGap }
            }
        }
        if (col != 0) y += tileH + tileGap
        contentW = pad + fullW + pad
        contentH = y + (pad - tileGap)
        addSubtleClock(pad)
    }

    // ---- Pill: neon panel (user mockup 2026-12-15) ----------------------------------------------
    // Left: API caption, big FPS, clock with an icon. Right, past a divider: GPU name · watts over a
    // thin line, then GPU / CPU / BAT as aligned columns (name, %, ·, temperature), then display
    // server · frame time, the optional HDR line and the upscaler's two lines.
    // Row order (user, 2026-12-15): GPU name · watts / GPU % · GPU temp / CPU % · CPU temp /
    // battery % · battery temp / display server · frame time. RAM stays in the other sizes. GPU and
    // battery temperature show here unless switched off (showGpuTempPill / showBatteryTempPill).
    private class PillCell(val label: Span, val value: Span?, val temp: List<Span>)

    private fun neonStyle(): NeonStyle {
        val strokeW = if (outlineIntensity > 0f) sp(1.1f) + outlineIntensity * sp(1.6f) else 0f
        // "Outline color: accent" = the neon cyan of the mockup, fading to green along the bottom;
        // "grey" = a plain grey frame, as for the other sizes.
        val a = if (outlineFollowAccent) NEON_A else Color.rgb(200, 200, 200)
        val b = if (outlineFollowAccent) NEON_B else Color.rgb(165, 165, 165)
        return NeonStyle((bgOpacity.coerceIn(0f, 1f) * 255f).roundToInt(), strokeW, blend(a), blend(b))
    }

    /** Pill temperatures: the unit takes the number's colour, slightly smaller (as in the mockup). */
    private fun pillTemp(c: Int?, sensor: HudMetrics.TempSensor, px: Float, unitPx: Float): List<Span> {
        val t = tempSpans(c, sensor, px, unitPx)
        return if (t.size == 2) listOf(t[0], Span(t[1].text, t[0].color, t[1].sizePx)) else t
    }

    private fun buildPill(s: HudMetrics.Snapshot) {
        val bigPx = sp(36f); val bigUnitPx = bigPx * 0.36f; val stkPx = sp(11.5f)
        val tempUnitPx = stkPx * 0.7f
        val padX = sp(14f); val padY = sp(11f)
        val colGap = sp(13f); val rowGap = sp(3.5f); val cellGap = sp(6f); val lineGapL = sp(7f)
        val underGap = sp(4f)
        val stkH = lineH(stkPx); val stkAsc = ascent(stkPx)
        val style = neonStyle()

        // ---- left column: API caption / big FPS / clock ----
        val generating = differs(fpsNow)
        val fpsPx = if (generating) bigPx * 0.55f else bigPx
        val unitPx = if (generating) bigUnitPx * 0.8f else bigUnitPx
        val fpsStr = fpsText(fpsNow)
        val fpsUnit = Span(" fps", colDim, unitPx)
        // A floor under the number's width so the panel does not twitch as the FPS goes 9 -> 10 -> 9.
        val fpsFloor = if (generating) 0f else measure(if (fpsDecimal) "88.8" else "88", fpsPx)
        val fpsW = max(measure(fpsStr, fpsPx) + measure(fpsUnit.text, unitPx), fpsFloor + measure(fpsUnit.text, unitPx))
        val apiStr = apiLabel(); val hasApi = apiStr != "FPS"
        val clockStr = if (showClockTime) clockTimeString() else null
        val iconR = stkPx * 0.4f; val iconGap = sp(5f)
        val clockW = if (clockStr != null) 2f * iconR + iconGap + measure(clockStr, stkPx) else 0f
        val capStk = capH(stkPx); val capBig = capH(fpsPx)
        var leftH = capBig
        if (hasApi) leftH += capStk + lineGapL
        if (clockStr != null) leftH += lineGapL + capStk
        val leftW = max(max(if (hasApi) measure(apiStr, stkPx) else 0f, fpsW), clockW)

        // ---- right column ----
        val wattsSpan = if (showPower && s.battery.watts > 0f) Span("${fmt1(s.battery.watts)}W", colValue, stkPx) else null
        val header: List<Span>? = ArrayList<Span>().apply {
            if (showGpuModel && gpuNameText().isNotBlank()) addAll(gpuModelSpans(stkPx, colValue, compact = true))
            if (wattsSpan != null) { if (isNotEmpty()) add(Span(" · ", colDim, stkPx)); add(wattsSpan) }
        }.takeIf { it.isNotEmpty() }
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
            // No frames coming in: a dash, not "1000.0ms".
            if (fpsNow > 0f) { add(Span(fmt1(1000f / fpsNow), colValue, stkPx)); add(Span("ms", colValue, stkPx * 0.8f)) }
            else { add(Span("—", colDim, stkPx)); add(Span(" ms", colDim, stkPx * 0.8f)) }
            if (showVram && s.vramText() != null) { add(Span(" · ", colDim, stkPx)); add(Span("${s.vramText()} vram", colDim, stkPx)) }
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
        val headerW = header?.let { runWidth(it) } ?: 0f
        // A GPU name much wider than the stats (a Wayland spoof such as "Radeon RX 6800/6800 XT /
        // 6900 XT spoof") would stretch the panel around empty space: it gets a line across the top.
        val nameOnTop = header != null && headerW > statsW * 1.25f
        val headerInColumn = header != null && !nameOnTop
        val rightW = if (headerInColumn) max(statsW, headerW) else statsW
        val rows = grid.size + tail.size + (if (headerInColumn) 1 else 0)
        var rightH = rows * stkH + (rows - 1).coerceAtLeast(0) * rowGap
        if (headerInColumn) rightH += underGap
        val topLineH = if (nameOnTop) stkH + underGap + rowGap else 0f

        val innerH = max(leftH, rightH)
        val h = padY + topLineH + innerH + padY
        val chamfer = min(h * 0.2f, sp(24f))
        val leftX = padX
        val dividerX = leftX + leftW + colGap
        val rightX = dividerX + colGap
        var w = rightX + rightW + padX
        if (nameOnTop) w = max(w, padX + headerW + padX)

        // ---- place the left column ----
        var y = padY + topLineH + (innerH - leftH) / 2f
        if (hasApi) { y += capStk; placeRun(leftX, y, listOf(Span(apiStr, colFps, stkPx))); y += lineGapL }
        y += capBig
        val afterNum = placeRun(leftX, y, listOf(Span(fpsStr, colValue, fpsPx)))
        placeRun(afterNum, y, listOf(fpsUnit))
        var clock: FloatArray? = null
        if (clockStr != null) {
            y += lineGapL + capStk
            clock = floatArrayOf(leftX + iconR, y - capStk / 2f, iconR)
            placeRun(leftX + 2f * iconR + iconGap, y, listOf(Span(clockStr, colValue, stkPx)))
        }

        // ---- place the right column ----
        var under = floatArrayOf(0f, 0f, 0f)
        if (nameOnTop && header != null) {
            placeRun(padX, padY - stkAsc, header)
            under = floatArrayOf(padX, w - padX, padY + stkH + underGap * 0.5f)
        }
        var ry = padY + topLineH + (innerH - rightH) / 2f
        if (headerInColumn && header != null) {
            placeRun(rightX, ry - stkAsc, header)
            under = floatArrayOf(rightX, rightX + headerW, ry + stkH + underGap * 0.5f)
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

        // ---- keep every glyph (and the clock icon) clear of the cut corners and the inner line ----
        val innerInset = style.strokeW + sp(3f)
        val gap = sp(2.5f)
        fun need(top: Float, bottom: Float): Float {
            val d = min(top, h - bottom)
            return max(innerInset + gap, chamfer + (innerInset + gap) * 1.4142f - d)
        }
        val boxes = ArrayList<FloatArray>()   // left, top, right, bottom
        for (g in glyphs) {
            measurePaint.textSize = g.sizePx
            measurePaint.getTextBounds(g.text, 0, g.text.length, inkRect)
            if (inkRect.isEmpty) continue
            boxes += floatArrayOf(g.x + inkRect.left, g.baseline + inkRect.top, g.x + inkRect.right, g.baseline + inkRect.bottom)
        }
        clock?.let { boxes += floatArrayOf(it[0] - it[2], it[1] - it[2], it[0] + it[2], it[1] + it[2]) }
        var shift = 0f
        for (b in boxes) shift = max(shift, need(b[1], b[3]) - b[0])
        for (b in boxes) w = max(w, b[2] + shift + need(b[1], b[3]))
        if (shift > 0f) {
            val moved = glyphs.map { Glyph(it.x + shift, it.baseline, it.text, it.color, it.sizePx) }
            glyphs.clear(); glyphs.addAll(moved)
            clock?.let { it[0] += shift }
            under[0] += shift; under[1] += shift
        }
        if (nameOnTop) under[1] = w - padX   // the top line runs the full (final) width

        val inset = sp(7f)
        val divX = dividerX + shift
        neonPill = NeonPill(
            inset = inset, w = w, h = h, chamfer = chamfer,
            dividerX = divX, dividerTop = topLineH + padY * 0.6f, dividerBottom = h - padY * 0.6f,
            underX0 = under[0], underX1 = under[1], underY = under[2],
            topStripesEnd = divX - sp(8f), bottomStripesStart = chamfer + sp(10f), stripesLimit = divX - sp(6f),
        )
        neonClock = clock
        contentW = w + 2f * inset
        contentH = h + 2f * inset
    }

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

    private fun renderNeonFrame(np: NeonPill, st: NeonStyle): Bitmap {
        val bmp = Bitmap.createBitmap(
            kotlin.math.ceil(np.w + 2f * np.inset).toInt().coerceAtLeast(1),
            kotlin.math.ceil(np.h + 2f * np.inset).toInt().coerceAtLeast(1),
            Bitmap.Config.ARGB_8888)
        val c = Canvas(bmp)
        c.translate(np.inset, np.inset)
        val w = np.w; val h = np.h; val ch = np.chamfer
        val outer = octagon(0f, 0f, w, h, ch)
        val p = Paint(Paint.ANTI_ALIAS_FLAG)

        // background, with a faint tint of the neon colour at the top
        p.style = Paint.Style.FILL
        p.color = Color.argb(st.bgAlpha, 3, 8, 12)
        c.drawPath(outer, p)
        if (st.bgAlpha > 0) {
            p.shader = LinearGradient(0f, 0f, 0f, h * 0.6f,
                Color.argb(st.bgAlpha * 22 / 255, Color.red(st.colA), Color.green(st.colA), Color.blue(st.colA)),
                Color.TRANSPARENT, Shader.TileMode.CLAMP)
            c.drawPath(outer, p)
            p.shader = null
        }

        // line under the GPU name, fading out to the right
        if (np.underX1 > np.underX0) {
            p.style = Paint.Style.STROKE; p.strokeWidth = max(1f, sp(0.9f))
            p.shader = LinearGradient(np.underX0, 0f, np.underX1, 0f,
                Color.argb(150, 225, 236, 245), Color.argb(0, 225, 236, 245), Shader.TileMode.CLAMP)
            c.drawLine(np.underX0, np.underY, np.underX1, np.underY, p)
            p.shader = null
        }

        // divider between the FPS side and the stats
        p.style = Paint.Style.STROKE; p.strokeWidth = max(1f, sp(1f))
        p.color = if (st.strokeW > 0f) Color.argb(95, Color.red(st.colA), Color.green(st.colA), Color.blue(st.colA))
                  else Color.argb(70, 200, 200, 200)
        c.drawLine(np.dividerX, np.dividerTop, np.dividerX, np.dividerBottom, p)

        if (st.strokeW <= 0f) return bmp   // outline slider at 0: no frame, no glow

        val shader = LinearGradient(0f, 0f, w * 0.35f, h,
            intArrayOf(st.colA, st.colA, st.colB), floatArrayOf(0f, 0.55f, 1f), Shader.TileMode.CLAMP)
        val stripes = Path()
        val sw = stripesWidth()
        val topStart = np.topStripesEnd - sw
        if (topStart >= ch + sp(4f)) addStripes(stripes, topStart, 0f, top = true)
        if (np.bottomStripesStart + sw <= np.stripesLimit) addStripes(stripes, np.bottomStripesStart, h, top = false)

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
        // thin inner line
        val ii = st.strokeW + sp(3f)
        val innerLine = Paint(line).apply { strokeWidth = max(1f, st.strokeW * 0.45f); alpha = 120 }
        c.drawPath(octagon(ii, ii, w - ii, h - ii, max(0f, ch - ii * 0.5858f)), innerLine)
        // stripes
        c.drawPath(stripes, Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL; this.shader = shader })
        return bmp
    }

    private fun drawNeonPill(canvas: Canvas, np: NeonPill) {
        val st = neonStyle()
        val key = Pair(np, st)
        val frame = neonFrame?.takeIf { neonFrameKey == key }
            ?: renderNeonFrame(np, st).also { neonFrame = it; neonFrameKey = key }
        canvas.drawBitmap(frame, 0f, 0f, null)
        canvas.save()
        canvas.translate(np.inset, np.inset)
        for (g in glyphs) {
            drawPaint.textSize = g.sizePx
            drawPaint.color = g.color
            canvas.drawText(g.text, g.x, g.baseline, drawPaint)
        }
        neonClock?.let { ck ->
            val cx = ck[0]; val cy = ck[1]; val r = ck[2]
            iconPaint.strokeWidth = max(1f, r * 0.22f)
            iconPaint.color = blend(colValue)
            canvas.drawCircle(cx, cy, r - iconPaint.strokeWidth / 2f, iconPaint)
            canvas.drawLine(cx, cy, cx, cy - r * 0.55f, iconPaint)
            canvas.drawLine(cx, cy, cx + r * 0.42f, cy, iconPaint)
        }
        canvas.restore()
    }

    private fun buildMinimal(s: HudMetrics.Snapshot) {
        val bigPx = sp(34f); val bigUnitPx = bigPx * 0.32f; val subPx = sp(11.5f)
        val pad = sp(10f); val lineGap = sp(6f)

        // Same reasoning as the pill: 34sp is sized for one number, not two.
        val minGenerating = differs(fpsNow)
        val big = listOf(
            Span(fpsText(fpsNow), colValue, if (minGenerating) bigPx * 0.55f else bigPx),
            Span("fps", colDim, if (minGenerating) bigUnitPx * 0.8f else bigUnitPx))
        val sub = ArrayList<Span>()
        sub += Span("1% ", colDim, subPx); sub += Span(lowText(lows.low1Fps) ?: "—", colFps, subPx)
        sub += Span("  ·  0.1% ", colDim, subPx); sub += Span(lowText(lows.low01Fps) ?: "—", colFps, subPx)
        if (showLow001) {
            sub += Span("  ·  0.01% ", colDim, subPx); sub += Span(lowText(lows.low001Fps) ?: "—", colFps, subPx)
        }
        val bigW = runWidth(big); val bigH = lineH(bigPx)
        val subW = runWidth(sub); val subH = lineH(subPx)
        val gw = sp(120f); val gh = sp(22f)
        val inner = max(max(bigW, subW), if (showGraph) gw else 0f)
        contentW = inner + pad * 2
        var y = pad
        // big (centered)
        placeRun(pad + (inner - bigW) / 2f, y - ascent(bigPx), big)
        y += bigH + lineGap
        // sub (centered)
        placeRun(pad + (inner - subW) / 2f, y - ascent(subPx), sub)
        y += subH + lineGap
        // graph (centered) — toggled by the FPS-graph chip
        if (showGraph) {
            graphRect = RectF(pad + (inner - gw) / 2f, y, pad + (inner - gw) / 2f + gw, y + gh)
            y += gh
        }
        contentH = y + pad
        // Small API/engine label (DXVK/VKD3D/Zink), bottom-LEFT, near the graph — balances the subtle
        // clock on the bottom-right (both share the same footer line). Gated by the "Engine" chip. Placed
        // BEFORE addSubtleClock so both read the same footerTop (= contentH - pad).
        val footerLabel = listOf(if (showEngine) engineLabel else "", displayServer)
            .filter { it.isNotBlank() }.joinToString(" · ")
        if (footerLabel.isNotBlank()) {
            val apiPx = sp(9.5f)
            val footerTop = contentH - pad
            glyphs.add(Glyph(pad, footerTop - ascent(apiPx), footerLabel, blend(colDim), apiPx))
            val apiW = measure(footerLabel, apiPx)
            val clockW = if (showClockTime) measure(clockTimeString(), apiPx) else 0f
            contentW = max(contentW, pad + apiW + sp(12f) + clockW + pad)
            // The clock (when shown) grows contentH for the footer line; when it's hidden, do it here.
            if (!showClockTime) contentH = footerTop + lineH(apiPx) + pad * 0.5f
        }
        addSubtleClock(pad)
        // Wayland HDR state on its own line under the footer (engine · display server), HDR sessions only.
        if (hdrState != FusionHdr.NONE) {
            val px = sp(9.5f)
            val line = hdrLine(px)
            val top = contentH - pad * 0.5f + sp(1f)
            val end = placeRun(pad, top - ascent(px), line)
            contentH = top + lineH(px) + pad * 0.5f
            contentW = max(contentW, end + pad)
        }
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

    private fun buildMega(s: HudMetrics.Snapshot) {
        val rowPx = sp(11.5f); val unitPx = rowPx * 0.62f; val bandPx = sp(9.5f)
        val pad = sp(10f); val lineGap = sp(3.5f); val lvGap = sp(7f); val gutter = sp(16f)

        // ---- LEFT column: GPU, aggregate CPU, then per-core rows ----
        val left = ArrayList<HudRow>()
        if (showGpuModel && gpuNameText().isNotBlank())
            left.add(HudRow(Span("GPU", colGpu, rowPx), gpuModelSpans(rowPx, colValue)))
        if (showGPU) {
            val v = ArrayList<Span>()
            v += numUnit(s.gpuPercent?.toString(), "%", rowPx, unitPx)
            if (showGpuTemp) tempSpans(s.gpuTempC, HudMetrics.TempSensor.GPU, rowPx, unitPx)
                .let { if (it.isNotEmpty()) { v += gap(unitPx); v += it } }
            v += gap(unitPx); v += numUnit(s.gpuClockMhz?.toString(), "MHz", rowPx, unitPx)
            left.add(HudRow(Span("GPU", colGpu, rowPx), v))
        }
        if (showCPU) {
            val v = ArrayList<Span>()
            v += numUnit(s.cpuPercent?.toString(), "%", rowPx, unitPx)
            if (showCpuTemp) tempSpans(s.cpuTempC, HudMetrics.TempSensor.CPU, rowPx, unitPx)
                .let { if (it.isNotEmpty()) { v += gap(unitPx); v += it } }
            v += gap(unitPx); v += numUnit(s.cpuClockMhz?.toString(), "MHz", rowPx, unitPx)
            left.add(HudRow(Span("CPU", colCpu, rowPx), v))
        }
        if (showPerCore) {
            val pct = s.perCorePercent; val clk = s.perCoreClockMhz
            val n = max(pct.size, clk.size)
            for (i in 0 until n) {
                val v = ArrayList<Span>()
                v += numUnit(if (i < pct.size && pct[i] >= 0) pct[i].toString() else null, "%", rowPx, unitPx)
                v += gap(unitPx)
                v += numUnit(if (i < clk.size && clk[i] > 0) clk[i].toString() else null, "MHz", rowPx, unitPx)
                // Not one of the game's cores (core pick / Prefer big cores): same row, greyed out.
                val off = gameCoreMask != 0 && (gameCoreMask shr i) and 1 == 0
                if (off) left.add(HudRow(Span("C$i", colOff, rowPx), v.map { Span(it.text, colOff, it.sizePx) }))
                else left.add(HudRow(Span("C$i", colCpu, rowPx), v))
            }
        }

        // ---- RIGHT column: VRAM, RAM, SWP, NET, BAT, engine, lows ----
        val right = ArrayList<HudRow>()
        if (showVram && s.vramText() != null)
            right.add(HudRow(Span("VRAM", colVram, rowPx), valueUnit(s.vramText()!!, rowPx, unitPx)))
        if (showRAM) {
            val v = ArrayList<Span>()
            v += valueUnit(s.ramUsedText(), rowPx, unitPx)
            v += Span("/", colDim, unitPx); v += valueUnit(s.ramTotalText(), rowPx, unitPx)
            v += gap(unitPx); v += numUnit(s.ramPercent.roundToInt().toString(), "%", rowPx, unitPx)
            right.add(HudRow(Span("RAM", colRam, rowPx), v))
        }
        if (showSwap && s.swapUsedText() != null) {
            val v = ArrayList<Span>()
            v += valueUnit(s.swapUsedText()!!, rowPx, unitPx)
            s.swapTotalText()?.let { v += Span("/", colDim, unitPx); v += valueUnit(it, rowPx, unitPx) }
            right.add(HudRow(Span("SWP", colRam, rowPx), v))
        }
        if (showNet && s.netDownBps != null) {
            val d = (s.netDownBps ?: 0L) / 1024L
            val u = (s.netUpBps ?: 0L) / 1024L
            val v = ArrayList<Span>()
            v += Span("↓", colDim, unitPx); v += Span(d.toString(), colValue, rowPx)
            v += Span(" ↑", colDim, unitPx); v += Span(u.toString(), colValue, rowPx)
            v += Span("KB/s", colDim, unitPx)
            right.add(HudRow(Span("NET", colFps, rowPx), v))
        }
        if (showBattery || showPower || showBatteryTemp) {
            val v = ArrayList<Span>(); var any = false
            if (showBattery && s.battery.percent != null) { v += numUnit(s.battery.percent.toString(), "%", rowPx, unitPx); any = true }
            if (showBatteryTemp) tempSpans(s.battery.tempC, HudMetrics.TempSensor.BATTERY, rowPx, unitPx)
                .let { if (it.isNotEmpty()) { if (any) v += gap(unitPx); v += it; any = true } }
            if (showPower && s.battery.watts > 0f) { if (any) v += gap(unitPx); v += numUnit(fmt1(s.battery.watts), "W", rowPx, unitPx); any = true }
            if (any) right.add(HudRow(Span("BAT", colBat, rowPx), v))
        }
        if (showFPS) {
            val v = ArrayList<Span>()
            v += numUnit(fpsText(fpsNow), "FPS", rowPx, unitPx)
            v += gap(unitPx); v += numUnit(fmt1(1000f / max(fpsNow, 1f)), "ms", rowPx, unitPx)
            // FPS/engine row: just the short API label. The DX version moved to the stack lines
            // below the frametime graph (see below), so this row stays compact.
            right.add(HudRow(Span(apiLabel(), colFps, rowPx), v))
            right.add(HudRow(Span("AVG", colLo, rowPx), numUnit(fmt1(fpsAvg), "FPS", rowPx, unitPx)))
            right.add(HudRow(Span("1%", colLo, rowPx), numUnit(lowText(lows.low1Fps), "FPS", rowPx, unitPx)))
            right.add(HudRow(Span("0.1%", colLo, rowPx), numUnit(lowText(lows.low01Fps), "FPS", rowPx, unitPx)))
            if (showLow001)
                right.add(HudRow(Span("0.01%", colLo, rowPx), numUnit(lowText(lows.low001Fps), "FPS", rowPx, unitPx)))
        }

        // ---- Two columns side by side (each reflows independently) ----
        val (leftBottom, leftRight) = layoutColumn(left, pad, pad, rowPx, lineGap, lvGap)
        val rightX = (if (left.isEmpty()) pad else leftRight + gutter)
        val (rightBottom, rightRight) = layoutColumn(right, rightX, pad, rowPx, lineGap, lvGap)
        var y = max(leftBottom, rightBottom)
        var maxRight = max(leftRight, rightRight)

        // ---- Bottom band spanning both columns: res · Proton · elapsed ----
        // (The graphics wrapper moved to the FPS-row label above, so it's no longer in this band.)
        val band = ArrayList<List<Span>>()
        if (showResolution) band.add(listOf(Span("RES ", colDim, bandPx), Span(resolutionString(), colValue, bandPx)))
        if (displayServer.isNotBlank()) band.add(listOf(Span("DISP ", colDim, bandPx), Span(displayServer, colDisp, bandPx)))
        if (hdrState != FusionHdr.NONE) band.add(listOf(Span("HDR ", colDim, bandPx)) + hdrValue(bandPx))
        if (upscaler != null) band.add(listOf(Span("SCALE ", colDim, bandPx)) + upscalerValue(bandPx, compact = true))
        if (showProton && wineVersion.isNotBlank()) band.add(listOf(Span(wineVersion, colVram, bandPx)))
        if (showSession) band.add(listOf(Span("elapsed ", colDim, bandPx), Span(elapsedString(), colValue, bandPx)))
        if (band.isNotEmpty()) {
            y += sp(4f)
            val (bBottom, bRight) = layoutWrap(band, pad, y, max(maxRight - pad, sp(180f)), bandPx, lineGap)
            y = bBottom; maxRight = max(maxRight, bRight)
        }

        // ---- Full-width frametime graph ----
        if (showGraph) {
            y += sp(3f)
            val gh = sp(22f)
            val gr = max(maxRight, pad + sp(220f))
            graphRect = RectF(pad, y, gr, y + gh)
            maxRight = max(maxRight, gr)
            y += gh
        }

        // ---- Stack-layer lines BELOW the frametime graph, subtle (same size/style as the bottom
        // band): the DX-wrapper version first (e.g. "DXVK 2.4.1-…", gated by "DX ver"), then the
        // graphics wrapper beneath it (e.g. "Original", gated by "Wrapper"). ----
        val dxLine = dxVersionLabeled()
        val hasDx = showDxVer && dxLine.isNotBlank()
        if (hasDx) {
            y += sp(4f)
            maxRight = max(maxRight, placeRun(pad, y - ascent(bandPx), listOf(Span(dxLine, colDim, bandPx))))
            y += lineH(bandPx)
        }
        if (showWrapper && graphicsWrapper.isNotBlank()) {
            y += if (hasDx) sp(1f) else sp(4f)
            maxRight = max(maxRight, placeRun(pad, y - ascent(bandPx), listOf(Span(graphicsWrapper, colDim, bandPx))))
            y += lineH(bandPx)
        }

        contentW = maxRight + pad
        contentH = y + pad
        addSubtleClock(pad)   // subtle time-of-day, consistent with the other sizes
    }

    // ---- Measure / draw ---------------------------------------------------
    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        setMeasuredDimension(
            resolveSize(contentW.roundToInt(), widthMeasureSpec),
            resolveSize(contentH.roundToInt(), heightMeasureSpec),
        )
    }

    override fun onDraw(canvas: Canvas) {
        if (contentW <= 0f || contentH <= 0f) { lockController.drawBadge(canvas); return }

        drawPaint.typeface = faceFor(size)
        neonPill?.let { drawNeonPill(canvas, it); lockController.drawBadge(canvas); return }

        val radius = sp(8f)
        bgPaint.color = Color.argb((bgOpacity.coerceIn(0f, 1f) * 255f).roundToInt(), 0, 0, 0)
        canvas.drawRoundRect(0f, 0f, width.toFloat(), height.toFloat(), radius, radius, bgPaint)

        // Outline follows the settings for every size: width from the outline slider (0 = none),
        // colour = accent or grey per the "Outline color" toggle. (The Pill draws its own neon frame.)
        val strokeW = if (outlineIntensity > 0f) outlineIntensity * sp(3.5f) else 0f
        if (strokeW > 0f) {
            strokePaint.strokeWidth = strokeW
            strokePaint.color = if (outlineFollowAccent) AppThemeState.getCurrentAccentArgb()
                                else Color.rgb(200, 200, 200)
            val h = strokeW / 2f
            canvas.drawRoundRect(h, h, width - h, height - h, radius, radius, strokePaint)
        }

        // Tile backings
        if (tileRects.isNotEmpty()) {
            tilePaint.color = Color.argb((14 * bgOpacity).roundToInt().coerceIn(8, 40), 255, 255, 255)
            val tr = sp(6f)
            for (rect in tileRects) canvas.drawRoundRect(rect, tr, tr, tilePaint)
        }

        // Text
        for (g in glyphs) {
            drawPaint.textSize = g.sizePx
            drawPaint.color = g.color
            canvas.drawText(g.text, g.x, g.baseline, drawPaint)
        }

        // Frametime graph
        graphRect?.let { drawGraph(canvas, it) }

        lockController.drawBadge(canvas)
    }

    private fun drawGraph(canvas: Canvas, rect: RectF) {
        val values = graphSamples.toList().filter { it.isFinite() }
        if (values.size < 2) return
        var peak = 1f
        for (v in values) peak = max(peak, v)
        graphPaint.strokeWidth = sp(1.6f)
        graphPaint.color = blend(colGraph)
        val step = rect.width() / (values.size - 1)
        val path = Path()
        for (i in values.indices) {
            val px = rect.left + i * step
            val py = rect.bottom - (values[i] / peak).coerceIn(0f, 1f) * rect.height()
            if (i == 0) path.moveTo(px, py) else path.lineTo(px, py)
        }
        canvas.drawPath(path, graphPaint)
    }

    override fun onTouchEvent(event: MotionEvent): Boolean = lockController.onTouchEvent(event)

    private companion object {
        const val GRAPH_CAP = 60
        // Pill neon frame colours (user mockup 2026-12-15): cyan, fading to green along the bottom.
        private val NEON_A = 0xFF23D9FF.toInt()
        private val NEON_B = 0xFF2BF5A8.toInt()

        fun parseIntOr(s: String?, d: Int): Int = try { s?.trim()?.toInt() ?: d } catch (e: Exception) { d }

        fun parseOutline(v: String?): Int = when (v?.trim()?.lowercase(Locale.US)) {
            null -> 40; "off" -> 0; "soft" -> 40; "strong" -> 70
            else -> v.trim().toIntOrNull()?.coerceIn(0, 100) ?: 40
        }
    }
}
