package com.K1rAQu.Machlator

import android.content.res.ColorStateList
import android.text.TextUtils
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.PopupWindow
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.Switch
import android.widget.TextView

// The rows every page of the in-game overlay is made of (user, 2026-12-10): a title, a line under it, and the control
// at the right where one fits (a select, a switch, a button); a slider takes the width under its title. A page is one
// block of such rows (OverlayPages.build lays them out, in two columns on a wide sheet). The rows go into
// OverlayHost.units in the order they are made.

/** A row: its view and the line under its title (hidden while empty), which status texts rewrite. */
class OverlayRow(val view: LinearLayout, private val sub: TextView, private val titleView: TextView) {
    /** Rewrites the line under the title; "" hides it. [color] for a state (Ui.WARN / Ui.DANGER / Ui.OK). */
    fun sub(text: String, color: Int = Ui.MUTED) {
        sub.text = text
        sub.setTextColor(color)
        sub.visibility = if (text.isEmpty()) View.GONE else View.VISIBLE
    }

    var title: String
        get() = titleView.text.toString()
        set(v) { titleView.text = v }

    /** Shown or not (rows that belong to a choice above them). */
    var shown: Boolean
        get() = view.visibility == View.VISIBLE
        set(v) { view.visibility = if (v) View.VISIBLE else View.GONE }
}

/** A select row: the row, and a function that moves the selection without calling back. */
class OverlaySelect(val row: OverlayRow, val set: (Int) -> Unit)

private fun OverlayHost.titleText(title: String) = TextView(activity).apply {
    text = title
    setTextColor(Ui.TEXT)
    textSize = 15f
    typeface = Ui.MEDIUM
}

private fun OverlayHost.subText(sub: String) = TextView(activity).apply {
    text = sub
    setTextColor(Ui.MUTED)
    textSize = 12.5f
    setLineSpacing(0f, 1.12f)
    setPadding(0, dp(3), 0, 0)
    visibility = if (sub.isEmpty()) View.GONE else View.VISIBLE
}

/**
 * The head of a row: title (with [tag], e.g. "after a restart", as a quiet pill beside it) and the line under it on
 * the left, [control] on the right. Returns the head and the row object.
 */
private fun OverlayHost.head(title: String, sub: String, tag: String, control: View?): Triple<LinearLayout, TextView, TextView> {
    val t = titleText(title)
    val s = subText(sub)
    val texts = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        if (tag.isEmpty()) addView(t) else addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(t, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT, 0f))
            addView(ui.pill(tag), LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT).apply { leftMargin = dp(8) })
        })
        addView(s)
    }
    val head = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        minimumHeight = dp(52)
        addView(texts, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        if (control != null) addView(control, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT,
            LinearLayout.LayoutParams.WRAP_CONTENT).apply { leftMargin = dp(12) })
    }
    return Triple(head, s, t)
}

private fun OverlayHost.rowBox(): LinearLayout = LinearLayout(activity).apply {
    orientation = LinearLayout.VERTICAL
    setPadding(0, dp(6), 0, dp(6))
}

/** A plain row: title, line under it, an optional [control] at the right. */
fun OverlayHost.row(title: String, sub: String = "", control: View? = null, tag: String = ""): OverlayRow {
    val box = rowBox()
    val (head, s, t) = head(title, sub, tag, control)
    box.addView(head)
    units += box
    return OverlayRow(box, s, t)
}

/** The value field at the right of a select row: the chosen option and a chevron, on a tonal pill. */
private fun OverlayHost.valueField(): Pair<LinearLayout, TextView> {
    val value = TextView(activity).apply {
        setTextColor(Ui.TEXT)
        textSize = 13.5f
        typeface = Ui.MEDIUM
        maxLines = 1
        ellipsize = TextUtils.TruncateAt.END
        maxWidth = dp(170)
    }
    val field = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, dp(12).toFloat())
        setPadding(dp(12), dp(10), dp(10), dp(10))
        minimumHeight = dp(44)
        addView(value)
        addView(TextView(activity).apply {
            text = "▾"
            setTextColor(Ui.MUTED)
            textSize = 13f
            setPadding(dp(8), 0, 0, 0)
        })
        isClickable = true
    }
    return field to value
}

