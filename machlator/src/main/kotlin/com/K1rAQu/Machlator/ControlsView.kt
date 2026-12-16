package com.K1rAQu.Machlator

import android.content.Context
import android.graphics.Canvas
import android.graphics.DashPathEffect
import android.graphics.Paint
import android.graphics.Path
import android.graphics.PointF
import android.graphics.Rect
import android.graphics.RectF
import android.os.Build
import android.os.SystemClock
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.view.MotionEvent
import android.view.View
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min

/**
 * The on-screen controls of a game: one view that draws and runs whatever a [ControlProfile] describes.
 *
 * What fingers do is ControlsEngine (no Android in it): this view hands it the touches and the time, draws its items
 * with ControlPainter and passes its output on: a layout of the virtual controller feeds the runtime's GCController
 * (MachlatorJni.nativeSetGamepadState); keys and the mouse go out as AppKit events (nativeKey / nativeMouse*). A
 * keyboard-and-mouse layout has, like a mouse, two states picked by what the game does with its cursor
 * (nativeGetCursorMode):
 *  - gameplay (cursor locked): a swipe on the free part of the screen, or inside the layout's camera area, turns the
 *    camera (mouse deltas);
 *  - menus (cursor free): a finger is the cursor: tap = click, drag = drag with the left button, two fingers = wheel; or,
 *    in the mouse mode (LiveSettings.pointerMouse), it steers a pointer of its own ([pointerView]).
 * A layout may mix both kinds of controls; the kind of the profile decides only that free-screen behaviour.
 *
 * Editor ([editing] = true): touches no longer reach the game. One finger selects and drags a control (it lines up
 * with the screen's middle, with other controls and with a grid), the handle at its corner or a pinch changes its
 * size; the editor bar (ControlsEditor) adds, changes and removes controls. Every change is written into the
 * profile's elements; the owner saves the profiles.
 */
class ControlsView(ctx: Context) : View(ctx), ControlSink {
    private companion object {
        const val FADE_MS = 350L
        const val POLL_MS = 150L
        const val NUDGE_MS = 500L
        const val TICK_MS = 8L
        /** The editor's grid, layout units. */
        const val GRID_UNITS = 1f
    }

    val engine = ControlsEngine(this)
    private val painter = ControlPainter()

    var profile: ControlProfile? = null
        set(v) {
            field = v
            select(null)
            engine.setProfile(v)
            applyLayout()
        }

    /** The profile's elements changed (added, removed, restyled, reset): build the items again. */
    fun rebuild() {
        val sel = selected?.el
        engine.rebuild()
        selected = engine.items.firstOrNull { it.el === sel }
        applyLayout()
        onSelectionChanged?.invoke(selected)
    }

    /** A control's size, look or binding changed in the editor: lay out and draw again (the selection stays). */
    fun elementChanged() = applyLayout()

    /** Controls drawn and active. Off: only the gear and the keyboard button are left (a controller, or a keyboard and mouse, plays). */
    var controlsEnabled = true
        set(v) {
            if (field == v) return
            field = v
            engine.reset()
            engine.enabled = v
            wake()
            updatePointer()
        }

    /** The gear was tapped: GameActivity opens the settings panel. */
    var onGearTap: (() -> Unit)? = null

    /** The keyboard button was tapped: GameActivity shows or hides the Android keyboard. */
    var onKeyboardTap: (() -> Unit)? = null

    /** The "next layout" button was tapped: GameActivity puts the game's next layout on screen. */
    var onSwitchLayout: (() -> Unit)? = null

    /** The touch / mouse button was tapped: GameActivity switches the setting. */
    var onPointerMode: (() -> Unit)? = null

    /** Look sensitivity, percent (LiveSettings.lookSens). */
    var lookSens: Int
        get() = engine.lookSens
        set(v) { engine.lookSens = v }

