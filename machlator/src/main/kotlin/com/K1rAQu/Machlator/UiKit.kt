package com.K1rAQu.Machlator

import android.content.Context
import android.content.res.ColorStateList
import android.graphics.Canvas
import android.graphics.ColorFilter
import android.graphics.Paint
import android.graphics.PixelFormat
import android.graphics.RectF
import android.graphics.Typeface
import android.graphics.drawable.Drawable
import android.graphics.drawable.StateListDrawable
import android.text.InputType
import android.view.Gravity
import android.view.View
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.SeekBar
import android.widget.Switch
import android.widget.TextView

/**
 * The launcher's look: one dark theme, built in code (the APK has no compiled layouts or styles).
 *
 * Surfaces step up in lightness (background -> card -> control), with a hairline outline instead of shadows. One
 * accent colour marks what can be acted on or is selected; green / amber / red are kept for state (fine, attention,
 * cannot work) and are never used as decoration. Text is the system sans in three weights, sentence case; the
 * monospaced face is for logs, paths and values that are compared digit by digit.
 */
object Ui {
    const val BG = 0xFF0C0E13.toInt()          // the window
    const val BG_DEEP = 0xFF08090D.toInt()     // bars at the screen edges, wells (log view, text fields)
    const val SURFACE = 0xFF151820.toInt()     // cards
    const val SURFACE_HI = 0xFF1D212C.toInt()  // controls on a card: tonal buttons, unselected segments
    const val LINE = 0xFF272C39.toInt()        // hairlines and outlines
    const val TEXT = 0xFFF1F3F7.toInt()
    const val MUTED = 0xFF9BA3B4.toInt()       // secondary text
    const val DIM = 0xFF5D6677.toInt()         // hints, disabled

    const val ACCENT = 0xFF7B6CFF.toInt()      // actions, selection
    const val ACCENT_SOFT = 0x337B6CFF         // selected rows, pressed tonal buttons
    const val ACCENT2 = 0xFF4CC9F0.toInt()     // a second category beside the accent (links, the second chip group)
    const val ON_ACCENT = 0xFFFFFFFF.toInt()
    const val OK = 0xFF3DD68C.toInt()
    const val WARN = 0xFFFFB84D.toInt()
    const val DANGER = 0xFFFF5D6C.toInt()
    const val DANGER_SOFT = 0x26FF5D6C

    val REGULAR: Typeface = Typeface.create("sans-serif", Typeface.NORMAL)
    val MEDIUM: Typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
    val BOLD: Typeface = Typeface.create("sans-serif", Typeface.BOLD)
    val MONO: Typeface = Typeface.create("monospace", Typeface.NORMAL)

    /** Text colour that reads on a fill of [color]: white on the accent and other deep fills, near-black on light ones. */
    fun onColor(color: Int): Int {
        val r = (color shr 16) and 0xFF
        val g = (color shr 8) and 0xFF
        val b = color and 0xFF
        val luma = (r * 299 + g * 587 + b * 114) / 1000
        return if (luma > 150) 0xFF0C0E13.toInt() else ON_ACCENT
    }

    /** [color] with another opacity (0..255). */
    fun alpha(color: Int, a: Int): Int = (color and 0x00FFFFFF) or (a shl 24)
}

/** A rounded rectangle: fill, optional outline. The shape of every card and control. */
class RoundDrawable(
    private val fill: Int,
    private val stroke: Int = 0,
    private val strokeWidth: Float = 0f,
    private val radius: Float,
) : Drawable() {
    private val rect = RectF()
    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL; color = fill }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE; color = stroke; this.strokeWidth = this@RoundDrawable.strokeWidth
    }

    override fun draw(canvas: Canvas) {
        val h = strokeWidth / 2f
        rect.set(bounds.left + h, bounds.top + h, bounds.right - h, bounds.bottom - h)
        val r = radius.coerceAtMost(minOf(rect.width(), rect.height()) / 2f)
        if ((fill ushr 24) != 0) canvas.drawRoundRect(rect, r, r, fillPaint)
        if (strokeWidth > 0f && (stroke ushr 24) != 0) canvas.drawRoundRect(rect, r, r, strokePaint)
    }

    override fun setAlpha(alpha: Int) {
        fillPaint.alpha = alpha; strokePaint.alpha = alpha
    }

    override fun setColorFilter(colorFilter: ColorFilter?) {
        fillPaint.colorFilter = colorFilter; strokePaint.colorFilter = colorFilter
    }

    @Deprecated("Deprecated in Java")
    override fun getOpacity(): Int = PixelFormat.TRANSLUCENT
}

/**
 * A rounded bar with a block sliding back and forth: something is being done and there is no number to show for it.
 * It moves only while it is on screen.
 */
class BusyBar(ctx: Context, private val color: Int = Ui.ACCENT) : View(ctx) {
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rect = RectF()