/**
 * A row with a select at the right: a tap opens the options in a small list floating under the field (over the page;
 * the rows below stay where they are). [enabled] greys an option out: it stays visible, a tap on it calls
 * [onDisabled] (to say why) instead of choosing it.
 */
fun OverlayHost.selectRow(
    title: String,
    sub: String,
    options: List<String>,
    selected: Int,
    tag: String = "",
    enabled: (Int) -> Boolean = { true },
    onDisabled: (Int) -> Unit = {},
    onSelect: (Int) -> Unit,
): OverlaySelect {
    val (field, value) = valueField()
    val box = rowBox()
    val (head, s, t) = head(title, sub, tag, field)
    val list = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(4), dp(4), dp(4), dp(4))
    }
    // The options float over the page next to the field (user, 2026-12-10: unfolding them inside the page pushed every
    // row below down). Not focusable: the game keeps its window's focus and full screen; a touch outside closes it.
    val popup = PopupWindow(ScrollView(activity).apply { addView(list) },
        ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, false).apply {
        isOutsideTouchable = true
        setBackgroundDrawable(RoundDrawable(Ui.SURFACE_HI, Ui.LINE, dp(1).toFloat(), dp(12).toFloat()))
        elevation = dp(10).toFloat()
    }
    field.addOnAttachStateChangeListener(object : View.OnAttachStateChangeListener {
        override fun onViewAttachedToWindow(v: View) {}
        override fun onViewDetachedFromWindow(v: View) { popup.dismiss() }
    })
    var current = selected
    lateinit var fill: () -> Unit
    fun fold(open: Boolean) {
        if (!open) { popup.dismiss(); return }
        if (popup.isShowing || field.windowToken == null) return
        list.measure(View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED),
            View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED))
        popup.width = maxOf(field.width, list.measuredWidth + dp(2), dp(180))
        popup.height = if (list.measuredHeight > dp(320)) dp(320) else ViewGroup.LayoutParams.WRAP_CONTENT
        popup.showAsDropDown(field, 0, dp(4), Gravity.END)
    }
    fill = {
        value.text = options.getOrNull(current) ?: ""
        list.removeAllViews()
        options.forEachIndexed { i, label ->
            val on = enabled(i)
            list.addView(TextView(activity).apply {
                text = label
                textSize = 14f
                typeface = if (i == current) Ui.MEDIUM else Ui.REGULAR
                setTextColor(when {
                    !on -> Ui.DIM
                    i == current -> Ui.ACCENT
                    else -> Ui.TEXT
                })
                if (i == current) background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dp(9).toFloat())
                setPadding(dp(12), dp(13), dp(12), dp(13))
                setOnClickListener {
                    if (!on) {
                        onDisabled(i)
                        return@setOnClickListener
                    }
                    current = i
                    fill()
                    fold(false)
                    onSelect(i)
                }
            })
        }
    }
    fill()
    // A tap on the field while the list is open first closes it as an outside touch: that tap must not open it again.
    var closedAt = 0L
    popup.setOnDismissListener { closedAt = android.os.SystemClock.uptimeMillis() }
    field.setOnClickListener {
        if (android.os.SystemClock.uptimeMillis() - closedAt < 300) return@setOnClickListener
        fold(!popup.isShowing)
    }
    box.addView(head)
    units += box
    return OverlaySelect(OverlayRow(box, s, t)) { sel ->
        current = sel
        fill()
    }
}

/**
 * A row with one button at the right that steps through [options] (the HUD's mode: user, 2026-12-10): it shows the
 * current one, a tap moves to the next.
 */