    /** A free cursor: a pointer the finger steers instead of a cursor under the finger (LiveSettings.pointerMouse). */
    var pointerMouse: Boolean
        get() = engine.pointerMouse
        set(v) {
            if (engine.pointerMouse == v) return
            engine.pointerMouse = v
            updatePointer()
            invalidate()
        }

    /** Who takes the virtual controller's state: the game's controller, or the mouse and keys made of it (PadRouter). */
    var padOutput = PadOutput { buttons, lx, ly, rx, ry, lt, rt -> MachlatorJni.nativeSetGamepadState(buttons, lx, ly, rx, ry, lt, rt) }

    /** Speed of that pointer, percent (LiveSettings.pointerSpeed). */
    var pointerSpeed: Int
        get() = engine.pointerSpeed
        set(v) { engine.pointerSpeed = v }

    /**
     * The pointer of the mouse mode. A view of its own, the size of the arrow, moved by its translation: the controls are
     * not drawn again for every step of the finger, and their opacity and fading do not touch it.
     */
    val pointerView = PointerView(ctx)

    private var cursorHidden = false

    /** Puts the pointer where the engine has it; gone when the mouse mode is not at work. */
    private fun updatePointer() {
        val on = active && controlsEnabled && !editing && engine.steering && visibility == VISIBLE && width > 0
        if (!on) {
            if (pointerView.visibility != INVISIBLE) pointerView.visibility = INVISIBLE
            return
        }
        pointerView.setUnit(min(width, height) / 100f)
        pointerView.held = engine.mouseHeld
        val (x, y) = engine.pointerOnView()
        pointerView.placeTip(x + left, y + top)
        // The game hid the cursor (it draws its own, or wants none): ours stays, faint, so the finger knows where it is.
        pointerView.alpha = if (cursorHidden) 0.35f else 1f
        if (pointerView.visibility != VISIBLE) pointerView.visibility = VISIBLE
    }

    override fun onVisibilityChanged(changedView: View, visibility: Int) {
        super.onVisibilityChanged(changedView, visibility)
        updatePointer()
    }

    /** Size of every control, 0.6..1.4 of the layout's (LiveSettings.padScale). */
    var scale = 1f
        set(v) {
            val s = v.coerceIn(0.5f, 1.6f)
            if (field == s) return
            field = s
            applyLayout()
        }

    /** Vibration when a control takes a press: 0 off, 1 light, 2 strong (LiveSettings.padHaptics). */
    var hapticLevel = 1

    /**
     * Maps a point of this view to the game picture (0..1, origin top-left). GameActivity sets it from the surface's
     * place on screen (the picture can have bars); without it the whole view is the picture.
     */
    var toGame: ((Float, Float) -> PointF)? = null
        set(v) {
            field = v
            engine.toGame = v?.let { f -> { x: Float, y: Float -> f(x, y).let { p -> p.x to p.y } } }
        }

    /** The gyroscope's settings (LiveSettings.gyro*). */
    fun setGyro(mode: Int, sens: Int, invertX: Boolean, invertY: Boolean) {
        engine.gyroMode = mode
        engine.gyroSens = sens
        engine.gyroInvertX = invertX
        engine.gyroInvertY = invertY
        if (mode == ControlsEngine.GYRO_OFF) engine.gyro(0f, 0f, 0f)
    }

    /** The phone turned (GyroAim): aiming, when the gyroscope is on and the layout says it works now. */
    fun gyro(yawRight: Float, pitchUp: Float, dt: Float) {
        if (!active || editing) return
        engine.gyro(yawRight, pitchUp, dt)
    }

    // ---------------------------------------------------------------- what the engine sends