    override fun onDraw(canvas: Canvas) {
        val w = width.toFloat()
        val h = height.toFloat()
        val r = h / 2f
        paint.color = Ui.SURFACE_HI
        rect.set(0f, 0f, w, h)
        canvas.drawRoundRect(rect, r, r, paint)
        // A block a quarter of the bar wide, there and back in 1.6 s (the same pace as the start screen's bar).
        val t = (android.os.SystemClock.uptimeMillis() % 1600L) / 1600f
        val p = if (t < 0.5f) t * 2f else 2f - t * 2f
        val bw = w * 0.25f
        val x = (w - bw) * (p * p * (3f - 2f * p))
        paint.color = color
        rect.set(x, 0f, x + bw, h)
        canvas.drawRoundRect(rect, r, r, paint)
        if (isShown) postInvalidateOnAnimation()
    }
}

/**
 * The widgets every screen is made of.
 *
 * [touch]: the screen is used with a thumb over a running game (the in-game overlay): every control that takes a
 * touch is at least about 48 dp high. The launcher's screens, read at arm's length and scrolled, keep the denser sizes.
 */
class UiKit(private val ctx: Context, private val touch: Boolean = false, private val oncePerPress: Boolean = false) {
    private companion object {
        /** How long a launcher button ignores further taps after it acted (see [once]). */
        const val ONCE_MS = 500L
        /** How long a page of a screen takes to come in when its tab is chosen (see [showPage]). */
        const val PAGE_MS = 170L
    }

    private fun dp(v: Int) = (v * ctx.resources.displayMetrics.density).toInt()
    private fun dpf(v: Float) = v * ctx.resources.displayMetrics.density

    /** A vertical padding: [dense] in the launcher, [roomy] where [touch] asks for larger targets. */
    private fun pad(dense: Int, roomy: Int) = dp(if (touch) roomy else dense)