fun OverlayHost.cycleRow(title: String, sub: String, options: List<String>, selected: Int, onSelect: (Int) -> Unit): OverlayRow {
    var current = selected.coerceIn(0, options.size - 1)
    val button = TextView(activity).apply {
        text = options[current]
        setTextColor(Ui.ON_ACCENT)
        textSize = 13.5f
        typeface = Ui.MEDIUM
        gravity = Gravity.CENTER
        minWidth = dp(116)
        minimumHeight = dp(44)
        setPadding(dp(14), dp(10), dp(14), dp(10))
    }
    fun paint() {
        button.text = options[current]
        // "Off" is the quiet state; any other mode is on and carries the accent.
        val on = current != 0
        button.background = RoundDrawable(if (on) Ui.ACCENT else Ui.SURFACE_HI, 0, 0f, dp(12).toFloat())
        button.setTextColor(if (on) Ui.ON_ACCENT else Ui.MUTED)
    }
    paint()
    button.setOnClickListener {
        current = (current + 1) % options.size
        paint()
        onSelect(current)
    }
    return row(title, sub, button)
}

/** A row with a switch at the right; a tap anywhere on the row flips it. */
fun OverlayHost.switchRow(title: String, sub: String, checked: Boolean, tag: String = "", onChange: (Boolean) -> Unit): Pair<OverlayRow, Switch> {
    val sw = Switch(activity).apply {
        isChecked = checked
        thumbTintList = ColorStateList(arrayOf(intArrayOf(android.R.attr.state_checked), intArrayOf()),
            intArrayOf(Ui.ON_ACCENT, Ui.MUTED))
        trackTintList = ColorStateList(arrayOf(intArrayOf(android.R.attr.state_checked), intArrayOf()),
            intArrayOf(Ui.ACCENT, Ui.LINE))
        trackTintMode = android.graphics.PorterDuff.Mode.SRC_IN
        setOnCheckedChangeListener { _, v -> onChange(v) }
    }
    val r = row(title, sub, sw, tag)
    r.view.isClickable = true
    r.view.setOnClickListener { sw.toggle() }
    return r to sw
}

/**
 * A slider row: the title with the value at the right, the bar under them across the row. Values are min, min + step,
 * ... max; [onChange] gets every value while the thumb moves, [onDone] the last one when it is let go.
 */
fun OverlayHost.sliderRow(
    title: String,
    sub: String,
    min: Int,
    max: Int,
    value: Int,
    step: Int,
    format: (Int) -> String,
    onChange: (Int) -> Unit,
    onDone: (Int) -> Unit = {},
): Pair<OverlayRow, SeekBar> {
    val st = step.coerceAtLeast(1)
    val pos = ((value - min) / st).coerceIn(0, (max - min) / st)
    val valueText = TextView(activity).apply {
        text = format(min + pos * st)
        setTextColor(Ui.TEXT)
        textSize = 14f
        typeface = Ui.MEDIUM
    }
    val bar = SeekBar(activity).apply {
        this.max = (max - min) / st
        progress = pos
        progressTintList = ColorStateList.valueOf(Ui.ACCENT)
        thumbTintList = ColorStateList.valueOf(Ui.ACCENT)
        progressBackgroundTintList = ColorStateList.valueOf(Ui.DIM)
        // The bar itself is thin: the padding makes the strip that takes the thumb tall enough to hit.
        setPadding(paddingLeft, dp(12), paddingRight, dp(12))
        setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(sb: SeekBar, progress: Int, fromUser: Boolean) {
                valueText.text = format(min + progress * st)
                if (fromUser) onChange(min + progress * st)
            }
            override fun onStartTrackingTouch(sb: SeekBar) {}
            override fun onStopTrackingTouch(sb: SeekBar) { onDone(min + sb.progress * st) }
        })
    }
    val box = rowBox()
    val (head, s, t) = head(title, sub, "", valueText)
    head.minimumHeight = dp(40)
    box.addView(head)
    box.addView(bar, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
    units += box
    return OverlayRow(box, s, t) to bar
}

/** A view of its own as a row of the block (the layout list, the core grid, a log). */
fun OverlayHost.block(v: View) {
    val box = rowBox()
    box.addView(v)
    units += box
}

/** A section folded under its title (a debug tool): the panel remembers it was opened. Returns the content to fill. */
fun OverlayHost.foldRow(id: String, title: String): LinearLayout {
    val content = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
    block(ui.fold(title, content, id in state.unfolded) { state.fold(id, it) })
    return content
}