    override fun key(code: Int, down: Boolean) = MachlatorJni.nativeKey(code, down)
    override fun mouseButton(button: Int, down: Boolean) = MachlatorJni.nativeMouseButton(button, down)
    override fun mouseMove(dx: Float, dy: Float) = MachlatorJni.nativeMouseMove(dx, dy)
    override fun mouseMoveTo(nx: Float, ny: Float) = MachlatorJni.nativeMouseMoveTo(nx, ny)
    override fun mousePointer(nx: Float, ny: Float, dnx: Float, dny: Float) = MachlatorJni.nativeMousePointer(nx, ny, dnx, dny)
    override fun mouseScroll(dx: Float, dy: Float) = MachlatorJni.nativeMouseScroll(dx, dy)
    override fun pad(buttons: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float) =
        padOutput.state(buttons, lx, ly, rx, ry, lt, rt)

    override fun service(bind: ControlElement.Bind) {
        when (bind) {
            ControlElement.Bind.SETTINGS -> onGearTap?.invoke()
            ControlElement.Bind.KEYBOARD -> onKeyboardTap?.invoke()
            ControlElement.Bind.SWITCH_LAYOUT -> onSwitchLayout?.invoke()
            ControlElement.Bind.POINTER_MODE -> onPointerMode?.invoke()
            else -> {}
        }
    }

    private val vibrator: Vibrator? by lazy {
        val v = if (Build.VERSION.SDK_INT >= 31) {
            (context.getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as? VibratorManager)?.defaultVibrator
        } else {
            @Suppress("DEPRECATION")
            context.getSystemService(Context.VIBRATOR_SERVICE) as? Vibrator
        }
        v?.takeIf { it.hasVibrator() }
    }

    /** A short tick of the phone's vibrator, the way a key of the system keyboard answers. */
    override fun haptic() {
        if (hapticLevel <= 0 || editing) return
        val v = vibrator ?: return
        try {
            v.vibrate(VibrationEffect.createPredefined(
                if (hapticLevel >= 2) VibrationEffect.EFFECT_CLICK else VibrationEffect.EFFECT_TICK))
        } catch (_: RuntimeException) {
            // A vibrator the system took away: the press still counts.
        }
    }

    // ---------------------------------------------------------------- layout

    private fun applyLayout() {
        val w = width.toFloat()
        val h = height.toFloat()
        if (w <= 0f || h <= 0f) return
        engine.layout(w, h, scale)
        painter.unit = engine.unit
        // Edge swipes over the controls must reach them, not Android's back gesture.
        val m = 4 * engine.unit
        systemGestureExclusionRects = engine.items.filter { !it.isService && !it.isTouchpad }.take(24).map {
            Rect((it.cx - it.hw - m).toInt(), (it.cy - it.hh - m).toInt(), (it.cx + it.hw + m).toInt(), (it.cy + it.hh + m).toInt())
        }
        updatePointer()
        invalidate()
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        applyLayout()
    }

    // ---------------------------------------------------------------- mode (gameplay / menu) of a keyboard-and-mouse layout

    private var lastNudgeMs = 0L

    /** This view is on screen with a running game: polls the game's cursor mode and sends the keep-alive moves. */
    var active = false
        set(v) {
            if (field == v) return
            field = v
            engine.reset()
            removeCallbacks(poller)
            if (v && isAttachedToWindow) post(poller)
            updatePointer()
        }

    /** The mouse mode: the game moved its cursor itself, the pointer follows it before the next finger's move counts. */
    private fun followGameCursor() {
        // Controls out of sight (a connected mouse is in use): what the game does with its cursor is KeyboardMouse's to take.
        if (!engine.steering || !controlsEnabled) return
        val at = MachlatorJni.nativeTakeCursorWarp()
        if (at != -1L) engine.pointerWarped(Float.fromBits((at ushr 32).toInt()), Float.fromBits(at.toInt()))
    }