    /** A card. [accent] is kept for callers that group cards by colour; the card itself is neutral. */
    @Suppress("UNUSED_PARAMETER")
    fun panel(accent: Int = Ui.ACCENT): LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.VERTICAL
        background = RoundDrawable(Ui.SURFACE, Ui.LINE, dpf(1f), dpf(22f))
        setPadding(dp(18), dp(16), dp(18), dp(18))
    }

    fun panelLp(): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT)
            .apply { bottomMargin = dp(12) }

    /** A card's title. [index] and [tag] (the old numbering and corner codes) are not shown. */
    @Suppress("UNUSED_PARAMETER")
    fun header(index: String, title: String, tag: String = ""): LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(0, 0, 0, dp(10))
        addView(TextView(ctx).apply {
            text = title
            setTextColor(Ui.TEXT)
            textSize = 17f
            typeface = Ui.BOLD
        }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
    }

    /** The caption above a control. */
    fun label(text: String, color: Int = Ui.MUTED, size: Float = 12.5f, top: Int = 10): TextView =
        TextView(ctx).apply {
            this.text = text
            setTextColor(color)
            textSize = size.coerceAtLeast(12.5f)
            typeface = Ui.MEDIUM
            setPadding(0, dp(top), 0, dp(6))
        }

    fun body(text: String, color: Int = Ui.MUTED, size: Float = 13f): TextView = TextView(ctx).apply {
        this.text = text
        setTextColor(color)
        textSize = size.coerceAtLeast(12f)
        setLineSpacing(0f, 1.15f)
        setPadding(0, dp(4), 0, 0)
    }

    private fun states(normal: Drawable, pressed: Drawable, radius: Float): StateListDrawable = StateListDrawable().apply {
        addState(intArrayOf(android.R.attr.state_pressed), pressed)
        addState(intArrayOf(-android.R.attr.state_enabled), RoundDrawable(Ui.SURFACE_HI, 0, 0f, radius))
        addState(intArrayOf(), normal)
    }

    /**
     * Makes a view that acts on a tap answer the finger at once: a soft ripple in its own rounded shape, drawn over
     * it ([radiusDp] = the corner radius of its background). Cards, rows and the destinations of a bar had no pressed
     * look at all: a tap on a game's card showed nothing until the next screen had been built, and read as a missed
     * tap (user, 2026-12-13). The ripple runs on the render thread, so it moves even while this thread builds a page.
     */
    fun tappable(v: View, radiusDp: Float, color: Int = Ui.TEXT) {
        v.foreground = android.graphics.drawable.RippleDrawable(
            ColorStateList.valueOf(Ui.alpha(color, 0x24)), null, RoundDrawable(Ui.ON_ACCENT, 0, 0f, dpf(radiusDp)))
    }

    /**
     * Shows [shown] among the pages of a screen and hides the others. [animate]: the page comes in with a short fade
     * and a rise of a few dp, so that a change of tab reads as one (up to 0.3.49 the pages swapped in a single frame,
     * which on a page built at that moment looked like a hitch). Not animated: the first page of a screen that opens.
     */
    fun showPage(pages: List<View?>, shown: View, animate: Boolean) {
        for (p in pages) {
            if (p == null || p === shown) continue
            p.animate().cancel()
            p.visibility = View.GONE
        }
        val was = shown.visibility == View.VISIBLE
        shown.animate().cancel()
        shown.visibility = View.VISIBLE
        if (!animate || was) {
            shown.alpha = 1f
            shown.translationY = 0f
            return
        }
        shown.alpha = 0f
        shown.translationY = dpf(10f)
        shown.animate().alpha(1f).translationY(0f).setDuration(PAGE_MS)
            .setInterpolator(android.view.animation.DecelerateInterpolator(1.6f)).start()
    }

    /**
     * A window of the launcher's own over a screen: [content] (as a rule a [panel]) centred, at most 460 dp wide,
     * nothing of the system's dialog look around it. [cancelable]: Back and a touch outside close it.
     */
    fun dialog(activity: android.app.Activity, content: View, cancelable: Boolean = true): android.app.Dialog =
        android.app.Dialog(activity).apply {
            setOwnerActivity(activity)
            requestWindowFeature(android.view.Window.FEATURE_NO_TITLE)
            setContentView(android.widget.FrameLayout(activity).apply {
                setPadding(dp(16), dp(16), dp(16), dp(16))
                addView(content, android.widget.FrameLayout.LayoutParams(android.view.ViewGroup.LayoutParams.MATCH_PARENT,
                    android.view.ViewGroup.LayoutParams.WRAP_CONTENT))
            })
            window?.apply {
                setBackgroundDrawable(android.graphics.drawable.ColorDrawable(android.graphics.Color.TRANSPARENT))
                setLayout(minOf(activity.resources.displayMetrics.widthPixels, dp(460)), android.view.ViewGroup.LayoutParams.WRAP_CONTENT)
                setGravity(Gravity.CENTER)
            }
            setCancelable(cancelable)
            setCanceledOnTouchOutside(cancelable)
        }

    /**
     * A window that only says what is being done and takes every touch until it is over: [title], a line under it and
     * a moving bar; with [onCancel] a "Cancel" button (Back does the same). Close it with dismiss().
     */
    fun busyDialog(activity: android.app.Activity, title: String, detail: String, onCancel: (() -> Unit)? = null): android.app.Dialog {
        val box = panel()
        box.addView(header("", title))
        if (detail.isNotEmpty()) box.addView(body(detail, Ui.MUTED, 13.5f).apply { setPadding(0, 0, 0, 0) })
        box.addView(BusyBar(ctx), LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(6)).apply { topMargin = dp(16) })
        val d = dialog(activity, box, cancelable = onCancel != null)
        if (onCancel != null) {
            box.addView(ghost(tr("Cancel", "Отмена", "Скасувати"), Ui.MUTED) { d.cancel() }, full(View(ctx), 16))
            d.setOnCancelListener { onCancel() }
        }
        return d
    }

    /**
     * A button's action, once per press. In the launcher a button opens a window, starts a game or an installation:
     * a second tap that lands before the first one shows its result (a double tap, a slow phone) used to do the
     * thing twice (two windows, the game started twice). With [oncePerPress] (the launcher's screens) the same button
     * is deaf for [ONCE_MS] after it acted. Over the game (the panel, the layout editor) taps are deliberate and often
     * repeated (a size stepped up, undo, a switch tried): nothing is dropped there.
     */
    fun once(v: View, onClick: () -> Unit) {
        if (!oncePerPress) {
            v.setOnClickListener { onClick() }
            return
        }
        var last = 0L
        v.setOnClickListener {
            val now = android.os.SystemClock.elapsedRealtime()
            if (now - last >= ONCE_MS) {
                last = now
                onClick()
            }
        }
    }

    /** The main action of a screen: filled with the accent (or [color]). */
    fun primary(text: String, color: Int = Ui.ACCENT, onClick: () -> Unit): Button = Button(ctx).apply {
        this.text = text
        setTextColor(Ui.onColor(color))
        textSize = 16f
        typeface = Ui.MEDIUM
        isAllCaps = false
        stateListAnimator = null
        background = states(
            RoundDrawable(color, 0, 0f, dpf(18f)),
            RoundDrawable(Ui.alpha(color, 0xB8), 0, 0f, dpf(18f)),
            dpf(18f),
        )
        setPadding(dp(18), dp(16), dp(18), dp(16))
        once(this, onClick)
    }

    /** A secondary action: a tonal button whose label carries [color]. */
    fun ghost(text: String, color: Int = Ui.ACCENT, onClick: () -> Unit): Button = Button(ctx).apply {
        this.text = text
        setTextColor(color)
        textSize = 13.5f
        typeface = Ui.MEDIUM
        isAllCaps = false
        stateListAnimator = null
        minHeight = 0
        minimumHeight = 0
        background = states(
            RoundDrawable(Ui.SURFACE_HI, 0, 0f, dpf(14f)),
            RoundDrawable(Ui.alpha(color, 0x33), 0, 0f, dpf(14f)),
            dpf(14f),
        )
        setPadding(dp(12), pad(12, 15), dp(12), pad(12, 15))
        once(this, onClick)
    }

    /**
     * An action that must not happen by a stray touch (quit the game, reset or delete a layout): the first tap turns
     * the button into [confirmText] for three seconds, a second tap within them runs [onConfirm].
     */
    fun confirmButton(text: String, confirmText: String, color: Int = Ui.DANGER, onConfirm: () -> Unit): Button {
        val confirm = ConfirmTap()
        lateinit var b: Button
        val restore = Runnable { b.text = text }
        b = ghost(text, color) {
            b.removeCallbacks(restore)
            if (confirm.tap(android.os.SystemClock.elapsedRealtime())) {
                b.text = text
                onConfirm()
            } else {
                b.text = confirmText
                b.postDelayed(restore, 3000L)
            }
        }
        return b
    }

    /**
     * A card of one setting inside a page: its title, a quiet mark beside it ([tag], e.g. "after a restart"), then
     * whatever the caller adds. Use [cardLp] to put it on the page.
     */
    fun card(title: String, tag: String = ""): LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.VERTICAL
        background = RoundDrawable(Ui.SURFACE, Ui.LINE, dpf(1f), dpf(18f))
        setPadding(dp(14), dp(12), dp(14), dp(14))
        if (title.isNotEmpty() || tag.isNotEmpty()) addView(LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, 0, 0, dp(4))
            addView(TextView(ctx).apply {
                text = title
                setTextColor(Ui.TEXT)
                textSize = 15.5f
                typeface = Ui.BOLD
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            if (tag.isNotEmpty()) addView(pill(tag), LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT).apply { leftMargin = dp(8) })
        })
    }

    fun cardLp(): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT)
            .apply { bottomMargin = dp(10) }

    /**
     * Something folded under a line that says what it is: a tap on the line unfolds [content] and folds it again.
     * [quiet]: the line is a small link under a control (a long explanation); otherwise it is a row of its own (a
     * block of the debug page). [onToggle] lets the screen remember what was left open.
     */
    fun fold(title: String, content: View, open: Boolean = false, quiet: Boolean = false, onToggle: (Boolean) -> Unit = {}): LinearLayout {
        val chevron = TextView(ctx).apply {
            setTextColor(Ui.MUTED)
            textSize = if (quiet) 12.5f else 15f
        }
        fun paint(on: Boolean) {
            content.visibility = if (on) View.VISIBLE else View.GONE
            chevron.text = if (on) "▴" else "▾"
        }
        val head = LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = dp(if (quiet) 44 else 48)
            addView(TextView(ctx).apply {
                text = title
                setTextColor(if (quiet) Ui.MUTED else Ui.TEXT)
                textSize = if (quiet) 12.5f else 15.5f
                typeface = if (quiet) Ui.MEDIUM else Ui.BOLD
            }, if (quiet) LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT)
                .apply { rightMargin = dp(6) }
            else LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(chevron)
            isClickable = true
            tappable(this, 10f)
            setOnClickListener {
                val on = content.visibility != View.VISIBLE
                paint(on)
                onToggle(on)
            }
        }
        paint(open)
        return LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            addView(head)
            addView(content)
        }
    }

    /** A long explanation of a setting, folded under "More" so the page stays short. */
    fun help(text: String, open: Boolean = false, onToggle: (Boolean) -> Unit = {}): LinearLayout =
        fold(tr("More", "Подробнее", "Докладніше"), body(text, Ui.MUTED, 12.5f).apply { setPadding(0, 0, 0, dp(2)) }, open, quiet = true, onToggle = onToggle)

    fun row(vararg views: View, gap: Int = 8): LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.HORIZONTAL
        setPadding(0, dp(8), 0, 0)
        views.forEachIndexed { i, v ->
            addView(v, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                if (i > 0) leftMargin = dp(gap)
            })
        }
    }

    @Suppress("UNUSED_PARAMETER")
    fun full(v: View, top: Int = 8): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT)
            .apply { topMargin = dp(top) }

    fun input(value: String, mono: Boolean = true): EditText = EditText(ctx).apply {
        setText(value)
        setTextColor(Ui.TEXT)
        setHintTextColor(Ui.DIM)
        textSize = 13f
        if (mono) typeface = Ui.MONO
        inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        background = RoundDrawable(Ui.BG_DEEP, Ui.LINE, dpf(1f), dpf(12f))
        setPadding(dp(14), dp(12), dp(14), dp(12))
    }

    private val thumbTint = ColorStateList(
        arrayOf(intArrayOf(android.R.attr.state_checked), intArrayOf()),
        intArrayOf(Ui.ON_ACCENT, Ui.MUTED),
    )
    private val trackTint = ColorStateList(
        arrayOf(intArrayOf(android.R.attr.state_checked), intArrayOf()),
        intArrayOf(Ui.ACCENT, Ui.LINE),
    )
    private val checkTint = ColorStateList(
        arrayOf(intArrayOf(android.R.attr.state_checked), intArrayOf()),
        intArrayOf(Ui.ACCENT, Ui.DIM),
    )

    /** Title + description + switch on the right. */
    fun toggle(title: String, desc: String, checked: Boolean, onChange: (Boolean) -> Unit): Pair<LinearLayout, Switch> {
        val sw = Switch(ctx).apply {
            isChecked = checked
            thumbTintList = thumbTint
            trackTintList = trackTint
            trackTintMode = android.graphics.PorterDuff.Mode.SRC_IN
            setOnCheckedChangeListener { _, v -> onChange(v) }
        }
        val texts = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            addView(TextView(ctx).apply {
                text = title
                setTextColor(Ui.TEXT)
                textSize = 15f
                typeface = Ui.MEDIUM
            })
            if (desc.isNotEmpty()) addView(TextView(ctx).apply {
                text = desc
                setTextColor(Ui.MUTED)
                textSize = 12.5f
                setLineSpacing(0f, 1.12f)
                setPadding(0, dp(3), dp(10), 0)
            })
        }
        val row = LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(10), 0, dp(10))
            if (touch) minimumHeight = dp(52)
            addView(texts, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(sw)
            tappable(this, 10f)
            setOnClickListener { sw.toggle() }
        }
        return row to sw
    }

    fun check(title: String, desc: String, checked: Boolean, onChange: (Boolean) -> Unit): CheckBox =
        CheckBox(ctx).apply {
            text = if (desc.isEmpty()) title else "$title\n$desc"
            setTextColor(Ui.TEXT)
            textSize = 13f
            buttonTintList = checkTint
            isChecked = checked
            setPadding(dp(6), dp(5), 0, dp(5))
            setOnCheckedChangeListener { _, v -> onChange(v) }
        }

    /** A key / value line. */
    fun stat(key: String, value: String, valueColor: Int): LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(0, dp(5), 0, dp(5))
        addView(TextView(ctx).apply {
            text = key
            setTextColor(Ui.MUTED)
            textSize = 13.5f
        }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        addView(TextView(ctx).apply {
            text = value
            setTextColor(valueColor)
            textSize = 13.5f
            typeface = Ui.MEDIUM
            gravity = Gravity.END
        })
    }

    private fun paintCell(c: TextView, on: Boolean, accent: Int, radius: Float) {
        c.setTextColor(if (on) Ui.onColor(accent) else Ui.MUTED)
        c.background = RoundDrawable(if (on) accent else Ui.SURFACE_HI, 0, 0f, radius)
    }

    /**
     * One-of-N choice as a row of equal cells; the selected one is filled with the accent ([accent] is kept for
     * callers and ignored: a choice is not a state, so it carries no state colour). Returns the row and a function
     * that moves the selection without calling [onSelect] (for values changed elsewhere).
     */
    @Suppress("UNUSED_PARAMETER")
    fun segmented(
        options: List<String>,
        selected: Int,
        accent: Int = Ui.ACCENT,
        onSelect: (Int) -> Unit,
    ): Pair<LinearLayout, (Int) -> Unit> {
        val cells = ArrayList<TextView>()
        fun paint(sel: Int) = cells.forEachIndexed { i, c -> paintCell(c, i == sel, Ui.ACCENT, dpf(12f)) }
        val row = LinearLayout(ctx).apply { orientation = LinearLayout.HORIZONTAL }
        options.forEachIndexed { i, label ->
            val cell = TextView(ctx).apply {
                text = label
                textSize = if (touch) 13f else 12.5f
                typeface = Ui.MEDIUM
                gravity = Gravity.CENTER
                // Over the game the cells are a fixed 48 dp high and a longer name ("Max clock") may take two lines
                // rather than lose its end; the launcher's rows are wider and stay on one line.
                maxLines = if (touch) 2 else 1
                if (touch) {
                    ellipsize = android.text.TextUtils.TruncateAt.END
                    setLineSpacing(0f, 0.95f)
                    setPadding(dp(4), 0, dp(4), 0)
                } else {
                    setPadding(dp(4), dp(11), dp(4), dp(11))
                }
                setOnClickListener { paint(i); onSelect(i) }
            }
            cells += cell
            row.addView(cell, LinearLayout.LayoutParams(0, if (touch) dp(48) else LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                if (i > 0) leftMargin = dp(6)
            })
        }
        paint(selected)
        return row to { sel: Int -> paint(sel) }
    }

    /**
     * Grid of independent on/off cells (several may be on). [isOn] reads the state, [onToggle] is called for a tapped
     * cell (it may refuse the change); the grid repaints from [isOn] afterwards. Returns the grid and a repaint
     * function for state changed elsewhere.
     */
    @Suppress("UNUSED_PARAMETER")
    fun chips(
        labels: List<String>,
        columns: Int,
        accent: Int = Ui.ACCENT2,
        isOn: (Int) -> Boolean,
        onToggle: (Int) -> Unit,
    ): Pair<LinearLayout, () -> Unit> {
        val cells = ArrayList<TextView>()
        fun paint() = cells.forEachIndexed { i, c -> paintCell(c, isOn(i), Ui.ACCENT, dpf(10f)) }
        val grid = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL }
        var row: LinearLayout? = null
        labels.forEachIndexed { i, label ->
            if (i % columns == 0) {
                row = LinearLayout(ctx).apply { orientation = LinearLayout.HORIZONTAL }
                grid.addView(row, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT).apply { if (i > 0) topMargin = dp(6) })
            }
            val cell = TextView(ctx).apply {
                text = label
                textSize = 12f
                typeface = Ui.MEDIUM
                gravity = Gravity.CENTER
                setPadding(dp(2), pad(9, 12), dp(2), pad(9, 12))
                setOnClickListener { onToggle(i); paint() }
            }
            cells += cell
            row?.addView(cell, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                if (i % columns > 0) leftMargin = dp(6)
            })
        }
        // Keep the last row's cells as wide as the others.
        val rest = labels.size % columns
        if (rest != 0) {
            repeat(columns - rest) {
                row?.addView(View(ctx), LinearLayout.LayoutParams(0, 1, 1f).apply { leftMargin = dp(6) })
            }
        }
        paint()
        return grid to { paint() }
    }

    /**
     * One-of-N choice as a drop-down: a field with the chosen option; a tap unfolds the list under it (inside the
     * layout, not a window of its own: the game screen keeps its focus and full-screen mode). Returns the view and a
     * function that replaces the options and the selection without calling [onSelect].
     */
    fun select(options: List<String>, selected: Int, onSelect: (Int) -> Unit): Pair<LinearLayout, (List<String>, Int) -> Unit> {
        val value = TextView(ctx).apply {
            setTextColor(Ui.TEXT)
            textSize = 14f
            typeface = Ui.MEDIUM
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.END
        }
        val chevron = TextView(ctx).apply {
            text = "▾"
            setTextColor(Ui.MUTED)
            textSize = 15f
        }
        val list = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            background = RoundDrawable(Ui.SURFACE_HI, Ui.LINE, dpf(1f), dpf(12f))
            setPadding(dp(4), dp(4), dp(4), dp(4))
            visibility = View.GONE
        }
        fun fold(open: Boolean) {
            list.visibility = if (open) View.VISIBLE else View.GONE
            chevron.text = if (open) "▴" else "▾"
        }
        val field = LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = RoundDrawable(Ui.BG_DEEP, Ui.LINE, dpf(1f), dpf(12f))
            setPadding(dp(14), pad(12, 14), dp(14), pad(12, 14))
            addView(value, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(chevron)
            tappable(this, 12f)
            setOnClickListener { fold(list.visibility != View.VISIBLE) }
        }
        fun fill(opts: List<String>, sel: Int) {
            value.text = opts.getOrNull(sel) ?: ""
            list.removeAllViews()
            opts.forEachIndexed { i, label ->
                list.addView(TextView(ctx).apply {
                    text = label
                    textSize = 14f
                    typeface = if (i == sel) Ui.MEDIUM else Ui.REGULAR
                    setTextColor(if (i == sel) Ui.ACCENT else Ui.TEXT)
                    if (i == sel) background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dpf(9f))
                    setPadding(dp(12), pad(11, 14), dp(12), pad(11, 14))
                    tappable(this, 9f)
                    setOnClickListener {
                        fill(opts, i)
                        fold(false)
                        onSelect(i)
                    }
                })
            }
        }
        fill(options, selected)
        val box = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            addView(field)
            addView(list, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT).apply { topMargin = dp(4) })
        }
        return box to { opts: List<String>, sel: Int -> fill(opts, sel); fold(false) }
    }

    /** A row of colour dots, one of them ringed as chosen. Returns the row and a function that moves the ring. */
    fun swatches(colors: List<Int>, selected: Int, onSelect: (Int) -> Unit): Pair<LinearLayout, (Int) -> Unit> {
        val cells = ArrayList<View>()
        fun paint(sel: Int) = cells.forEachIndexed { i, c ->
            c.background = RoundDrawable(colors[i], if (i == sel) Ui.TEXT else 0, if (i == sel) dpf(2.5f) else 0f, dpf(20f))
        }
        val row = LinearLayout(ctx).apply { orientation = LinearLayout.HORIZONTAL }
        colors.forEachIndexed { i, _ ->
            val cell = View(ctx).apply { setOnClickListener { paint(i); onSelect(i) } }
            cells += cell
            row.addView(cell, LinearLayout.LayoutParams(dp(30), dp(30)).apply { if (i > 0) leftMargin = dp(8) })
        }
        paint(selected)
        return row to { sel: Int -> paint(sel) }
    }

    /**
     * A caption with the value on the right, over a seek bar. [format] turns the value into its text; [onChange] gets
     * every value while the thumb moves (fromUser only), [onDone] the final one when it is released. The thumb moves
     * in [step]s: values are min, min + step, ... (a stored value in between shows as the step below it). The bar's
     * own progress is the step index: use [sliderProgress] to set it from a value.
     */
    fun slider(
        title: String,
        min: Int,
        max: Int,
        value: Int,
        format: (Int) -> String,
        onChange: (Int) -> Unit,
        onDone: (Int) -> Unit = {},
        step: Int = 1,
    ): Pair<LinearLayout, SeekBar> {
        val st = step.coerceAtLeast(1)
        val steps = (max - min) / st
        val shown = min + sliderProgress(value, min, max, st) * st
        val valueText = TextView(ctx).apply {
            text = format(shown)
            setTextColor(Ui.TEXT)
            textSize = 13.5f
            typeface = Ui.MEDIUM
        }
        val bar = SeekBar(ctx).apply {
            this.max = steps
            progress = sliderProgress(value, min, max, st)
            progressTintList = ColorStateList.valueOf(Ui.ACCENT)
            thumbTintList = ColorStateList.valueOf(Ui.ACCENT)
            progressBackgroundTintList = ColorStateList.valueOf(Ui.DIM)
            // The bar itself is thin: the padding makes the strip that takes the thumb tall enough to hit.
            if (touch) setPadding(paddingLeft, dp(12), paddingRight, dp(12))
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(sb: SeekBar, progress: Int, fromUser: Boolean) {
                    valueText.text = format(min + progress * st)
                    if (fromUser) onChange(min + progress * st)
                }
                override fun onStartTrackingTouch(sb: SeekBar) {}
                override fun onStopTrackingTouch(sb: SeekBar) { onDone(min + sb.progress * st) }
            })
        }
        val box = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            addView(LinearLayout(ctx).apply {
                orientation = LinearLayout.HORIZONTAL
                setPadding(0, dp(12), 0, dp(2))
                addView(TextView(ctx).apply {
                    text = title
                    setTextColor(Ui.MUTED)
                    textSize = 12.5f
                    typeface = Ui.MEDIUM
                }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
                addView(valueText)
            })
            addView(bar, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT))
        }
        return box to bar
    }

    /** SeekBar position of [value] for a [slider] of the same min / max / step. */
    fun sliderProgress(value: Int, min: Int, max: Int, step: Int = 1): Int {
        val st = step.coerceAtLeast(1)
        return ((value - min) / st).coerceIn(0, (max - min) / st)
    }

    fun divider(): View = View(ctx).apply {
        setBackgroundColor(Ui.LINE)
        layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(1)).apply {
            topMargin = dp(10); bottomMargin = dp(6)
        }
    }

    // ---- pieces shared by the launcher's screens ---------------------------------------------------------------------

    /** The large title at the top of a screen, with a quiet line under it. */
    fun screenTitle(title: String, subtitle: String = "", compact: Boolean = false): LinearLayout = LinearLayout(ctx).apply {
        // Compact (landscape, where height is scarce): one line, the quiet text beside the title.
        orientation = if (compact) LinearLayout.HORIZONTAL else LinearLayout.VERTICAL
        if (compact) gravity = Gravity.BOTTOM
        addView(TextView(ctx).apply {
            text = title
            setTextColor(Ui.TEXT)
            textSize = if (compact) 20f else 28f
            typeface = Ui.BOLD
            maxLines = if (compact) 1 else 2
        })
        if (subtitle.isNotEmpty()) addView(TextView(ctx).apply {
            text = subtitle
            setTextColor(Ui.MUTED)
            textSize = 13f
            maxLines = if (compact) 1 else 3
            ellipsize = android.text.TextUtils.TruncateAt.END
            setPadding(if (compact) dp(12) else 0, dp(2), 0, if (compact) dp(2) else 0)
        })
    }

    /** Landscape: height is scarce and width is not. Screens then put their destinations on a rail at the left
     *  ([bottomNav] with vertical = true), shrink their titles and lay cards out in columns ([twoColumns]). */
    val landscape: Boolean
        get() = ctx.resources.configuration.orientation == android.content.res.Configuration.ORIENTATION_LANDSCAPE

    /**
     * A launcher screen takes the whole display: no status bar (a swipe from the edge shows it for a moment) and the
     * content runs under the camera cut-out instead of leaving a band beside it.
     */
    @Suppress("DEPRECATION")  // the bar colours: ignored from Android 15 (edge to edge), still what Android 12-14 draw
    fun fullScreen(window: android.view.Window) {
        window.statusBarColor = Ui.BG
        window.navigationBarColor = Ui.BG_DEEP
        window.attributes = window.attributes.apply {
            layoutInDisplayCutoutMode = android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
        }
        window.decorView.post {
            window.insetsController?.let { c ->
                c.hide(android.view.WindowInsets.Type.statusBars())
                c.systemBarsBehavior = android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        }
    }

    /**
     * The launcher's screens replace one another with a short cross-fade instead of the system's slide: the library
     * and a game's screen share their frame (the bar of destinations stays where it is), and a sideways slide of the
     * whole screen, bar included, read as leaving the app (the player's remark). Called from onCreate of each screen.
     */
    fun fadeBetweenScreens(activity: android.app.Activity) {
        // The launcher's own animations (res/anim), under 200 ms: the system's fade_in lasts half a second, and with
        // it a game's screen opened slowly however fast it was built (user, 2026-12-10). The screen that comes up
        // fades in over the one that stays, growing the last few percent into place; on the way back the one that
        // leaves fades out the same way in reverse over the one under it, so the two directions can be told apart (a
        // bare 120 ms fade, up to 0.3.49, read as a flicker: user, 2026-12-13). There is no generated R class in this
        // build, so the three are looked up by name, in the package the resources are compiled for: that of the
        // classes, not activity.packageName, which is another one in the variants of tools/build_apk.py.
        val pkg = Ui::class.java.name.substringBeforeLast('.')
        fun anim(name: String): Int = activity.resources.getIdentifier(name, "anim", pkg)
        val fadeIn = anim("screen_in")
        val fadeOut = anim("screen_out")
        val hold = anim("screen_hold")
        val own = fadeIn != 0 && fadeOut != 0 && hold != 0
        if (android.os.Build.VERSION.SDK_INT >= 34) {
            activity.overrideActivityTransition(android.app.Activity.OVERRIDE_TRANSITION_OPEN,
                if (own) fadeIn else android.R.anim.fade_in, if (own) hold else android.R.anim.fade_out)
            activity.overrideActivityTransition(android.app.Activity.OVERRIDE_TRANSITION_CLOSE,
                if (own) hold else android.R.anim.fade_in, if (own) fadeOut else android.R.anim.fade_out)
        } else {
            @Suppress("DEPRECATION")
            activity.overridePendingTransition(if (own) fadeIn else android.R.anim.fade_in, if (own) hold else android.R.anim.fade_out)
        }
    }

    /** Width of the rail of destinations in landscape. */
    val railWidth: Int get() = dp(82)

    /**
     * Rearranges the children of the vertical [col] from index [keepTop] on into two columns of about equal height
     * (each child measured at half of [widthPx]; a child goes to the shorter column, so the reading order stays
     * roughly top to bottom). For pages of cards in landscape.
     */
    fun twoColumns(col: LinearLayout, keepTop: Int, widthPx: Int) {
        val kids = (keepTop until col.childCount).map { col.getChildAt(it) }
        if (kids.size < 2 || widthPx <= 0) return
        col.removeViews(keepTop, kids.size)
        val gap = dp(12)
        val colW = (widthPx - gap) / 2
        val left = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL }
        val right = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL }
        var hl = 0
        var hr = 0
        for (k in kids) {
            k.measure(View.MeasureSpec.makeMeasureSpec(colW, View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED))
            val lp = k.layoutParams as? android.view.ViewGroup.MarginLayoutParams
            val h = (if (k.visibility == View.GONE) 0 else k.measuredHeight) + (lp?.topMargin ?: 0) + (lp?.bottomMargin ?: 0)
            if (hl <= hr) { left.addView(k); hl += h } else { right.addView(k); hr += h }
        }
        col.addView(LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(left, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(right, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { leftMargin = gap })
        })
    }

    /** A small rounded label ("UE 4.27", "Steam"); [color] tints the text and, faintly, the fill. */
    fun pill(text: String, color: Int = Ui.MUTED): TextView = TextView(ctx).apply {
        this.text = text
        setTextColor(color)
        textSize = 11.5f
        typeface = Ui.MEDIUM
        maxLines = 1
        background = RoundDrawable(if (color == Ui.MUTED) Ui.SURFACE_HI else Ui.alpha(color, 0x26), 0, 0f, dpf(9f))
        setPadding(dp(8), dp(3), dp(8), dp(4))
    }

    /** A round button that is only an icon (back, add, delete). */
    fun iconButton(icon: Icon, color: Int = Ui.TEXT, filled: Boolean = true, onClick: () -> Unit): View =
        android.widget.ImageView(ctx).apply {
            setImageDrawable(IconDrawable(icon, color))
            val pad = dp(10)
            setPadding(pad, pad, pad, pad)
            background = states(
                RoundDrawable(if (filled) Ui.SURFACE_HI else 0, 0, 0f, dpf(22f)),
                RoundDrawable(Ui.alpha(color, 0x33), 0, 0f, dpf(22f)),
                dpf(22f),
            )
            layoutParams = LinearLayout.LayoutParams(dp(44), dp(44))
            isClickable = true
            once(this, onClick)
        }

    /**
     * The bar of destinations at the bottom of a screen: an icon over a label, the current one on an accent pill.
     * [vertical]: the same destinations as a rail for the left edge (landscape), with [top] (a back button) above
     * them. Returns the bar and a function that marks destination i as current.
     */
    fun bottomNav(items: List<Pair<Icon, String>>, vertical: Boolean = false, top: View? = null,
                  onSelect: (Int) -> Unit): Pair<LinearLayout, (Int) -> Unit> {
        val cells = ArrayList<LinearLayout>()
        val icons = ArrayList<IconDrawable>()
        fun paint(sel: Int) = cells.forEachIndexed { i, cell ->
            val on = i == sel
            icons[i].setColor(if (on) Ui.TEXT else Ui.DIM)
            cell.getChildAt(0).background = RoundDrawable(if (on) Ui.ACCENT_SOFT else 0, 0, 0f, dpf(16f))
            (cell.getChildAt(1) as TextView).apply {
                setTextColor(if (on) Ui.TEXT else Ui.MUTED)
                typeface = if (on) Ui.MEDIUM else Ui.REGULAR
            }
        }
        val bar = LinearLayout(ctx).apply {
            orientation = if (vertical) LinearLayout.VERTICAL else LinearLayout.HORIZONTAL
            setBackgroundColor(Ui.BG_DEEP)
            if (vertical) gravity = Gravity.CENTER_HORIZONTAL
        }
        if (vertical && top != null) {
            bar.addView(top, LinearLayout.LayoutParams(dp(42), dp(42)).apply { topMargin = dp(2) })
        }
        items.forEachIndexed { i, (icon, label) ->
            val drawable = IconDrawable(icon, Ui.DIM)
            icons += drawable
            val cell = LinearLayout(ctx).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER_HORIZONTAL
                setPadding(0, if (vertical) dp(3) else dp(8), 0, if (vertical) dp(3) else dp(6))
                addView(android.widget.ImageView(ctx).apply {
                    setImageDrawable(drawable)
                    if (vertical) setPadding(dp(19), dp(4), dp(19), dp(4)) else setPadding(dp(19), dp(5), dp(19), dp(5))
                }, LinearLayout.LayoutParams(dp(62), if (vertical) dp(28) else dp(32)))
                addView(TextView(ctx).apply {
                    text = label
                    textSize = if (vertical) 11f else 11.5f
                    gravity = Gravity.CENTER
                    maxLines = 1
                    setPadding(0, if (vertical) dp(1) else dp(4), 0, 0)
                })
                tappable(this, 16f)
                setOnClickListener { onSelect(i) }
            }
            cells += cell
            bar.addView(cell, if (vertical) LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT) else LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        }
        return bar to { sel: Int -> paint(sel) }
    }
}
