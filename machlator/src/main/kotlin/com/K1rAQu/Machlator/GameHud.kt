package com.K1rAQu.Machlator

import android.content.Context
import android.text.SpannableStringBuilder
import android.text.Spanned
import android.text.TextUtils
import android.text.style.ForegroundColorSpan
import android.view.Gravity
import android.view.View
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView

/**
 * The HUD over the game: one small card in the app's look (dark glass, a hairline, the system sans with digits of
 * equal width so the numbers do not jump) instead of rows of coloured monospaced text on the picture.
 *
 * Modes (LiveSettings.HUD_*): off; compact: frames per second and the frame time; detailed: also the load of the
 * CPU, the GPU and the memory, the temperatures, the pipeline compiler and, when they apply, FSR 4 and the PC a game
 * is played from. The card stands in one of six places and has its own opacity and size (LiveSettings.hud*). It
 * never takes a touch: it lies under the controls.
 *
 * Colour means state only: a number is plain until it is a warning (amber: hot, FSR 4 fell back) or a failure (red:
 * about to throttle, shaders stubbed after GPU faults). GameActivity fills the rows; two of them show in every mode,
 * the HUD switched off included: the stub-shader warning and a message of the app itself (quitting, the exit code).
 */
class GameHud(private val ctx: Context) {
    private val density = ctx.resources.displayMetrics.density
    private fun dp(v: Float): Int = (v * density).toInt()

    private val sizes = HashMap<TextView, Float>()

    private fun row(size: Float, color: Int, bold: Boolean = false, mono: Boolean = false): TextView = TextView(ctx).apply {
        setTextColor(color)
        textSize = size
        typeface = if (mono) Ui.MONO else if (bold) Ui.MEDIUM else Ui.REGULAR
        if (!mono) fontFeatureSettings = "tnum"
        // A soft shadow keeps the text readable when the card itself is made nearly transparent.
        setShadowLayer(3f, 0f, 1f, 0xB0000000.toInt())
        maxLines = 1
        isSingleLine = true
        ellipsize = TextUtils.TruncateAt.END
        sizes[this] = size
    }

    /** Frames per second and the frame time: the one row of the compact mode. */
    val fps: TextView = row(15f, Ui.TEXT, bold = true)
    /** The app's own word (quitting, the exit code, a PC that is no longer paired): shown in every mode. */
    val message: TextView = row(13f, Ui.TEXT).apply { visibility = View.GONE }
    /** Shaders stubbed after GPU faults: shown in every mode. */
    val warning: TextView = row(12f, Ui.DANGER).apply { visibility = View.GONE }
    val load: TextView = row(12f, Ui.MUTED)
    val temps: TextView = row(12f, Ui.MUTED)
    val pipe: TextView = row(11f, Ui.MUTED)
    val pipe2: TextView = row(11f, Ui.MUTED).apply { visibility = View.GONE }
    val fsr4: TextView = row(11f, Ui.MUTED).apply { visibility = View.GONE }
    val net: TextView = row(11f, Ui.MUTED).apply { visibility = View.GONE }
    /** The last lines of the runtime log (the shader warm-up run, which has no picture to show). */
    val log: List<TextView> = List(LOG_ROWS) { row(10.5f, Ui.MUTED, mono = true) }