    private val poller = object : Runnable {
        override fun run() {
            if (!active) return
            if (engine.isKbm) {
                followGameCursor()
                val menu = MachlatorJni.nativeGetCursorMode() != 2
                if (menu != engine.menuMode) {
                    engine.changeMode(menu)
                    invalidate()
                }
                if (engine.steering) cursorHidden = MachlatorJni.nativeIsCursorHidden()
                // The game re-checks its cursor lock when the mouse moves. While nothing touches the screen, a zero
                // move now and then lets it say when a menu opened or closed by itself (cut-scene, load).
                val now = SystemClock.uptimeMillis()
                if (controlsEnabled && !editing && engine.pointerCount == 0 && now - lastNudgeMs >= NUDGE_MS) {
                    lastNudgeMs = now
                    MachlatorJni.nativeMouseMove(0f, 0f)
                }
            }
            updatePointer()
            postDelayed(this, POLL_MS)
        }
    }

    // ---------------------------------------------------------------- time: turbo, macros, sticks that move the mouse

    private var ticking = false
    private var lastLook = 0

    /** What decides the picture, as one number: a tick redraws only when it changed. */
    private fun lookOfState(): Int {
        var h = if (engine.hidden) 1 else 0
        if (engine.rmbArmed) h += 2
        for (it in engine.items) {
            h = h * 31 + (if (it.pressed) 1 else 0) + (if (it.latched) 2 else 0) + (if (it.running) 4 else 0) + (it.sector + 1) * 8 +
                (if (it.engaged) 64 else 0)
        }
        return h
    }

    private val ticker = object : Runnable {
        override fun run() {
            ticking = false
            if (!active || editing) return
            engine.tick(SystemClock.uptimeMillis())
            updatePointer()
            val look = lookOfState()
            if (look != lastLook) {
                lastLook = look
                invalidate()
            }
            schedule()
        }
    }

    private fun schedule() {
        if (ticking || !engine.busy) return
        ticking = true
        postDelayed(ticker, TICK_MS)
    }

    // ---------------------------------------------------------------- auto-hide / opacity

    /** Milliseconds without a touch before the controls fade out (0 = always visible). */
    var autoHideMs = 5000L
        set(v) {
            field = v
            wake()
        }

    /** Opacity of the visible controls, 0.2..1. */
    var baseAlpha = 0.8f
        set(v) {
            field = v.coerceIn(0.2f, 1f)
            if (!faded) alpha = field
        }

    // A faded view still works: the first touch acts and brings the picture back.
    private var faded = false
    private val fadeOut = Runnable {
        if (editing) return@Runnable
        faded = true
        animate().alpha(0f).setDuration(FADE_MS).start()
    }

    init {
        isClickable = true
        alpha = baseAlpha
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        wake()
        if (active) {
            removeCallbacks(poller)
            post(poller)
        }
    }

    override fun onDetachedFromWindow() {
        removeCallbacks(fadeOut)
        removeCallbacks(poller)
        removeCallbacks(ticker)
        ticking = false
        super.onDetachedFromWindow()
    }

    /** The window lost the focus (a system dialog, the notification shade): no "up" may come for what is held. */
    override fun onWindowFocusChanged(hasWindowFocus: Boolean) {
        super.onWindowFocusChanged(hasWindowFocus)
        if (!hasWindowFocus && !editing) reset()
    }

    /** Shows the controls now and restarts the auto-hide countdown (it only runs while no finger is down). */
    fun wake() {
        removeCallbacks(fadeOut)
        if (faded) {
            faded = false
            animate().cancel()
        }
        alpha = if (editing) 1f else baseAlpha
        if (!editing && autoHideMs > 0 && engine.pointerCount == 0) postDelayed(fadeOut, autoHideMs)
    }

    // ---------------------------------------------------------------- touches of the game

