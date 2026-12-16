package com.K1rAQu.Machlator

import android.annotation.SuppressLint
import android.content.Context
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.RippleDrawable
import android.os.Handler
import android.os.Looper
import android.text.Editable
import android.text.InputType
import android.text.TextWatcher
import android.util.TypedValue
import android.view.Gravity
import android.view.KeyEvent
import android.view.View
import android.view.ViewGroup
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputMethodManager
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.RadioButton
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.Spinner
import android.widget.TextView
import org.json.JSONArray
import org.json.JSONObject

/**
 * A window of AppKit controls a game shows before its picture (a launcher's options, an updater's sign-in): the runtime
 * describes it (runtime/frameworks/frameworks_controls.inl, set_ui_form_sink) and it is drawn here over the game's
 * surface; what the player does goes back as the clicks, text and choices the game's own code receives.
 *
 * What is typed into a password field goes to the game only: it is never logged, and the runtime never sends it back.
 */
object UiForms {
    private const val CLICK = 1
    private const val TEXT = 2
    private const val ENTER = 3
    private const val SELECT = 4
    private const val SLIDE = 5
    private const val SLIDE_END = 6

    private val main = Handler(Looper.getMainLooper())
    @Volatile private var host: Host? = null

    /** A form is on screen: keys and the mouse are its, not the game's. */
    @Volatile var isShown = false
        private set

    /** The view the forms are drawn in (over the surface, under the settings panel). [onShown]: one came or went. */
    fun host(context: Context, onShown: (Boolean) -> Unit): View {
        val h = Host(context, onShown)
        host = h
        return h.root
    }

    /** Before nativeRunGame: the runtime sends its forms here. */
    fun attach() = MachlatorJni.nativeSetUiFormSink(true)

    /** Called by the runtime on the game's main thread: the form as JSON, "" when none is on screen. */
    @JvmStatic
    fun uiForm(json: String) {
        main.post { host?.show(json) }
    }

    private fun send(id: Int, kind: Int, text: String = "", number: Double = 0.0) =
        MachlatorJni.nativeUiFormEvent(id, kind, text, number)

    private class Item(val kind: String, val view: View) {
        var quiet = false  // set while the form changes the view itself: no event goes back
        var selected = -2  // a list's item as the game has it (a Spinner reports its selection later, on its own)
        // Where the game put it, in points from the form's top left: the rows on screen are made from these.
        var x = 0f
        var y = 0f
        var w = 0f
        var h = 0f
    }

    /** One line of the form on screen: the items the game put side by side. */
    private class Row(var top: Float, var bottom: Float) {
        val members = ArrayList<Item>()
    }