    val root: LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.VERTICAL
        background = RoundDrawable(Ui.alpha(Ui.BG, 0xCC), Ui.alpha(Ui.LINE, 0xCC), density, 12f * density)
        setPadding(dp(11f), dp(6f), dp(11f), dp(7f))
        for (v in listOf(fps, message, warning, load, temps, pipe, pipe2, fsr4, net) + log) addView(v)
    }

    private var mode = LiveSettings.HUD_FPS

    /** "label value   label value": the labels quiet, the values in the text colour (or the colour they carry). */
    fun line(vararg parts: Pair<String, CharSequence>): CharSequence {
        val sb = SpannableStringBuilder()
        for ((label, value) in parts) {
            if (sb.isNotEmpty()) sb.append("   ")
            if (label.isNotEmpty()) sb.append(label).append(' ')
            val start = sb.length
            sb.append(value)
            // A value that brought its own colour keeps it; the rest of the value takes the text colour.
            if (value !is Spanned || value.getSpans(0, value.length, ForegroundColorSpan::class.java).isEmpty()) {
                sb.setSpan(ForegroundColorSpan(Ui.TEXT), start, sb.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
            }
        }
        return sb
    }

    /** A value in a state colour (Ui.WARN, Ui.DANGER). */
    fun colored(text: String, color: Int): CharSequence = SpannableStringBuilder(text).apply {
        setSpan(ForegroundColorSpan(color), 0, length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
    }

    /** The first row: "58.3 fps  17.2 ms", and "→ 116.6" when frame generation adds frames. */
    fun setFps(fpsText: String, frameMs: String, generated: String) {
        val sb = SpannableStringBuilder(fpsText).append(" fps")
        if (generated.isNotEmpty()) sb.append(" → ").append(generated)
        val start = sb.length
        sb.append("   ").append(frameMs)
        sb.setSpan(ForegroundColorSpan(Ui.MUTED), start, sb.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
        sb.setSpan(android.text.style.RelativeSizeSpan(0.82f), start, sb.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
        fps.text = sb
    }

    /**
     * True: the card is not on screen whatever the mode. The game screen holds it while a start stands upright (the
     * card is placed for a screen on its side and comes with it). A message or a warning of the app ends the hold:
     * those are always shown.
     */
    var held = false
        set(v) {
            field = v
            show(wanted)
        }

    /** What the mode and the messages ask for; [held] keeps a visible card off the screen. */
    private var wanted = View.VISIBLE

    private fun show(visibility: Int) {
        wanted = visibility
        root.visibility = if (held && visibility == View.VISIBLE) View.INVISIBLE else visibility
    }

    /** A message of the app itself; it stays on screen whatever the mode. */
    fun say(text: String) {
        message.text = text
        message.visibility = View.VISIBLE
        held = false
        show(View.VISIBLE)
    }

    /** The stub-shader warning (shown with the HUD off too). */
    fun warn(text: String) {
        warning.text = text
        warning.visibility = View.VISIBLE
        held = false
        show(View.VISIBLE)
    }

    /**
     * Rows by mode, the card's place (0..5: top left, top centre, top right, then the same along the bottom), its
     * opacity and text size in percent.
     */
    fun apply(mode: Int, position: Int, opacityPct: Int, scalePct: Int, pipelines: Boolean = false) {
        this.mode = mode
        this.pipelines = pipelines
        val always = warning.visibility == View.VISIBLE || message.visibility == View.VISIBLE
        show(if (mode == LiveSettings.HUD_OFF && !always) View.GONE else View.VISIBLE)
        fps.visibility = if (mode == LiveSettings.HUD_OFF) View.GONE else View.VISIBLE
        val full = if (mode >= LiveSettings.HUD_FULL) View.VISIBLE else View.GONE
        load.visibility = full
        temps.visibility = full
        // The pipeline rows are a debugging aid: the detailed mode shows them only when the overlay's Debug page asks
        // for them (user, 2026-12-10).
        pipe.visibility = if (showsPipelines) View.VISIBLE else View.GONE
        if (!showsPipelines) pipe2.visibility = View.GONE
        if (full != View.VISIBLE) {
            fsr4.visibility = View.GONE
            net.visibility = View.GONE
        }
        val logRows = if (mode == LiveSettings.HUD_FULL_LOG) View.VISIBLE else View.GONE
        for (r in log) r.visibility = logRows
        root.alpha = opacityPct.coerceIn(20, 100) / 100f
        val k = scalePct.coerceIn(70, 160) / 100f
        for ((v, s) in sizes) v.textSize = s * k
        val wide = mode == LiveSettings.HUD_FULL_LOG
        val gravity = when (position) {
            POS_TOP_CENTER -> Gravity.TOP or Gravity.CENTER_HORIZONTAL
            POS_TOP_RIGHT -> Gravity.TOP or Gravity.END
            POS_BOTTOM_LEFT -> Gravity.BOTTOM or Gravity.START
            POS_BOTTOM_CENTER -> Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL
            POS_BOTTOM_RIGHT -> Gravity.BOTTOM or Gravity.END
            else -> Gravity.TOP or Gravity.START
        }
        root.layoutParams = FrameLayout.LayoutParams(
            if (wide) FrameLayout.LayoutParams.MATCH_PARENT else FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT, gravity).apply {
            // Clear of the screen's rounded corners.
            leftMargin = dp(14f)
            rightMargin = dp(14f)
            topMargin = dp(8f)
            bottomMargin = dp(8f)
        }
    }

    /** Whether the rows of the detailed mode are on screen (GameActivity fills them only then). */
    val detailed: Boolean get() = mode >= LiveSettings.HUD_FULL

    private var pipelines = false

    /** Whether the pipeline rows are on screen: the detailed mode with the Debug switch on, or the warm-up run's log mode. */
    val showsPipelines: Boolean get() = mode == LiveSettings.HUD_FULL_LOG || (mode >= LiveSettings.HUD_FULL && pipelines)

    companion object {
        const val LOG_ROWS = 3
        const val POS_TOP_LEFT = 0
        const val POS_TOP_CENTER = 1
        const val POS_TOP_RIGHT = 2
        const val POS_BOTTOM_LEFT = 3
        const val POS_BOTTOM_CENTER = 4
        const val POS_BOTTOM_RIGHT = 5
        val POSITION_LABELS
            get() = listOf(tr("Top left", "Сверху слева", "Згори ліворуч"), tr("Top centre", "Сверху по центру", "Згори по центру"), tr("Top right", "Сверху справа", "Згори праворуч"),
                tr("Bottom left", "Снизу слева", "Знизу ліворуч"), tr("Bottom centre", "Снизу по центру", "Знизу по центру"), tr("Bottom right", "Снизу справа", "Знизу праворуч"))
    }
}