    private fun controlTouch(ev: MotionEvent) {
        val now = SystemClock.uptimeMillis()
        followGameCursor()
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                // The touches of this gesture come as the screen reports them, not gathered into one event per display
                // frame: a look or stick move reaches the game up to a frame sooner (until the last finger is up).
                requestUnbufferedDispatch(ev)
                // A first finger: nothing can still be held by an earlier one whose "up" never came.
                engine.syncPointers(IntArray(0), now)
                engine.pointerDown(ev.getPointerId(0), ev.x, ev.y, now)
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                val i = ev.actionIndex
                engine.pointerDown(ev.getPointerId(i), ev.getX(i), ev.getY(i), now)
            }
            MotionEvent.ACTION_MOVE -> {
                engine.syncPointers(IntArray(ev.pointerCount) { ev.getPointerId(it) }, now)
                for (i in 0 until ev.pointerCount) engine.pointerMove(ev.getPointerId(i), ev.getX(i), ev.getY(i), now)
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val i = ev.actionIndex
                engine.pointerUp(ev.getPointerId(i), ev.getX(i), ev.getY(i), now)
                if (ev.actionMasked == MotionEvent.ACTION_UP) engine.syncPointers(IntArray(0), now)
            }
            MotionEvent.ACTION_CANCEL -> engine.syncPointers(IntArray(0), now)
        }
        updatePointer()
        schedule()
    }

    /** Neutral state to the game: keys, buttons, latches and sticks released. */
    fun reset() {
        engine.reset()
        updatePointer()
        invalidate()
    }

    // ---------------------------------------------------------------- editor

    /** The selected control changed (null = none). */
    var onSelectionChanged: ((ControlsEngine.Item?) -> Unit)? = null
    /** A control is about to be moved or resized; the key names the gesture (EditHistory: one step per gesture). */
    var onBeforeEdit: ((String) -> Unit)? = null
    /** A control was moved or resized: the profile has unsaved changes. */
    var onEdited: (() -> Unit)? = null
    /** The selected control was tapped again without moving it: the editor opens its properties. */
    var onSelectedTap: ((ControlsEngine.Item) -> Unit)? = null
    /** The handle or a pinch finished changing a control's size. */
    var onResized: ((ControlsEngine.Item) -> Unit)? = null
    private var sized = false
    var selected: ControlsEngine.Item? = null
        private set
    /** Dragged controls line up with the screen's middle, with each other and with a grid. */
    var snap = true

    private enum class Gesture { NONE, DRAG, RESIZE, PINCH }
    private var gesture = Gesture.NONE
    private var dragPointer = -1
    private var dragDx = 0f
    private var dragDy = 0f
    private var downX = 0f
    private var downY = 0f
    private var moved = false
    private var wasSelected = false
    private var startHw = 0f
    private var startHh = 0f
    private var pinchStartDist = 0f
    private var guideX = Float.NaN
    private var guideY = Float.NaN

    var editing = false
        set(v) {
            if (field == v) return
            engine.reset()
            field = v
            painter.editing = v
            gesture = Gesture.NONE
            dragPointer = -1
            guideX = Float.NaN
            guideY = Float.NaN
            select(null)
            wake()
            updatePointer()
            invalidate()
        }

    private fun select(item: ControlsEngine.Item?) {
        selected = item
        onSelectionChanged?.invoke(item)
        invalidate()
    }

    fun selectElement(el: ControlElement?) = select(engine.items.firstOrNull { it.el === el })

    /** A circle, a fixed stick, a d-pad: one size for both sides. */
    private fun uniform(item: ControlsEngine.Item): Boolean =
        item.isDpad || (item.isStick && !item.isFloating) || (!item.isStick && !item.isTouchpad && item.el.shape == ControlElement.Shape.CIRCLE)

    private fun resize(item: ControlsEngine.Item, hw: Float, hh: Float) {
        val u = engine.unit
        val lo = ControlElement.MIN_HALF * u
        val hi = (if (item.el.isZone) ControlElement.MAX_ZONE_HALF else ControlElement.MAX_HALF) * u
        var w = hw.coerceIn(lo, min(hi, width / 2f))
        var h = hh.coerceIn(lo, min(hi, height / 2f))
        if (snap) {
            // Sizes in half units: two controls set by eye come out the same.
            w = (Math.round(w / u * 2f) / 2f * u).coerceAtLeast(lo)
            h = (Math.round(h / u * 2f) / 2f * u).coerceAtLeast(lo)
        }
        sized = true
        item.hw = w
        item.hh = if (uniform(item)) w else h
        engine.clampInside(item)
        engine.commit(item)
        engine.place(item)
        invalidate()
        onEdited?.invoke()
        onSelectionChanged?.invoke(item)
    }

    /** Editor bar: size of the selected control times [factor]. */
    fun scaleSelected(factor: Float) {
        selected?.let {
            onBeforeEdit?.invoke("size:${it.el.id}")
            // A step of the bar's buttons is smaller than the half-unit sizes snap to: no snapping here.
            val keep = snap
            snap = false
            resize(it, it.hw * factor, it.hh * factor)
            snap = keep
            sized = false
        }
    }

    enum class Align { CENTER_X, CENTER_Y, MIRROR }

    /** Editor bar: the selected control to the middle of the screen, or to the same place on the other side. */
    fun alignSelected(how: Align) {
        val s = selected ?: return
        onBeforeEdit?.invoke("align")
        when (how) {
            Align.CENTER_X -> s.cx = width / 2f
            Align.CENTER_Y -> s.cy = height / 2f
            Align.MIRROR -> s.cx = width - s.cx
        }
        engine.clampInside(s)
        engine.commit(s)
        engine.place(s)
        invalidate()
        onEdited?.invoke()
    }

    private fun handleX(s: ControlsEngine.Item) = min(s.cx + s.hw + engine.unit, width - 2.4f * engine.unit)
    private fun handleY(s: ControlsEngine.Item) = min(s.cy + s.hh + engine.unit, height - 2.4f * engine.unit)

    /** The control under a finger in the editor: things before the areas they stand on, the smaller area first. */
    private fun pick(x: Float, y: Float): ControlsEngine.Item? {
        val slack = engine.unit * 1.5f
        engine.items.lastOrNull { !it.el.isZone && it.hit(x, y, slack) }?.let { return it }
        return engine.items.filter { it.el.isZone && it.hit(x, y, 0f) }.minByOrNull { it.hw * it.hh }
    }

    private fun editTouch(ev: MotionEvent) {
        val u = engine.unit
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val x = ev.x
                val y = ev.y
                downX = x
                downY = y
                moved = false
                val s = selected
                if (s != null && hypot(x - handleX(s), y - handleY(s)) <= 3.4f * u) {
                    gesture = Gesture.RESIZE
                    dragPointer = ev.getPointerId(0)
                    startHw = s.hw
                    startHh = s.hh
                    return
                }
                val item = pick(x, y)
                wasSelected = item != null && item === selected
                if (item !== selected) select(item)
                if (item != null) {
                    gesture = Gesture.DRAG
                    dragPointer = ev.getPointerId(0)
                    dragDx = item.cx - x
                    dragDy = item.cy - y
                } else {
                    gesture = Gesture.NONE
                    dragPointer = -1
                }
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                val s = selected
                if (s != null && ev.pointerCount == 2) {
                    pinchStartDist = hypot(ev.getX(0) - ev.getX(1), ev.getY(0) - ev.getY(1)).coerceAtLeast(1f)
                    startHw = s.hw
                    startHh = s.hh
                    gesture = Gesture.PINCH
                    dragPointer = -1
                    moved = true
                    guideX = Float.NaN
                    guideY = Float.NaN
                    onBeforeEdit?.invoke("pinch:${s.el.id}")
                }
            }
            MotionEvent.ACTION_MOVE -> {
                val s = selected ?: return
                when (gesture) {
                    Gesture.PINCH -> if (ev.pointerCount >= 2) {
                        val k = hypot(ev.getX(0) - ev.getX(1), ev.getY(0) - ev.getY(1)) / pinchStartDist
                        resize(s, startHw * k, startHh * k)
                    }
                    Gesture.RESIZE -> {
                        val i = ev.findPointerIndex(dragPointer)
                        if (i < 0) return
                        val dx = ev.getX(i) - downX
                        val dy = ev.getY(i) - downY
                        if (!moved) {
                            if (hypot(dx, dy) < 0.5f * u) return
                            moved = true
                            onBeforeEdit?.invoke("resize:${s.el.id}")
                        }
                        // The handle is the box's lower right corner: half the finger's way goes to each half size.
                        if (uniform(s)) resize(s, startHw + (dx + dy) / 2f, startHw + (dx + dy) / 2f)
                        else resize(s, startHw + dx, startHh + dy)
                    }
                    Gesture.DRAG -> {
                        val i = ev.findPointerIndex(dragPointer)
                        if (i < 0) return
                        val x = ev.getX(i)
                        val y = ev.getY(i)
                        if (!moved) {
                            if (hypot(x - downX, y - downY) < 0.8f * u) return
                            moved = true
                            onBeforeEdit?.invoke("move:${s.el.id}")
                        }
                        var cx = x + dragDx
                        var cy = y + dragDy
                        guideX = Float.NaN
                        guideY = Float.NaN
                        if (snap) {
                            // Line up with what is on screen with it; an area lines up with areas, a thing with things.
                            val others = engine.items.filter { it !== s && it.el.isZone == s.el.isZone }
                                .map { ControlSnap.Box(it.cx, it.cy, it.hw, it.hh) }
                            val r = ControlSnap.snap(cx, cy, s.hw, s.hh, others, width.toFloat(), height.toFloat(), u, GRID_UNITS)
                            cx = r.cx
                            cy = r.cy
                            guideX = r.guideX
                            guideY = r.guideY
                        }
                        s.cx = cx
                        s.cy = cy
                        engine.clampInside(s)
                        engine.commit(s)
                        s.ox = s.cx
                        s.oy = s.cy
                        invalidate()
                        onEdited?.invoke()
                    }
                    Gesture.NONE -> {}
                }
            }
            MotionEvent.ACTION_POINTER_UP -> {
                // After a pinch the remaining finger does not drag: lift and touch again to move.
                if (gesture == Gesture.PINCH || ev.getPointerId(ev.actionIndex) == dragPointer) {
                    gesture = Gesture.NONE
                    dragPointer = -1
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val s = selected
                if (ev.actionMasked == MotionEvent.ACTION_UP && gesture == Gesture.DRAG && !moved && wasSelected && s != null) {
                    onSelectedTap?.invoke(s)
                }
                if (s != null && moved) {
                    engine.place(s)
                    onSelectionChanged?.invoke(s)
                    if (sized) onResized?.invoke(s)
                }
                sized = false
                gesture = Gesture.NONE
                dragPointer = -1
                guideX = Float.NaN
                guideY = Float.NaN
                invalidate()
            }
        }
    }

    override fun onTouchEvent(ev: MotionEvent): Boolean {
        if (editing) {
            editTouch(ev)
            return true
        }
        controlTouch(ev)
        // The countdown to the fade starts when the last finger leaves.
        wake()
        invalidate()
        return true
    }

    // ---------------------------------------------------------------- drawing

    private val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeCap = Paint.Cap.ROUND }
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val rect = RectF()

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val u = engine.unit
        if (editing) canvas.drawColor(0x66000000)
        painter.layerOn = engine.layerOn
        // Areas first, so the things standing on them are drawn over their outlines.
        for (pass in 0..1) {
            for (it in engine.items) {
                if ((pass == 0) != it.el.isZone) continue
                if (!editing && !engine.shown(it)) continue
                painter.draw(canvas, it, !editing && engine.active(it), engine.stickRadius(it))
            }
        }
        if (!editing) {
            for (it in engine.items) if (it.isWheel && it.pressed) painter.drawWheelRing(canvas, it)
            // Menus of a keyboard-and-mouse layout: where the cursor is (the game's own cursor image is not drawn here).
            if (engine.isKbm && engine.menuMode && !engine.steering && engine.cursorX >= 0f && SystemClock.uptimeMillis() < engine.cursorShownUntil) {
                stroke.pathEffect = null
                stroke.strokeWidth = 0.5f * u
                stroke.color = Ui.ACCENT
                canvas.drawCircle(engine.cursorX, engine.cursorY, 3.2f * u, stroke)
                canvas.drawCircle(engine.cursorX, engine.cursorY, 0.8f * u, stroke)
                postInvalidateDelayed(200L)
            }
            return
        }
        // The editor: every control in a box, the selected one in the accent with its size handle; guide lines while
        // a dragged control is in line with something.
        val dash = DashPathEffect(floatArrayOf(1.2f * u, 0.9f * u), 0f)
        for (it in engine.items) {
            if (it === selected || it.el.isZone) continue
            stroke.color = 0x66FFFFFF
            stroke.pathEffect = dash
            stroke.strokeWidth = max(0.24f * u, 1f)
            val m = 0.9f * u
            rect.set(it.cx - it.hw - m, it.cy - it.hh - m, it.cx + it.hw + m, it.cy + it.hh + m)
            canvas.drawRoundRect(rect, 1.6f * u, 1.6f * u, stroke)
        }
        stroke.pathEffect = null
        stroke.color = Ui.alpha(Ui.ACCENT, 0xB0)
        stroke.strokeWidth = max(0.22f * u, 1f)
        if (!guideX.isNaN()) canvas.drawLine(guideX, 0f, guideX, height.toFloat(), stroke)
        if (!guideY.isNaN()) canvas.drawLine(0f, guideY, width.toFloat(), guideY, stroke)
        val s = selected ?: return
        stroke.color = Ui.ACCENT
        stroke.strokeWidth = 0.5f * u
        val m = 0.9f * u
        rect.set(s.cx - s.hw - m, s.cy - s.hh - m, s.cx + s.hw + m, s.cy + s.hh + m)
        canvas.drawRoundRect(rect, 1.6f * u, 1.6f * u, stroke)
        val hx = handleX(s)
        val hy = handleY(s)
        fill.color = Ui.ACCENT
        canvas.drawCircle(hx, hy, 1.7f * u, fill)
        stroke.color = Ui.ON_ACCENT
        stroke.strokeWidth = 0.34f * u
        // Two short strokes: the corner grip.
        canvas.drawLine(hx - 0.7f * u, hy + 0.5f * u, hx + 0.5f * u, hy - 0.7f * u, stroke)
        canvas.drawLine(hx + 0.1f * u, hy + 0.7f * u, hx + 0.7f * u, hy + 0.1f * u, stroke)
    }
}