    /**
     * The form fills the screen, upright or turned. Up to 0.4.4 its items stood where the game put them, scaled to the
     * screen, with text no smaller than 10 dp: on an upright phone a launcher of 880 x 540 points got 1.2 pixels a point,
     * so its text was twice the size of its boxes and cut off (Path of Exile's "Lang:", "Launch" and the download status).
     * Now the items go in rows, in the game's order: a row is the items that stand side by side in the game's window; in
     * it, fields, lists, bars and wide labels share the width as they did there, buttons and short labels take what their
     * text needs, and every row is as tall as its text. A row too crowded for the screen puts its items one under another.
     * Text sizes are the game's, read as sp. Turning the phone lays the rows out again; the views stay (what is typed stays).
     */
    private class Host(val context: Context, val onShown: (Boolean) -> Unit) {
        val density = context.resources.displayMetrics.density
        val root = FrameLayout(context).apply {
            setBackgroundColor(Color.rgb(14, 16, 20))
            visibility = View.GONE
            isClickable = true  // touches stay with the form, not the game's controls under it
            isFocusable = true
        }
        private val scroll = ScrollView(context).apply { isFillViewport = true }
        private val page = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER
        }
        private val title = TextView(context).apply {
            setTextColor(Color.WHITE)
            setTypeface(Typeface.DEFAULT, Typeface.BOLD)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 20f)
            gravity = Gravity.CENTER
        }
        private val card = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            background = GradientDrawable().apply {
                setColor(Color.rgb(30, 32, 38))
                setStroke(dp(1), Color.rgb(48, 50, 58))
                cornerRadius = dp(16).toFloat()
            }
        }
        private val items = HashMap<Int, Item>()
        private var shape = ""
        private var arranged = ""
        private var formW = 1f
        private var formH = 1f

        init {
            page.addView(title, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
            page.addView(card, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
            scroll.addView(page, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
            root.addView(scroll, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
            // The phone turned (or the window changed width): the rows again. Not for a change of height alone: the keyboard
            // coming up while a field is typed in would take the field away from under the fingers.
            root.addOnLayoutChangeListener { _, l, _, r, _, oldL, _, oldR, _ ->
                if (isShown && r - l != oldR - oldL) root.post { arrange(force = true) }
            }
        }

        fun dp(v: Int) = (v * density + 0.5f).toInt()

        fun show(json: String) {
            if (json.isEmpty()) {
                hide()
                return
            }
            val form = runCatching { JSONObject(json) }.getOrNull() ?: return
            val w = form.optDouble("w", 0.0).toFloat()
            val h = form.optDouble("h", 0.0).toFloat()
            if (w <= 0f || h <= 0f) return
            formW = w
            formH = h
            val name = form.optString("title")
            val newShape = "$name|$w|$h"
            if (newShape != shape) {
                shape = newShape
                clearItems()
            }
            title.text = name.ifEmpty { tr("The game asks", "Игра спрашивает", "Гра питає") }
            val list = form.optJSONArray("items") ?: JSONArray()
            val seen = HashSet<Int>()
            for (i in 0 until list.length()) {
                val o = list.optJSONObject(i) ?: continue
                val id = o.optInt("id")
                seen += id
                val kind = o.optString("k")
                var item = items[id]
                if (item == null || item.kind != kind) {
                    item?.let { detach(it.view) }
                    item = Item(kind, make(id, kind))
                    items[id] = item
                }
                item.x = o.optDouble("x").toFloat()
                item.y = o.optDouble("y").toFloat()
                item.w = o.optDouble("w").toFloat()
                item.h = o.optDouble("h").toFloat()
                update(item, o)
            }
            for (id in items.keys.filter { it !in seen }) items.remove(id)?.let { detach(it.view) }
            arrange(force = false)
            if (!isShown) {
                isShown = true
                root.visibility = View.VISIBLE
                android.util.Log.i("MLR_FW", "Form shown: '${name}', ${list.length()} items")
                onShown(true)
            }
        }

        fun hide() {
            if (!isShown) return
            isShown = false
            root.visibility = View.GONE
            clearItems()
            shape = ""
            (context.getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager)?.hideSoftInputFromWindow(root.windowToken, 0)
            android.util.Log.i("MLR_FW", "Form hidden")
            onShown(false)
        }

        private fun detach(v: View) {
            (v.parent as? ViewGroup)?.removeView(v)
        }

        private fun clearItems() {
            for (item in items.values) detach(item.view)
            items.clear()
            card.removeAllViews()
            arranged = ""
        }

        // Takes a share of its row's width (as wide as it was in the game's window) rather than what its text needs.
        private fun flexible(item: Item, alone: Boolean): Boolean = when (item.kind) {
            "label" -> alone || item.w >= 0.4f * formW
            "button", "check", "radio" -> false
            else -> true
        }

        // Rows from the items' places (the views stay; only their parents and sizes change). `force`: the screen changed.
        private fun arrange(force: Boolean) {
            val widthPx = root.width.takeIf { it > 0 } ?: context.resources.displayMetrics.widthPixels
            // The screen's height, not the view's: the keyboard makes the view shorter while a field is typed in.
            val heightPx = context.resources.displayMetrics.heightPixels
            val short = heightPx < dp(480)  // a phone held sideways: less air above and below
            val side = dp(if (widthPx > dp(600)) 24 else 12)
            val cardW = minOf(widthPx - 2 * side, dp(960))
            val inner = cardW - 2 * dp(16)
            val key = buildString {
                append(cardW).append('x').append(heightPx)
                for ((id, it) in items.toSortedMap()) {
                    append('|').append(id).append(it.kind).append(it.x.toInt()).append(',').append(it.y.toInt())
                        .append(',').append(it.w.toInt()).append(',').append(it.h.toInt())
                }
            }
            if (!force && key == arranged) return
            arranged = key
            val focused = root.findFocus()
            for (item in items.values) detach(item.view)
            card.removeAllViews()
            page.setPadding(side, dp(if (short) 8 else 20), side, dp(if (short) 8 else 20))
            title.setPadding(0, 0, 0, dp(if (short) 8 else 14))
            title.visibility = if (title.text.isNullOrEmpty()) View.GONE else View.VISIBLE
            for (v in listOf(title, card)) {
                v.layoutParams = (v.layoutParams as LinearLayout.LayoutParams).apply {
                    width = cardW
                    gravity = Gravity.CENTER_HORIZONTAL
                }
            }
            val pad = dp(if (short) 12 else 16)
            card.setPadding(dp(16), pad, dp(16), pad)

            // Rows: an item joins a row it stands beside (half its height in common, no more than a third of its width over
            // another item of the row: a label over a progress bar gets a row of its own). Separators and text areas: alone.
            val rows = ArrayList<Row>()
            for (item in items.values.sortedWith(compareBy({ it.y }, { it.x }))) {
                val ih = item.h.coerceAtLeast(1f)
                val solo = item.kind == "sep" || item.kind == "text"
                var row: Row? = null
                if (!solo) {
                    for (r in rows.asReversed()) {
                        if (r.members.any { it.kind == "sep" || it.kind == "text" }) continue
                        val common = minOf(r.bottom, item.y + ih) - maxOf(r.top, item.y)
                        if (common < 0.5f * minOf(r.bottom - r.top, ih)) continue
                        val over = r.members.any { m ->
                            minOf(m.x + m.w, item.x + item.w) - maxOf(m.x, item.x) > 0.3f * minOf(m.w, item.w).coerceAtLeast(1f)
                        }
                        if (over) continue
                        row = r
                        break
                    }
                }
                val target = row ?: Row(item.y, item.y + ih).also { rows += it }
                target.top = minOf(target.top, item.y)
                target.bottom = maxOf(target.bottom, item.y + ih)
                target.members += item
            }
            rows.sortBy { it.top }
            rows.forEachIndexed { index, r ->
                val members = r.members.sortedBy { it.x }
                val alone = members.size == 1
                val stacked = members.size > 1 && inner / members.size < dp(96)
                val anyFlexible = members.any { flexible(it, alone) }
                // Buttons alone in a row keep their side of the game's window (OK at the right, Help at the left).
                val centre = members.map { it.x + it.w / 2f }.average().toFloat() / formW
                val along = when {
                    anyFlexible || stacked -> Gravity.START
                    centre > 0.62f -> Gravity.END
                    centre < 0.38f -> Gravity.START
                    else -> Gravity.CENTER_HORIZONTAL
                }
                val line = LinearLayout(context).apply {
                    orientation = if (stacked) LinearLayout.VERTICAL else LinearLayout.HORIZONTAL
                    gravity = (if (stacked) Gravity.TOP else Gravity.CENTER_VERTICAL) or along
                }
                members.forEachIndexed { i, item ->
                    val height = when (item.kind) {
                        "sep" -> dp(1)
                        "progress" -> dp(8)
                        "text" -> (item.h / formH * heightPx).toInt().coerceIn(dp(120), maxOf(dp(120), heightPx / 2))
                        else -> ViewGroup.LayoutParams.WRAP_CONTENT
                    }
                    val lp = when {
                        stacked -> LinearLayout.LayoutParams(
                            if (item.kind == "check" || item.kind == "radio") ViewGroup.LayoutParams.WRAP_CONTENT
                            else ViewGroup.LayoutParams.MATCH_PARENT, height)
                        flexible(item, alone) -> LinearLayout.LayoutParams(0, height, item.w.coerceAtLeast(1f))
                        else -> LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, height)
                    }
                    if (i > 0) {
                        if (stacked) lp.topMargin = dp(6) else lp.marginStart = dp(12)
                    }
                    line.addView(item.view, lp)
                }
                card.addView(line, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                    if (index > 0) topMargin = dp(if (short) 8 else 12)
                })
            }
            if (focused != null && focused.parent != null) focused.requestFocus()
            if (layoutsLogged < 6) {
                layoutsLogged++
                root.postDelayed({ logLayout(rows) }, 400)
            }
        }

        private var layoutsLogged = 0

        // What the player has on screen, once it is laid out: the form's view, the card and every item's size in pixels
        // (0.4.5: "nothing shows in the window" with no way to tell from the log whether the items were there).
        private fun logLayout(rows: List<Row>) {
            val parent = root.parent as? ViewGroup
            val text = buildString {
                append("Form on screen: view ").append(root.width).append('x').append(root.height)
                append(if (root.visibility == View.VISIBLE) " visible" else " not visible")
                if (parent != null) append(", child ").append(parent.indexOfChild(root) + 1).append(" of ").append(parent.childCount)
                append("; card ").append(card.width).append('x').append(card.height).append(" at y ").append(card.top)
                append("; ").append(rows.size).append(" rows: ")
                rows.forEachIndexed { i, r ->
                    if (i > 0) append(" / ")
                    r.members.sortedBy { it.x }.forEachIndexed { j, item ->
                        if (j > 0) append(", ")
                        append(item.kind).append(' ').append(item.view.width).append('x').append(item.view.height)
                        if (item.view.visibility != View.VISIBLE) append(" hidden")
                    }
                }
            }
            MachlatorJni.nativeLogLine(text)
        }

        // The game's size in points, read as sp (13 points, the AppKit default, become 15 sp).
        private fun styleText(v: TextView, o: JSONObject, base: Float = 13f) {
            val sp = (o.optDouble("fs", base.toDouble()).toFloat() * 15f / 13f).coerceIn(12f, 28f)
            v.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp)
            v.setTypeface(Typeface.DEFAULT, if (o.optInt("b") == 1) Typeface.BOLD else Typeface.NORMAL)
        }

        private fun rounded(color: Int, radius: Int, stroke: Int = 0) = GradientDrawable().apply {
            setColor(color)
            cornerRadius = dp(radius).toFloat()
            if (stroke != 0) setStroke(dp(1), stroke)
        }

        @SuppressLint("SetTextI18n")
        private fun make(id: Int, kind: String): View = when (kind) {
            "label" -> TextView(context).apply {
                setTextColor(Color.rgb(226, 228, 234))
                gravity = Gravity.CENTER_VERTICAL
                setLineSpacing(0f, 1.1f)
            }
            "field", "secure" -> EditText(context).apply {
                setSingleLine(true)
                setTextColor(Color.WHITE)
                setHintTextColor(Color.rgb(130, 132, 140))
                setPadding(dp(12), dp(8), dp(12), dp(8))
                minHeight = dp(48)
                minimumHeight = dp(48)
                inputType = if (kind == "secure") InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
                else InputType.TYPE_CLASS_TEXT
                imeOptions = EditorInfo.IME_ACTION_DONE or EditorInfo.IME_FLAG_NO_EXTRACT_UI
                background = rounded(Color.rgb(20, 21, 26), 10, Color.rgb(78, 80, 90))
                addTextChangedListener(object : TextWatcher {
                    override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) {}
                    override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) {}
                    override fun afterTextChanged(s: Editable?) {
                        if (items[id]?.quiet != true) send(id, TEXT, s?.toString() ?: "")
                    }
                })
                setOnEditorActionListener { v, action, event ->
                    val enter = action == EditorInfo.IME_ACTION_DONE ||
                        (event != null && event.keyCode == KeyEvent.KEYCODE_ENTER && event.action == KeyEvent.ACTION_DOWN)
                    if (enter) send(id, ENTER, v.text?.toString() ?: "")
                    enter
                }
            }
            "button" -> Button(context).apply {
                isAllCaps = false
                setPadding(dp(18), dp(8), dp(18), dp(8))
                minHeight = dp(48)
                minimumHeight = dp(48)
                minWidth = dp(96)
                minimumWidth = dp(96)
                stateListAnimator = null
                setOnClickListener { send(id, CLICK) }
            }
            "check" -> CheckBox(context).apply {
                setTextColor(Color.rgb(226, 228, 234))
                buttonTintList = ColorStateList.valueOf(Color.rgb(64, 156, 255))
                minHeight = dp(40)
                setOnCheckedChangeListener { _, on -> if (items[id]?.quiet != true) send(id, CLICK, number = if (on) 1.0 else 0.0) }
            }
            "radio" -> RadioButton(context).apply {
                setTextColor(Color.rgb(226, 228, 234))
                buttonTintList = ColorStateList.valueOf(Color.rgb(64, 156, 255))
                minHeight = dp(40)
                setOnClickListener { send(id, CLICK, number = 1.0) }
            }
            "popup", "combo" -> Spinner(context, Spinner.MODE_DROPDOWN).apply {
                background = rounded(Color.rgb(46, 48, 56), 10, Color.rgb(78, 80, 90))
                minimumHeight = dp(48)
                setPopupBackgroundDrawable(rounded(Color.rgb(40, 42, 50), 10))
                onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                    override fun onItemSelected(parent: AdapterView<*>?, view: View?, position: Int, rowId: Long) {
                        (view as? TextView)?.setTextColor(Color.WHITE)
                        val item = items[id] ?: return
                        if (position == item.selected) return  // what the game chose itself
                        item.selected = position
                        send(id, SELECT, number = position.toDouble())
                    }
                    override fun onNothingSelected(parent: AdapterView<*>?) {}
                }
            }
            "slider" -> SeekBar(context).apply {
                setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                    override fun onProgressChanged(bar: SeekBar, progress: Int, fromUser: Boolean) {
                        if (fromUser && items[id]?.quiet != true) send(id, SLIDE, number = sliderValue(bar, progress))
                    }
                    override fun onStartTrackingTouch(bar: SeekBar) {}
                    override fun onStopTrackingTouch(bar: SeekBar) = send(id, SLIDE_END, number = sliderValue(bar, bar.progress))
                })
            }
            "progress" -> ProgressBar(context, null, android.R.attr.progressBarStyleHorizontal).apply {
                progressTintList = ColorStateList.valueOf(Color.rgb(64, 156, 255))
                progressBackgroundTintList = ColorStateList.valueOf(Color.rgb(60, 62, 72))
            }
            "text" -> ScrollView(context).apply {
                addView(TextView(context).apply {
                    setTextColor(Color.rgb(220, 220, 224))
                    setTextIsSelectable(true)
                    setPadding(dp(10), dp(8), dp(10), dp(8))
                })
                background = rounded(Color.rgb(20, 21, 26), 10, Color.rgb(62, 64, 74))
            }
            "sep" -> View(context).apply { setBackgroundColor(Color.rgb(62, 64, 74)) }
            else -> View(context)
        }

        // The slider's range in the game's units: min / max from its tag, steps of its tick marks when only they count.
        private fun sliderValue(bar: SeekBar, progress: Int): Double {
            val r = bar.tag as? DoubleArray ?: return progress.toDouble()
            return r[0] + (r[1] - r[0]) * progress / bar.max.coerceAtLeast(1)
        }

        // What the item shows; where it goes is arrange()'s.
        private fun update(item: Item, o: JSONObject) {
            val v = item.view
            v.isEnabled = o.optInt("en", 1) == 1
            v.alpha = if (v.isEnabled || item.kind == "label" || item.kind == "text") 1f else 0.45f
            val text = o.optString("t")
            item.quiet = true
            try {
                when (item.kind) {
                    "label" -> (v as TextView).apply {
                        this.text = text
                        styleText(this, o)
                        gravity = Gravity.CENTER_VERTICAL or when (o.optInt("al")) {
                            1 -> Gravity.END
                            2 -> Gravity.CENTER_HORIZONTAL
                            else -> Gravity.START
                        }
                    }
                    "field", "secure" -> (v as EditText).apply {
                        styleText(this, o)
                        hint = o.optString("ph")
                        // The runtime's text, unless the player is typing here (a password field's is never sent).
                        if (item.kind == "field" && !hasFocus() && this.text.toString() != text) setText(text)
                    }
                    "button", "check", "radio" -> (v as TextView).apply {
                        this.text = text
                        styleText(this, o)
                        if (item.kind == "button") {
                            val default = o.optInt("def") == 1
                            if (tag != default) {
                                tag = default
                                val shape = rounded(if (default) Color.rgb(10, 110, 230) else Color.rgb(58, 60, 70), 12)
                                background = RippleDrawable(ColorStateList.valueOf(Color.argb(60, 255, 255, 255)), shape, null)
                            }
                            setTextColor(Color.WHITE)
                            setTypeface(Typeface.DEFAULT, Typeface.BOLD)
                        }
                        if (v is CheckBox) v.isChecked = o.optInt("s") != 0
                        if (v is RadioButton) v.isChecked = o.optInt("s") != 0
                    }
                    "popup", "combo" -> (v as Spinner).apply {
                        val arr = o.optJSONArray("items") ?: JSONArray()
                        val names = (0 until arr.length()).map { arr.optString(it) }
                        @Suppress("UNCHECKED_CAST")
                        val old = adapter as? ArrayAdapter<String>
                        if (old == null || old.count != names.size || (0 until old.count).any { old.getItem(it) != names[it] }) {
                            adapter = ArrayAdapter(context, android.R.layout.simple_spinner_item, names).apply {
                                setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item)
                            }
                        }
                        val sel = o.optInt("sel", -1)
                        item.selected = if (sel in names.indices) sel else 0  // a Spinner always shows its first item
                        if (sel in names.indices && selectedItemPosition != sel) setSelection(sel, false)
                    }
                    "slider" -> (v as SeekBar).apply {
                        val lo = o.optDouble("min", 0.0)
                        val hi = o.optDouble("max", 1.0)
                        val ticks = o.optInt("ticks")
                        val steps = if (ticks > 1 && o.optInt("tonly") == 1) ticks - 1 else 1000
                        tag = doubleArrayOf(lo, hi)
                        max = steps
                        val value = o.optDouble("v", lo)
                        if (!isPressed) progress = if (hi != lo) (((value - lo) / (hi - lo)) * steps).toInt().coerceIn(0, steps) else 0
                    }
                    "progress" -> (v as ProgressBar).apply {
                        val ind = o.optInt("ind") == 1
                        isIndeterminate = ind
                        if (!ind) {
                            val lo = o.optDouble("min", 0.0)
                            val hi = o.optDouble("max", 100.0)
                            max = 1000
                            progress = if (hi != lo) (((o.optDouble("v", lo) - lo) / (hi - lo)) * 1000).toInt().coerceIn(0, 1000) else 0
                        }
                    }
                    "text" -> ((v as ScrollView).getChildAt(0) as TextView).apply {
                        if (this.text.toString() != text) this.text = text
                        styleText(this, o, 12f)
                    }
                }
            } finally {
                main.post { item.quiet = false }  // after the listeners the changes above set off
            }
        }
    }
}