/** The arrow of the mouse mode ([ControlsView.pointerView]): white with a dark rim, in the accent while a button is held. */
class PointerView(ctx: Context) : View(ctx) {
    private var unit = 0f
    private var h = 0f
    private var rim = 0f
    private val path = Path()
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeJoin = Paint.Join.ROUND
        color = 0xE6101418.toInt()
    }

    var held = false
        set(v) {
            if (field == v) return
            field = v
            invalidate()
        }

    init {
        visibility = INVISIBLE
        importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_NO
    }

    /** One layout unit (1 % of the screen's short side) in pixels: the arrow is five of them tall. */
    fun setUnit(u: Float) {
        if (u == unit) return
        unit = u
        h = 5f * u
        rim = max(0.5f * u, 2f)
        stroke.strokeWidth = rim
        ControlPainter.pointerPath(path, rim, rim, h)
        requestLayout()
        invalidate()
    }

    /** The arrow's tip to a point of the parent. */
    fun placeTip(x: Float, y: Float) {
        translationX = x - rim
        translationY = y - rim
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) =
        setMeasuredDimension((h * 0.6f + rim * 2f).toInt() + 1, (h + rim * 2f).toInt() + 1)

    override fun onDraw(canvas: Canvas) {
        canvas.drawPath(path, stroke)
        fill.color = if (held) Ui.ACCENT else 0xFFFFFFFF.toInt()
        canvas.drawPath(path, fill)
    }
}
