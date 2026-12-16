package com.K1rAQu.Machlator

import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.atan2
import kotlin.math.hypot
import kotlin.math.min
import kotlin.math.pow

// What the on-screen controls do with fingers, without an Android class: ControlsView hands the touches of a
// MotionEvent and the time to ControlsEngine and draws what it reports; the engine sends keys, mouse and controller
// state to a ControlSink (the runtime, through MachlatorJni). The PC test (tests/test_controls) drives the same code
// with a recording sink.

/** Where the controls' output goes. */
interface ControlSink {
    fun key(code: Int, down: Boolean)
    fun mouseButton(button: Int, down: Boolean)
    fun mouseMove(dx: Float, dy: Float)
    /** The cursor to a point of the game picture, 0..1 from its top left. */
    fun mouseMoveTo(nx: Float, ny: Float)
    /**
     * The mouse mode's pointer at a point of the game picture, and how far the mouse itself went in parts of the picture:
     * at an edge the pointer stays and the mouse goes on, so a game that turns its camera by the motion keeps turning.
     */
    fun mousePointer(nx: Float, ny: Float, dnx: Float, dny: Float)
    fun mouseScroll(dx: Float, dy: Float)
    fun pad(buttons: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float)
    /** A control took a press: the light vibration, when the player has it on. */
    fun haptic()
    /** A service button was tapped: SETTINGS, KEYBOARD, SWITCH_LAYOUT or POINTER_MODE (hiding the controls is the engine's own). */
    fun service(bind: ControlElement.Bind)
}

object ControlMath {
    /**
     * How far a stick is deflected for the game, 0..1, when the finger is [len] (0..1) from its centre: nothing inside
     * the dead zone, then the rest of the range bent by the response exponent ([curvePct] / 100; 1 = straight).
     */
    fun response(len: Float, deadPct: Int, curvePct: Int): Float {
        val d = deadPct.coerceIn(0, 60) / 100f
        if (len <= d) return 0f
        val t = ((len - d) / (1f - d)).coerceIn(0f, 1f)
        val e = curvePct.coerceIn(50, 300) / 100f
        return if (e == 1f) t else t.toDouble().pow(e.toDouble()).toFloat()
    }

    /**
     * The mouse mode: how far the pointer goes for a finger's way at [speed] (short sides of the screen per second).
     * A slow finger is exact (a little less than its own way), a quick one crosses the screen in one swipe.
     */
    fun pointerGain(speed: Float): Float {
        val t = ((speed - 0.3f) / 2.2f).coerceIn(0f, 1f)
        return 0.85f + 1.65f * t
    }

    /** The sector (0 = up, clockwise) of [n] that the offset (dx right, dy down) points into. */
    fun sector(dx: Float, dy: Float, n: Int): Int {
        if (n <= 0) return -1
        val step = 2.0 * PI / n
        var a = atan2(dx.toDouble(), -dy.toDouble()) + step / 2.0
        if (a < 0) a += 2.0 * PI
        return (a / step).toInt().coerceIn(0, n - 1)
    }
}

/** The editor's snapping: a dragged control lines up with the screen's middle, with other controls, or with a grid. */
object ControlSnap {
    class Box(val cx: Float, val cy: Float, val hw: Float, val hh: Float)

    /** The place to use, and the guide lines to draw (NaN: none on that axis). */
    class Result(val cx: Float, val cy: Float, val guideX: Float, val guideY: Float)

    /** The anchor a place belongs to, as ControlsEngine.commit picks it: the near edge or the middle. */
    private fun anchor(c: Float, size: Float): Float = if (c < size / 3f) 0f else if (c > size * 2f / 3f) size else size / 2f

    private fun axis(c: Float, half: Float, size: Float, others: List<Float>, otherHalves: List<Float>, unit: Float, grid: Float): Pair<Float, Float> {
        val reach = 1.3f * unit
        var best = Float.NaN
        var bestGuide = Float.NaN
        var bestDist = reach
        fun offer(target: Float, guide: Float) {
            val d = abs(target - c)
            if (d < bestDist) {
                bestDist = d
                best = target
                bestGuide = guide
            }
        }
        offer(size / 2f, size / 2f)
        for (i in others.indices) {
            val o = others[i]
            val oh = otherHalves[i]
            offer(o, o)                                 // centre on centre
            offer(o - oh + half, o - oh)                // near edges in line
            offer(o + oh - half, o + oh)                // far edges in line
        }
        if (!best.isNaN()) return best to bestGuide
        if (grid <= 0f) return c to Float.NaN
        // The grid counts from the control's anchor, so both halves of the screen share it mirrored.
        val a = anchor(c, size)
        return (a + Math.round((c - a) / grid) * grid) to Float.NaN
    }

    /**
     * [cx], [cy]: where the finger put the control; [others]: the controls to line up with; [gridUnits]: the grid's
     * step in units (0 = no grid).
     */
    fun snap(cx: Float, cy: Float, hw: Float, hh: Float, others: List<Box>, w: Float, h: Float, unit: Float, gridUnits: Float): Result {
        val (x, gx) = axis(cx, hw, w, others.map { it.cx }, others.map { it.hw }, unit, gridUnits * unit)
        val (y, gy) = axis(cy, hh, h, others.map { it.cy }, others.map { it.hh }, unit, gridUnits * unit)
        return Result(x, y, gx, gy)
    }
}

class ControlsEngine(private val sink: ControlSink) {
    companion object {
        const val CLICK_DELAY_MS = 80L
        /** Stick deflection that presses a key of a key stick. */
        const val KEY_THRESHOLD = 0.38f
        /** Look: a swipe across the screen's short side is this many mouse points at 100 % sensitivity. */
        const val LOOK_POINTS_PER_SHORT_SIDE = 600f
        /** A mouse stick at full deflection: mouse points per second at 100 % sensitivity. */
        const val MOUSE_STICK_POINTS_PER_SEC = 560f
        /** A swipe that turns the camera through a stick: this many look points per second is full deflection. */
        const val SWIPE_FULL_SPEED = 1500f
        /** Games ignore a stick near its centre; a slow swipe starts above that so it still turns the camera. */
        const val SWIPE_MIN_OUT = 0.16f
        /** How far a finger moves off an aim button's touch point before it starts turning the camera, units. */
        const val AIM_SLOP_UNITS = 0.7f
        /** The largest radius of a floating stick, units. */
        const val FLOAT_RADIUS_UNITS = 13f
        /** Gyroscope: mouse points per radian, and the rate (rad/s) that is a full stick, at 100 %. */
        const val GYRO_POINTS_PER_RAD = 900f
        const val GYRO_FULL_RATE = 2.4f
        const val GYRO_NOISE = 0.012f
        /** The mouse mode: a touch no longer than this that stays within [TAP_SLOP_UNITS] is a click. */
        const val TAP_MS = 250L
        const val TAP_SLOP_UNITS = 2f
        /** The mouse mode: the pointer starts to move when the finger has gone this far, units. */
        const val STEER_SLOP_UNITS = 0.7f
        /** The mouse mode: a touch this soon after a click, near it, holds the button: double click, or drag. */
        const val DRAG_AGAIN_MS = 220L
        const val DRAG_AGAIN_UNITS = 15f
        /** The mouse mode: a second finger down for no longer than this is a right click. */
        const val PAIR_TAP_MS = 300L
        /** How long the button of a click is down: a game that asks once a frame sees it. */
        const val CLICK_MS = 40
        const val GYRO_OFF = 0
        const val GYRO_MARKED = 1
        const val GYRO_ALWAYS = 2
    }

    /** A control as it is on this screen: the element plus its place in pixels and its state. */
    class Item(val el: ControlElement) {
        var cx = 0f
        var cy = 0f
        var hw = 0f
        var hh = 0f
        var pressed = false
        var latched = false
        var pointer = -1
        /** A stick: the finger's offset from its centre, -1..1 (+y up); the centre itself (a floating stick's moves). */
        var nx = 0f
        var ny = 0f
        var ox = 0f
        var oy = 0f
        /** A radial menu: the sector under the finger (-1 = none, the middle). */
        var sector = -1
        /** A macro in sequence is playing. */
        var running = false
        internal var downX = 0f
        internal var downY = 0f
        internal var lastX = 0f
        internal var lastY = 0f
        internal var aiming = false
        internal var pressedAt = 0L
        /** How the press now held lets go (a tap-on / tap-off mouse button is a plain one under the mouse mode's pointer). */
        internal var pressAs = ControlElement.Press.HOLD
        internal val held = ArrayList<ControlAction>()
        internal val dirs = BooleanArray(4)
        internal var edgeHeld: ControlAction? = null

        val isStick get() = el.kind == ControlElement.Kind.STICK || el.kind == ControlElement.Kind.DPAD
        val isDpad get() = el.kind == ControlElement.Kind.DPAD
        val isTouchpad get() = el.kind == ControlElement.Kind.TOUCHPAD
        val isWheel get() = el.kind == ControlElement.Kind.WHEEL
        val isService get() = el.isService
        val isFloating get() = el.kind == ControlElement.Kind.STICK && el.floating
        /** Something of this control is being sent to the game now. */
        val engaged get() = held.isNotEmpty()

        fun hit(x: Float, y: Float, slack: Float): Boolean =
            x >= cx - hw - slack && x <= cx + hw + slack && y >= cy - hh - slack && y <= cy + hh + slack
    }

    private class MacroRun(val item: Item, var index: Int, var down: Boolean, var until: Long)
    private class Tap(val action: ControlAction, val until: Long)
    private class Swipe {
        var accX = 0f
        var accY = 0f
        var x = 0f
        var y = 0f
    }

    var items: List<Item> = emptyList()
        private set
    var profile: ControlProfile? = null
        private set

    var width = 0f
        private set
    var height = 0f
        private set
    /** Pixels in a layout unit: 1 % of the shorter side times the player's scale. */
    var unit = 1f
        private set

    /** Controls on screen and working. Off: only the gear and the keyboard button are left (a real controller is in use). */
    var enabled = true
    /** The player hid the controls with the hide button: only the service buttons are drawn and take touches. */
    var hidden = false
        private set
    /** A keyboard-and-mouse layout while the game's cursor is free: a finger is the cursor, or steers the pointer ([pointerMouse]). */
    var menuMode = true
    /**
     * What a finger does with a free cursor. Off (touch): the cursor is under the finger, a tap clicks there. On
     * (mouse): the pointer stays on screen and a finger steers it from anywhere, as on a laptop's trackpad: a tap
     * clicks at the pointer, a tap and a touch right after it hold the button (drag), a tap with a second finger is
     * the right button, two fingers turn the wheel. The layout's own mouse buttons work at the pointer too, and a
     * finger that slides while it holds one drags.
     */
    var pointerMouse = false
        set(v) {
            if (field == v) return
            reset()
            field = v
        }
    /** The mouse mode: the pointer's speed, percent (LiveSettings.pointerSpeed). */
    var pointerSpeed = 100
    /** The mouse mode: where the pointer is in the game picture, 0..1 from its top left. */
    var pointerX = 0.5f
        private set
    var pointerY = 0.5f
        private set
    /** Look sensitivity, percent (LiveSettings.lookSens). */
    var lookSens = 100
    var gyroMode = GYRO_OFF
    var gyroSens = 100
    var gyroInvertX = false
    var gyroInvertY = false
    /** Maps a point of the view to the game picture (0..1); null: the view is the picture. */
    var toGame: ((Float, Float) -> Pair<Float, Float>)? = null

    val isKbm: Boolean get() = profile?.type == ControlProfile.Type.KBM

    /** The mouse mode is at work: the pointer is on screen and fingers steer it. */
    val steering: Boolean get() = pointerMouse && isKbm && menuMode

    /** A mouse button is held now (the pointer shows it). */
    val mouseHeld: Boolean get() = mouseRefs.isNotEmpty()

    /** The shift layer is on: buttons that have an alternative send it (and show its name). */
    val layerOn: Boolean
        get() = items.any { it.el.bind == ControlElement.Bind.LAYER && (it.pressed || it.latched) }

    /** Menus: the next tap of the cursor finger is a right click. */
    var rmbArmed = false
        private set

    /** Where the menu cursor was last put (view pixels; -1 = nowhere yet) and until when its mark is drawn. */
    var cursorX = -1f
        private set
    var cursorY = -1f
        private set
    var cursorShownUntil = 0L
        private set

    // ---------------------------------------------------------------- the layout on this screen

    fun setProfile(p: ControlProfile?) {
        reset()
        profile = p
        hidden = false
        rebuild()
    }

    /** The profile's elements changed (added, removed, reset): build the items again. Geometry follows [layout]. */
    fun rebuild() {
        reset()
        items = profile?.elements?.map { Item(it) } ?: emptyList()
        hasPad = items.any { usesPad(it.el) }
        // Without its button the controls could not be brought back.
        if (items.none { it.el.bind == ControlElement.Bind.HIDE_CONTROLS }) hidden = false
        for (it in items) place(it)
    }

    private fun usesPad(e: ControlElement): Boolean {
        fun pad(a: ControlAction?) = a?.type == ControlAction.Type.PAD
        return when (e.bind) {
            ControlElement.Bind.PAD_BUTTON, ControlElement.Bind.PAD_DPAD, ControlElement.Bind.PAD_STICK_LEFT,
            ControlElement.Bind.PAD_STICK_RIGHT -> true
            else -> false
        } || pad(e.alt) || pad(e.edge) || e.steps.any { pad(it) } ||
            (e.aim && (e.aimTo == ControlElement.Look.STICK_LEFT || e.aimTo == ControlElement.Look.STICK_RIGHT))
    }

    fun layout(w: Float, h: Float, scale: Float) {
        width = w
        height = h
        unit = (min(w, h) / 100f * scale).coerceAtLeast(0.01f)
        for (it in items) place(it)
    }

    /** An item's pixels from its element; a control that would hang off this screen is pulled back inside. */
    fun place(it: Item) {
        if (width <= 0f || height <= 0f) return
        it.hw = it.el.hw * unit
        it.hh = it.el.hh * unit
        it.cx = it.el.ax * width + it.el.dx * unit
        it.cy = it.el.ay * height + it.el.dy * unit
        clampInside(it)
        if (it.pointer < 0) {
            it.ox = it.cx
            it.oy = it.cy
        }
    }

    fun clampInside(it: Item) {
        it.cx = it.cx.coerceIn(min(it.hw, width / 2f), width - min(it.hw, width / 2f))
        it.cy = it.cy.coerceIn(min(it.hh, height / 2f), height - min(it.hh, height / 2f))
    }

    /** Writes an item's place on screen back into its element: the nearest edge or the middle becomes its anchor. */
    fun commit(it: Item) {
        if (width <= 0f || height <= 0f) return
        val e = it.el
        val max = if (e.isZone) ControlElement.MAX_ZONE_HALF else ControlElement.MAX_HALF
        e.ax = if (it.cx < width / 3f) 0f else if (it.cx > width * 2f / 3f) 1f else 0.5f
        e.ay = if (it.cy < height / 3f) 0f else if (it.cy > height * 2f / 3f) 1f else 0.5f
        e.dx = (it.cx - e.ax * width) / unit
        e.dy = (it.cy - e.ay * height) / unit
        e.hw = (it.hw / unit).coerceIn(ControlElement.MIN_HALF, max)
        e.hh = (it.hh / unit).coerceIn(ControlElement.MIN_HALF, max)
    }

    /** The radius a stick's knob travels: the control's own for a fixed one, a thumb's reach for a floating one. */
    fun stickRadius(it: Item): Float =
        if (it.isFloating) min(min(it.hw, it.hh), FLOAT_RADIUS_UNITS * unit) else min(it.hw, it.hh)

    /** Whether a control is on screen now. */
    fun shown(it: Item): Boolean {
        if (it.el.isFixed) return true
        if (!enabled) return false
        if (it.isService) return true
        if (hidden) return false
        if (!isKbm) return true
        if (steering) {
            // The pointer needs the layout's mouse buttons in menus too; its right button replaces "the next tap is one".
            if (it.el.bind == ControlElement.Bind.MOUSE_BUTTON) return true
            if (it.el.bind == ControlElement.Bind.RIGHT_CLICK_NEXT && items.any(::isRightButton)) return false
        }
        return when (it.el.mode) {
            ControlElement.Mode.BOTH -> true
            ControlElement.Mode.GAME -> !menuMode
            ControlElement.Mode.MENU -> menuMode
        }
    }

    private fun isRightButton(it: Item): Boolean = it.el.bind == ControlElement.Bind.MOUSE_BUTTON && it.el.codes.firstOrNull() == 1

    /** Drawn as active: touched, latched, a turbo or macro at work, an armed right click, the mouse mode's switch. */
    fun active(it: Item): Boolean =
        it.pressed || it.latched || it.running || (it.el.bind == ControlElement.Bind.RIGHT_CLICK_NEXT && rmbArmed) ||
            (it.el.bind == ControlElement.Bind.HIDE_CONTROLS && hidden) ||
            (it.el.bind == ControlElement.Bind.POINTER_MODE && pointerMouse)

    // ---------------------------------------------------------------- output, counted

    // Two controls may hold the same key (a run button and a stick's edge): it goes up when the last one lets go.
    private val keyRefs = HashMap<Int, Int>()
    private val mouseRefs = HashMap<Int, Int>()
    private val padRefs = HashMap<Int, Int>()
    private var hasPad = false
    private var padDirty = false
    private var lastPad: FloatArray? = null

    private fun ref(map: HashMap<Int, Int>, code: Int, down: Boolean): Boolean {
        val n = map[code] ?: 0
        if (down) {
            map[code] = n + 1
            return n == 0
        }
        if (n <= 0) return false
        if (n == 1) map.remove(code) else map[code] = n - 1
        return n == 1
    }

    private fun hold(a: ControlAction, down: Boolean) {
        when (a.type) {
            ControlAction.Type.KEY -> if (ref(keyRefs, a.code, down)) sink.key(a.code, down)
            ControlAction.Type.MOUSE -> if (ref(mouseRefs, a.code, down)) sink.mouseButton(a.code, down)
            ControlAction.Type.PAD -> if (ref(padRefs, a.code, down)) padDirty = true
            ControlAction.Type.WHEEL_UP -> if (down) sink.mouseScroll(0f, 1f)
            ControlAction.Type.WHEEL_DOWN -> if (down) sink.mouseScroll(0f, -1f)
        }
    }

    /** What a button sends now: the steps of a chord, the alternative while the shift layer is on, or its binding. */
    private fun actionsOf(b: Item): List<ControlAction> {
        val e = b.el
        if (e.bind == ControlElement.Bind.MACRO) return if (e.chord) e.steps else emptyList()
        e.alt?.let { if (layerOn) return listOf(it) }
        val code = e.codes.firstOrNull() ?: 0
        return when (e.bind) {
            ControlElement.Bind.KEY -> listOf(ControlAction.key(code))
            ControlElement.Bind.MOUSE_BUTTON -> listOf(ControlAction.mouse(code))
            ControlElement.Bind.PAD_BUTTON -> listOf(ControlAction.pad(code))
            ControlElement.Bind.WHEEL_UP -> listOf(ControlAction(ControlAction.Type.WHEEL_UP))
            ControlElement.Bind.WHEEL_DOWN -> listOf(ControlAction(ControlAction.Type.WHEEL_DOWN))
            else -> emptyList()
        }
    }

    private fun engage(b: Item) {
        if (b.held.isNotEmpty()) return
        b.held += actionsOf(b)
        for (a in b.held) hold(a, true)
    }

    /** Lets go of exactly what the control pressed (the layer may have changed since). */
    private fun disengage(b: Item) {
        for (a in b.held) hold(a, false)
        b.held.clear()
    }

    private fun flushPad() {
        if (!padDirty) return
        padDirty = false
        if (!hasPad && !gyroToStick()) return
        var mask = 0
        var lt = 0f
        var rt = 0f
        for (code in padRefs.keys) {
            when (code) {
                PadButtons.LT -> lt = 1f
                PadButtons.RT -> rt = 1f
                in 0..31 -> mask = mask or (1 shl code)
            }
        }
        var lx = 0f
        var ly = 0f
        var rx = 0f
        var ry = 0f
        for (it in items) {
            when (it.el.bind) {
                ControlElement.Bind.PAD_DPAD -> {
                    if (it.ny > 0.5f) mask = mask or (1 shl PadButtons.UP)
                    if (it.ny < -0.5f) mask = mask or (1 shl PadButtons.DOWN)
                    if (it.nx < -0.5f) mask = mask or (1 shl PadButtons.LEFT)
                    if (it.nx > 0.5f) mask = mask or (1 shl PadButtons.RIGHT)
                }
                ControlElement.Bind.PAD_STICK_LEFT, ControlElement.Bind.PAD_STICK_RIGHT -> if (it.isStick) {
                    val len = hypot(it.nx, it.ny)
                    val k = if (len > 0f) ControlMath.response(len, it.el.dead, it.el.curve) / len else 0f
                    if (it.el.bind == ControlElement.Bind.PAD_STICK_LEFT) {
                        lx += it.nx * k
                        ly += it.ny * k
                    } else {
                        rx += it.nx * k
                        ry += it.ny * k
                    }
                }
                else -> {}
            }
        }
        // Swipes (touchpads, aim buttons) and the gyroscope add to the stick they turn the camera with.
        for (i in 0..1) {
            val s = swipes[i]
            val len = hypot(s.x, s.y)
            if (len < 0.02f) continue
            val out = (SWIPE_MIN_OUT + (1f - SWIPE_MIN_OUT) * len.coerceAtMost(1f)) / len
            if (i == 0) {
                lx += s.x * out
                ly += s.y * out
            } else {
                rx += s.x * out
                ry += s.y * out
            }
        }
        rx += gyroX
        ry += gyroY
        fun unitLen(x: Float, y: Float): Pair<Float, Float> {
            val len = hypot(x, y)
            return if (len > 1f) (x / len) to (y / len) else x to y
        }
        val (flx, fly) = unitLen(lx, ly)
        val (frx, fry) = unitLen(rx, ry)
        val now = floatArrayOf(mask.toFloat(), flx, fly, frx, fry, lt, rt)
        if (lastPad?.contentEquals(now) == true) return
        lastPad = now
        sink.pad(mask, flx, fly, frx, fry, lt, rt)
    }

    // ---------------------------------------------------------------- camera from a finger

    private val swipes = arrayOf(Swipe(), Swipe())  // [0] the left stick, [1] the right one

    private fun lookTarget(e: ControlElement): ControlElement.Look = when {
        e.kind == ControlElement.Kind.TOUCHPAD -> when (e.bind) {
            ControlElement.Bind.PAD_STICK_LEFT -> ControlElement.Look.STICK_LEFT
            ControlElement.Bind.PAD_STICK_RIGHT -> ControlElement.Look.STICK_RIGHT
            else -> ControlElement.Look.MOUSE
        }
        e.aimTo != ControlElement.Look.AUTO -> e.aimTo
        e.bind == ControlElement.Bind.PAD_BUTTON -> ControlElement.Look.STICK_RIGHT
        e.bind == ControlElement.Bind.MACRO && e.steps.any { it.type == ControlAction.Type.PAD } -> ControlElement.Look.STICK_RIGHT
        else -> ControlElement.Look.MOUSE
    }

    /** Mouse movement in look points; while the mouse mode steers a pointer, the pointer makes it. */
    private fun mouseBy(dx: Float, dy: Float) {
        if (!steering) {
            sink.mouseMove(dx, dy)
            return
        }
        val k = min(width, height) / LOOK_POINTS_PER_SHORT_SIDE
        movePointer(dx * k, dy * k)
    }

    private fun lookScale(): Float = LOOK_POINTS_PER_SHORT_SIDE / min(width, height).coerceAtLeast(1f) * lookSens / 100f

    /** A finger of [e] moved by ([dxPx], [dyPx]): turn the camera with what the control looks through. */
    private fun look(e: ControlElement, dxPx: Float, dyPx: Float) {
        val k = lookScale() * e.sens / 100f
        val dx = dxPx * k * (if (e.invertX) -1f else 1f)
        val dy = dyPx * k * (if (e.invertY) -1f else 1f)
        if (dx == 0f && dy == 0f) return
        when (lookTarget(e)) {
            ControlElement.Look.STICK_LEFT -> {
                swipes[0].accX += dx
                swipes[0].accY += dy
            }
            ControlElement.Look.STICK_RIGHT -> {
                swipes[1].accX += dx
                swipes[1].accY += dy
            }
            else -> mouseBy(dx, dy)
        }
    }

    // ---------------------------------------------------------------- sticks and d-pads

    private fun updateStick(s: Item, x: Float, y: Float) {
        val r = stickRadius(s).coerceAtLeast(1f)
        var vx = (x - s.ox) / r
        var vy = -(y - s.oy) / r
        val len = hypot(vx, vy)
        if (s.isDpad) {
            // A d-pad has eight directions: an arm is pressed when the finger is clearly on its side of the centre.
            if (len < 0.25f) {
                vx = 0f
                vy = 0f
            } else {
                vx = if (abs(vx) / len > 0.38f) (if (vx > 0f) 1f else -1f) else 0f
                vy = if (abs(vy) / len > 0.38f) (if (vy > 0f) 1f else -1f) else 0f
            }
        } else if (len > 1f) {
            if (s.isFloating) {
                // The centre follows a thumb that went past the rim, so turning back answers at once.
                s.ox = (x - (x - s.ox) / len).coerceIn(s.cx - s.hw, s.cx + s.hw)
                s.oy = (y - (y - s.oy) / len).coerceIn(s.cy - s.hh, s.cy + s.hh)
            }
            vx /= len
            vy /= len
        }
        s.nx = vx
        s.ny = vy
        stickChanged(s)
    }

    private fun stickChanged(s: Item) {
        val e = s.el
        val held = s.pointer >= 0
        when (e.bind) {
            ControlElement.Bind.KEYS_STICK -> {
                val c = e.codes
                if (c.size >= 4) {
                    val want = booleanArrayOf(held && s.ny > KEY_THRESHOLD, held && s.ny < -KEY_THRESHOLD,
                        held && s.nx < -KEY_THRESHOLD, held && s.nx > KEY_THRESHOLD)
                    for (i in 0..3) {
                        if (want[i] != s.dirs[i]) {
                            s.dirs[i] = want[i]
                            hold(ControlAction.key(c[i]), want[i])
                        }
                    }
                }
            }
            ControlElement.Bind.PAD_STICK_LEFT, ControlElement.Bind.PAD_STICK_RIGHT, ControlElement.Bind.PAD_DPAD -> padDirty = true
            else -> {}
        }
        // The run stick: pushed to the edge it holds a button of its own.
        val edge = e.edge
        val atEdge = held && edge != null && !s.isDpad && hypot(s.nx, s.ny) >= e.edgeAt / 100f - 0.005f
        val was = s.edgeHeld
        if (atEdge && was == null) {
            s.edgeHeld = edge.copy()
            hold(edge, true)
        } else if (!atEdge && was != null) {
            s.edgeHeld = null
            hold(was, false)
        }
    }

    private fun releaseStick(s: Item) {
        s.pointer = -1
        s.pressed = false
        s.nx = 0f
        s.ny = 0f
        s.ox = s.cx
        s.oy = s.cy
        stickChanged(s)
    }

    // ---------------------------------------------------------------- buttons

    private val macros = ArrayList<MacroRun>()
    private val taps = ArrayList<Tap>()

    private fun tap(a: ControlAction, ms: Int, now: Long) {
        hold(a, true)
        if (a.type == ControlAction.Type.WHEEL_UP || a.type == ControlAction.Type.WHEEL_DOWN) return
        taps += Tap(a.copy(), now + ms.coerceAtLeast(30))
    }

    private fun press(b: Item, pointer: Int, x: Float, y: Float, now: Long) {
        b.pointer = pointer
        b.pressed = true
        b.downX = x
        b.downY = y
        b.lastX = x
        b.lastY = y
        b.aiming = false
        b.pressedAt = now
        b.sector = -1
        sink.haptic()
        val e = b.el
        if (b.isService || b.isWheel) return
        when (e.bind) {
            ControlElement.Bind.RIGHT_CLICK_NEXT -> rmbArmed = !rmbArmed
            ControlElement.Bind.LAYER -> if (e.press == ControlElement.Press.TOGGLE) b.latched = !b.latched
            ControlElement.Bind.MACRO -> if (e.chord) pressHeld(b) else if (!b.running && e.steps.isNotEmpty()) {
                b.running = true
                hold(e.steps[0], true)
                macros += MacroRun(b, 0, true, now + e.stepMs)
            }
            else -> pressHeld(b)
        }
    }

    private fun pressHeld(b: Item) {
        // A button that aims in gameplay (tap on / tap off) is an ordinary mouse button under the pointer, unless the
        // player put it in menus as well and so means it.
        b.pressAs = if (steering && b.el.press == ControlElement.Press.TOGGLE && b.el.bind == ControlElement.Bind.MOUSE_BUTTON &&
            b.el.mode == ControlElement.Mode.GAME && !b.latched) ControlElement.Press.HOLD else b.el.press
        when (b.pressAs) {
            ControlElement.Press.HOLD, ControlElement.Press.TURBO -> engage(b)
            ControlElement.Press.TOGGLE -> {
                b.latched = !b.latched
                if (b.latched) engage(b) else disengage(b)
            }
        }
    }

    private fun release(b: Item, tapped: Boolean, now: Long) {
        b.pointer = -1
        b.pressed = false
        b.aiming = false
        val e = b.el
        if (b.isService) {
            if (!tapped) return
            if (e.bind == ControlElement.Bind.HIDE_CONTROLS) {
                hidden = !hidden
                if (hidden) releaseGameControls()
            } else {
                sink.service(e.bind)
            }
            return
        }
        if (b.isWheel) {
            val i = b.sector
            b.sector = -1
            if (i in e.steps.indices) tap(e.steps[i], e.stepMs, now)
            return
        }
        when (e.bind) {
            ControlElement.Bind.RIGHT_CLICK_NEXT, ControlElement.Bind.LAYER -> {}
            ControlElement.Bind.MACRO -> if (e.chord && b.pressAs != ControlElement.Press.TOGGLE) disengage(b)
            else -> if (b.pressAs != ControlElement.Press.TOGGLE) disengage(b)
        }
    }

    /** Everything the game controls hold is let go; the service buttons and the free screen are left alone. */
    private fun releaseGameControls() {
        for (it in items) if (!it.isService) letGo(it)
        stopMacros()
        padDirty = true
        flushPad()
    }

    private fun letGo(it: Item) {
        if (it.isStick) {
            if (it.pointer >= 0 || it.nx != 0f || it.ny != 0f) releaseStick(it)
            return
        }
        disengage(it)
        it.pointer = -1
        it.pressed = false
        it.latched = false
        it.sector = -1
    }

    /**
     * The game locked its cursor or let it go. In the touch mode everything held is released: the finger means
     * something else now. The mouse mode keeps what is still on screen held and the finger steering: a game that locks
     * the cursor while a button turns its map would see the button go up otherwise, and unlock it again.
     */
    fun changeMode(menu: Boolean) {
        if (menu == menuMode) return
        if (!pointerMouse || !isKbm) {
            reset()
            menuMode = menu
            return
        }
        menuMode = menu
        for (it in items) if (!it.isService && !shown(it)) letGo(it)
        rmbArmed = false
        if (menu) {
            if (lookPointer >= 0) {
                steerFrom(lookPointer, lookX, lookY)
                lookPointer = -1
            }
            sendPointer()
        } else {
            if (steerPointer >= 0) {
                lookPointer = steerPointer
                lookX = steerX
                lookY = steerY
            }
            steerPointer = -1
            pairPointer = -1
        }
        flushPad()
    }

    private fun stopMacros() {
        for (m in macros) {
            if (m.down) m.item.el.steps.getOrNull(m.index)?.let { hold(it, false) }
            m.item.running = false
        }
        macros.clear()
    }

    // ---------------------------------------------------------------- the free part of the screen (keyboard and mouse)

    private var lookPointer = -1
    private var lookX = 0f
    private var lookY = 0f
    private var cursorPointer = -1
    private var cursorDownX = 0f
    private var cursorDownY = 0f
    private var cursorButton = -1        // mouse button held by the cursor finger, -1 = none yet
    private var cursorPending = false     // waiting CLICK_DELAY_MS before pressing (a second finger means scroll)
    private var cursorPressAt = 0L
    private var scrollPointer = -1
    private var scrollLastY = 0f
    private var scrollAccum = 0f
    private val pointers = HashSet<Int>()

    /** Fingers on the controls now. */
    val pointerCount: Int get() = pointers.size

    private fun pressCursorButton() {
        cursorPending = false
        val b = if (rmbArmed) 1 else 0
        cursorButton = b
        hold(ControlAction.mouse(b), true)
    }

    private fun releaseCursorButton() {
        if (cursorButton >= 0) {
            hold(ControlAction.mouse(cursorButton), false)
            if (cursorButton == 1) rmbArmed = false
        }
        cursorButton = -1
    }

    private fun moveCursorTo(x: Float, y: Float, now: Long) {
        val p = toGame?.invoke(x, y) ?: ((x / width.coerceAtLeast(1f)) to (y / height.coerceAtLeast(1f)))
        sink.mouseMoveTo(p.first, p.second)
        cursorX = x
        cursorY = y
        cursorShownUntil = now + 1500L
    }

    // ---------------------------------------------------------------- the mouse mode: a finger steers the pointer

    private var steerPointer = -1
    private var steerDownAt = 0L
    private var steerDownX = 0f
    private var steerDownY = 0f
    private var steerX = 0f              // the finger's last place
    private var steerY = 0f
    private var steerFromX = 0f          // where the pointer was when the finger came: a click lands there
    private var steerFromY = 0f
    private var steerMoving = false      // out of the first units, the pointer follows
    private var steerNoTap = false       // moved too far, or took part in something else: lifting it is no click
    private var steerButton = -1         // the mouse button this finger holds (a touch right after a click), -1 = none
    private var steerAt = 0L
    private var steerWay = 0f
    private var steerSpeed = 0f
    private var clickAt = 0L             // the last click of the finger and its place on the glass
    private var clickX = 0f
    private var clickY = 0f
    private var pairPointer = -1         // the second finger: wheel, or the right button when it only taps
    private var pairDownAt = 0L
    private var pairDownX = 0f
    private var pairDownY = 0f
    private var pairX = 0f
    private var pairY = 0f
    private var pairBaseX = 0f           // where the first finger was when the second came
    private var pairBaseY = 0f
    private var pairNoTap = false

    /** A pixel of the view as a part of the game picture. */
    private fun pictureScale(): Pair<Float, Float> {
        val w = width.coerceAtLeast(1f)
        val h = height.coerceAtLeast(1f)
        val f = toGame ?: return (1f / w) to (1f / h)
        val a = f(0f, 0f)
        val b = f(w, h)
        return ((b.first - a.first) / w) to ((b.second - a.second) / h)
    }

    /** Where the pointer is on the view. */
    fun pointerOnView(): Pair<Float, Float> {
        val f = toGame ?: return (pointerX * width) to (pointerY * height)
        val a = f(0f, 0f)
        val (kx, ky) = pictureScale()
        if (kx <= 0f || ky <= 0f) return (pointerX * width) to (pointerY * height)
        return ((pointerX - a.first) / kx) to ((pointerY - a.second) / ky)
    }

    private fun sendPointer() = sink.mousePointer(pointerX, pointerY, 0f, 0f)

    /**
     * Moves the pointer by view pixels. It stops at the picture's edges, the mouse does not: the game gets the whole
     * motion, as on a Mac, where a camera goes on turning with the pointer pushed against the screen's edge.
     */
    private fun movePointer(dxPx: Float, dyPx: Float) {
        val (kx, ky) = pictureScale()
        val dx = dxPx * kx
        val dy = dyPx * ky
        if (dx == 0f && dy == 0f) return
        pointerX = (pointerX + dx).coerceIn(0f, 1f)
        pointerY = (pointerY + dy).coerceIn(0f, 1f)
        sink.mousePointer(pointerX, pointerY, dx, dy)
    }

    /** The game put its cursor somewhere itself (0..1 of the picture): the pointer goes on from there. */
    fun pointerWarped(nx: Float, ny: Float) {
        if (!steering) return
        pointerX = nx.coerceIn(0f, 1f)
        pointerY = ny.coerceIn(0f, 1f)
        steerFromX = pointerX
        steerFromY = pointerY
    }

    /** A finger went ([dx], [dy]) pixels: the pointer follows at its speed, further for a quick finger. */
    private fun steer(dx: Float, dy: Float, now: Long) {
        steerWay += hypot(dx, dy)
        if (now > steerAt) {
            val v = steerWay / min(width, height).coerceAtLeast(1f) / ((now - steerAt) / 1000f)
            steerSpeed += (v - steerSpeed) * 0.5f
            steerWay = 0f
            steerAt = now
        }
        val k = ControlMath.pointerGain(steerSpeed) * pointerSpeed / 100f
        movePointer(dx * k, dy * k)
    }

    private fun steerRestart(now: Long) {
        steerAt = now
        steerWay = 0f
        steerSpeed = 0f
    }

    /** A finger that was doing something else steers from here on; lifting it is no click. */
    private fun steerFrom(id: Int, x: Float, y: Float) {
        steerPointer = id
        steerDownX = x
        steerDownY = y
        steerX = x
        steerY = y
        steerMoving = false
        steerNoTap = true
    }

    private fun steerDown(id: Int, x: Float, y: Float, now: Long) {
        if (steerPointer >= 0) {
            // The second finger. Not while the first one drags: a thumb that brushes the screen must not let go of it.
            if (pairPointer >= 0 || steerButton >= 0) return
            pairPointer = id
            pairDownAt = now
            pairDownX = x
            pairDownY = y
            pairX = x
            pairY = y
            pairBaseX = steerX
            pairBaseY = steerY
            pairNoTap = false
            scrollAccum = 0f
            steerNoTap = true
            return
        }
        steerFrom(id, x, y)
        steerNoTap = false
        steerDownAt = now
        steerFromX = pointerX
        steerFromY = pointerY
        steerRestart(now)
        val again = clickAt != 0L && now - clickAt <= DRAG_AGAIN_MS && hypot(x - clickX, y - clickY) <= DRAG_AGAIN_UNITS * unit
        clickAt = 0L
        if (again) {
            // Right after a click: the button is down for as long as the finger is (a double click, or a drag).
            steerButton = 0
            sendPointer()
            hold(ControlAction.mouse(0), true)
            sink.haptic()
        }
    }

    private fun steerMove(id: Int, x: Float, y: Float, now: Long) {
        if (pairPointer >= 0) {
            if (id == pairPointer) {
                if (hypot(x - pairDownX, y - pairDownY) > TAP_SLOP_UNITS * unit) pairNoTap = true
                scrollBy(y - pairY)
                pairX = x
                pairY = y
            } else {
                if (hypot(x - pairBaseX, y - pairBaseY) > TAP_SLOP_UNITS * unit) pairNoTap = true
                steerX = x
                steerY = y
            }
            return
        }
        if (id != steerPointer) return
        val way = hypot(x - steerDownX, y - steerDownY)
        if (way > TAP_SLOP_UNITS * unit) steerNoTap = true
        if (!steerMoving) {
            if (way <= STEER_SLOP_UNITS * unit) {
                steerX = x
                steerY = y
                return
            }
            steerMoving = true
            steerRestart(now)
        }
        steer(x - steerX, y - steerY, now)
        steerX = x
        steerY = y
    }

    private fun releaseSteerButton() {
        if (steerButton >= 0) hold(ControlAction.mouse(steerButton), false)
        steerButton = -1
    }

    private fun steerUp(id: Int, now: Long, cancelled: Boolean) {
        if (pairPointer >= 0) {
            if (!cancelled && !pairNoTap && now - pairDownAt <= PAIR_TAP_MS) {
                sendPointer()
                tap(ControlAction.mouse(1), CLICK_MS, now)
                sink.haptic()
            }
            // The finger that stays steers on.
            if (id == steerPointer) steerFrom(pairPointer, pairX, pairY) else steerFrom(steerPointer, steerX, steerY)
            pairPointer = -1
            return
        }
        steerPointer = -1
        val short = !cancelled && !steerNoTap && now - steerDownAt <= TAP_MS
        if (steerButton >= 0) {
            releaseSteerButton()
        } else if (short) {
            // The finger may have trembled: the click lands where the pointer was when it came.
            pointerX = steerFromX
            pointerY = steerFromY
            sendPointer()
            tap(ControlAction.mouse(if (rmbArmed) 1 else 0), CLICK_MS, now)
            rmbArmed = false
            sink.haptic()
        }
        if (short) {
            clickAt = now
            clickX = steerDownX
            clickY = steerDownY
        }
    }

    /** Fingers down = content down = wheel up; one notch per 4 % of the short side. */
    private fun scrollBy(dy: Float) {
        scrollAccum += dy
        val step = 4f * unit
        while (abs(scrollAccum) >= step) {
            val dir = if (scrollAccum > 0f) 1f else -1f
            sink.mouseScroll(0f, dir)
            scrollAccum -= dir * step
        }
    }

    // ---------------------------------------------------------------- touches

    fun pointerDown(id: Int, x: Float, y: Float, now: Long) {
        pointers += id
        // The service buttons first: they are what is left when the others are hidden or switched off.
        items.lastOrNull { it.isService && shown(it) && it.pointer < 0 && it.hit(x, y, unit) }?.let {
            press(it, id, x, y, now)
            return
        }
        if (!enabled) return
        if (!hidden) {
            items.lastOrNull { !it.isService && !it.isStick && !it.isTouchpad && shown(it) && it.pointer < 0 && it.hit(x, y, unit * 1.2f) }?.let {
                press(it, id, x, y, now)
                flushPad()
                return
            }
            items.firstOrNull {
                it.isStick && !it.isFloating && shown(it) && it.pointer < 0 && hypot(x - it.cx, y - it.cy) <= stickRadius(it) * 1.4f
            }?.let {
                grabStick(it, id, x, y)
                return
            }
            items.lastOrNull { it.isFloating && shown(it) && it.pointer < 0 && it.hit(x, y, 0f) }?.let {
                // The centre lands under the thumb, far enough from the screen's edges for the whole ring to show.
                val r = stickRadius(it)
                it.ox = x.coerceIn(min(r, width / 2f), width - min(r, width / 2f))
                it.oy = y.coerceIn(min(r, height / 2f), height - min(r, height / 2f))
                grabStick(it, id, x, y)
                return
            }
            items.lastOrNull {
                it.isTouchpad && shown(it) && it.pointer < 0 && it.hit(x, y, 0f) &&
                    !(steering && lookTarget(it.el) == ControlElement.Look.MOUSE)  // the whole screen is the trackpad then
            }?.let {
                it.pointer = id
                it.pressed = true
                it.lastX = x
                it.lastY = y
                return
            }
        }
        if (!isKbm) return
        if (!menuMode) {
            // Gameplay: a swipe on the free screen is the mouse, unless the layout has its own camera area.
            if (lookPointer < 0 && (hidden || items.none { it.isTouchpad && shown(it) })) {
                lookPointer = id
                lookX = x
                lookY = y
            }
            return
        }
        if (pointerMouse) {
            steerDown(id, x, y, now)
            return
        }
        if (cursorPointer == -1 && scrollPointer < 0) {
            cursorPointer = id
            cursorDownX = x
            cursorDownY = y
            moveCursorTo(x, y, now)
            cursorPending = true
            cursorPressAt = now + CLICK_DELAY_MS
        } else if (cursorPointer >= 0 && cursorPending && scrollPointer < 0) {
            // A second finger before the click: two-finger scroll, no click.
            cursorPending = false
            scrollPointer = id
            scrollLastY = y
            scrollAccum = 0f
        }
    }

    private fun grabStick(s: Item, id: Int, x: Float, y: Float) {
        s.pointer = id
        s.pressed = true
        sink.haptic()
        updateStick(s, x, y)
        flushPad()
    }

    fun pointerMove(id: Int, x: Float, y: Float, now: Long) {
        val held = items.firstOrNull { it.pointer == id }
        if (held != null) {
            val e = held.el
            when {
                held.isService -> held.pressed = held.hit(x, y, unit * 2f)  // sliding off cancels the tap
                held.isStick -> updateStick(held, x, y)
                held.isTouchpad -> {
                    look(e, x - held.lastX, y - held.lastY)
                    held.lastX = x
                    held.lastY = y
                }
                held.isWheel -> {
                    val dx = x - held.cx
                    val dy = y - held.cy
                    held.sector = if (hypot(dx, dy) < min(held.hw, held.hh) * 0.9f) -1 else ControlMath.sector(dx, dy, e.steps.size)
                }
                steering && e.bind == ControlElement.Bind.MOUSE_BUTTON -> {
                    // A finger that holds a mouse button and slides drags with it, unless another finger steers.
                    if (!held.aiming && steerPointer < 0 && hypot(x - held.downX, y - held.downY) > TAP_SLOP_UNITS * unit) {
                        held.aiming = true
                        held.lastX = x
                        held.lastY = y
                        steerRestart(now)
                    }
                    if (held.aiming) {
                        if (steerPointer < 0) steer(x - held.lastX, y - held.lastY, now)
                        held.lastX = x
                        held.lastY = y
                    }
                }
                e.aim -> {
                    // Fire and aim: the binding stays held, and from a small move on the finger turns the camera.
                    if (!held.aiming && hypot(x - held.downX, y - held.downY) > AIM_SLOP_UNITS * unit) {
                        held.aiming = true
                        held.lastX = x
                        held.lastY = y
                    }
                    if (held.aiming) {
                        look(e, x - held.lastX, y - held.lastY)
                        held.lastX = x
                        held.lastY = y
                    }
                }
                e.bind == ControlElement.Bind.PAD_BUTTON && e.press == ControlElement.Press.HOLD -> {
                    // Sliding a finger between pad buttons moves the press (like a real thumb roll).
                    val over = items.firstOrNull {
                        it !== held && it.el.bind == ControlElement.Bind.PAD_BUTTON && it.el.press == ControlElement.Press.HOLD &&
                            !it.el.aim && it.pointer < 0 && shown(it) && it.hit(x, y, unit * 0.5f)
                    }
                    if (over != null) {
                        release(held, false, now)
                        press(over, id, x, y, now)
                    }
                }
            }
            flushPad()
            return
        }
        if (id == lookPointer) {
            val s = lookScale()
            val dx = (x - lookX) * s
            val dy = (y - lookY) * s
            lookX = x
            lookY = y
            if (dx != 0f || dy != 0f) sink.mouseMove(dx, dy)
            return
        }
        if (id == steerPointer || id == pairPointer) {
            steerMove(id, x, y, now)
            return
        }
        if (id == scrollPointer) {
            scrollBy(y - scrollLastY)
            scrollLastY = y
            return
        }
        if (id == cursorPointer && scrollPointer < 0) {
            if (cursorPending && hypot(x - cursorDownX, y - cursorDownY) > 2f * unit) pressCursorButton()
            moveCursorTo(x, y, now)
        }
    }

    fun pointerUp(id: Int, x: Float, y: Float, now: Long) {
        pointers -= id
        lift(id, x, y, now, cancelled = false)
        if (pointers.isEmpty() && cursorPointer == -2) cursorPointer = -1
    }

    private fun lift(id: Int, x: Float, y: Float, now: Long, cancelled: Boolean) {
        items.firstOrNull { it.pointer == id }?.let {
            when {
                it.isStick -> releaseStick(it)
                it.isTouchpad -> {
                    it.pointer = -1
                    it.pressed = false
                }
                it.isService -> release(it, it.pressed && !cancelled, now)
                else -> {
                    if (cancelled) it.sector = -1
                    release(it, !cancelled && it.hit(x, y, unit * 2f), now)
                }
            }
            flushPad()
            return
        }
        if (id == lookPointer) {
            lookPointer = -1
            releaseSteerButton()  // the mouse mode: a drag that went on after the game locked the cursor
            return
        }
        if (id == steerPointer || id == pairPointer) {
            steerUp(id, now, cancelled)
            return
        }
        if (id == scrollPointer || (id == cursorPointer && scrollPointer >= 0)) {
            // Scroll ends when either finger leaves; the other one does nothing until all are up.
            scrollPointer = -1
            cursorPointer = -2
            return
        }
        if (id == cursorPointer) {
            if (cursorPending && !cancelled) pressCursorButton()  // a quick tap: press now, release right after
            cursorPending = false
            releaseCursorButton()
            cursorPointer = -1
        }
    }

    /**
     * The fingers Android reports now ([ids]). A finger the engine still counts but Android no longer lists never sent
     * its "up" (a gesture taken by the system, a lost event): whatever it held is let go, so nothing stays pressed.
     */
    fun syncPointers(ids: IntArray, now: Long) {
        if (pointers.isEmpty()) return
        val gone = pointers.filter { it !in ids }
        for (id in gone) {
            pointers -= id
            lift(id, 0f, 0f, now, cancelled = true)
        }
        if (pointers.isEmpty() && cursorPointer == -2) cursorPointer = -1
    }

    // ---------------------------------------------------------------- time

    private var lastTick = 0L

    /** Whether [tick] has work: something is held, repeating, playing or still moving. */
    val busy: Boolean
        get() = pointers.isNotEmpty() || macros.isNotEmpty() || taps.isNotEmpty() || cursorPending ||
            swipes.any { it.x != 0f || it.y != 0f || it.accX != 0f || it.accY != 0f } ||
            items.any { it.latched && it.el.press == ControlElement.Press.TURBO }

    /** Called every few milliseconds while [busy]: turbo, macros, taps, mouse sticks, swipes through a stick. */
    fun tick(now: Long) {
        val dtMs = if (lastTick == 0L) 8L else (now - lastTick).coerceIn(1L, 100L)
        lastTick = now
        tickNow(now, dtMs)
        // The next movement starts a new clock: until 0.3.8 its first step counted the whole rest before it (up to
        // 100 ms), and a mouse stick jumped at the first touch.
        if (!busy) lastTick = 0L
    }

    private fun tickNow(now: Long, dtMs: Long) {
        val dt = dtMs / 1000f
        if (cursorPending && now >= cursorPressAt) pressCursorButton()
        for (it in items) {
            val e = it.el
            if (e.press == ControlElement.Press.TURBO && it.pressed && !it.isService && !it.isWheel && !it.isStick && !it.isTouchpad &&
                (e.bind != ControlElement.Bind.MACRO || e.chord) && e.bind != ControlElement.Bind.LAYER
            ) {
                // Half of each period down, half up, counted from the press.
                val on = ((now - it.pressedAt) * e.turboHz / 500L) % 2L == 0L
                if (on && !it.engaged) engage(it) else if (!on && it.engaged) disengage(it)
            }
            if (e.bind == ControlElement.Bind.MOUSE_STICK && it.isStick && it.pointer >= 0) {
                val len = hypot(it.nx, it.ny)
                if (len > 0f) {
                    val k = ControlMath.response(len, e.dead, e.curve) / len * MOUSE_STICK_POINTS_PER_SEC * dt * lookSens / 100f * e.sens / 100f
                    val dx = it.nx * k * (if (e.invertX) -1f else 1f)
                    val dy = -it.ny * k * (if (e.invertY) -1f else 1f)
                    if (dx != 0f || dy != 0f) mouseBy(dx, dy)
                }
            }
        }
        if (macros.isNotEmpty()) {
            val it = macros.iterator()
            while (it.hasNext()) {
                val m = it.next()
                if (now < m.until) continue
                val steps = m.item.el.steps
                if (m.down) {
                    steps.getOrNull(m.index)?.let { a -> hold(a, false) }
                    m.down = false
                    m.index++
                    m.until = now + m.item.el.stepMs
                    if (m.index >= steps.size) {
                        m.item.running = false
                        it.remove()
                    }
                } else {
                    hold(steps[m.index], true)
                    m.down = true
                    m.until = now + m.item.el.stepMs
                }
            }
        }
        if (taps.isNotEmpty()) {
            val it = taps.iterator()
            while (it.hasNext()) {
                val t = it.next()
                if (now >= t.until) {
                    hold(t.action, false)
                    it.remove()
                }
            }
        }
        for (s in swipes) {
            if (s.accX == 0f && s.accY == 0f && s.x == 0f && s.y == 0f) continue
            // The finger's speed is the stick's deflection; it eases in and falls back when the finger stops.
            val tx = s.accX / dt / SWIPE_FULL_SPEED
            val ty = -s.accY / dt / SWIPE_FULL_SPEED
            s.accX = 0f
            s.accY = 0f
            s.x += (tx - s.x) * 0.55f
            s.y += (ty - s.y) * 0.55f
            if (tx == 0f && ty == 0f && abs(s.x) < 0.02f && abs(s.y) < 0.02f) {
                s.x = 0f
                s.y = 0f
            }
            padDirty = true
        }
        flushPad()
    }

    // ---------------------------------------------------------------- gyroscope

    private var gyroX = 0f
    private var gyroY = 0f

    private fun gyroToStick(): Boolean = gyroMode != GYRO_OFF && !isKbm

    private fun gyroActive(): Boolean {
        if (!enabled || gyroMode == GYRO_OFF || profile == null) return false
        if (isKbm && menuMode) return false
        return gyroMode == GYRO_ALWAYS || items.any { it.el.gyro && (it.pressed || it.latched) }
    }

    /**
     * The phone turns: [yawRight] and [pitchUp] in rad/s as the player sees them (turning the screen to the right,
     * tilting its top towards oneself), over [dt] seconds. A keyboard-and-mouse layout gets mouse movement, a
     * controller layout the right stick.
     */
    fun gyro(yawRight: Float, pitchUp: Float, dt: Float) {
        if (!gyroActive()) {
            if (gyroX != 0f || gyroY != 0f) {
                gyroX = 0f
                gyroY = 0f
                padDirty = true
                flushPad()
            }
            return
        }
        val k = gyroSens / 100f
        val yaw = (if (abs(yawRight) < GYRO_NOISE) 0f else yawRight) * (if (gyroInvertX) -1f else 1f)
        val pitch = (if (abs(pitchUp) < GYRO_NOISE) 0f else pitchUp) * (if (gyroInvertY) -1f else 1f)
        if (isKbm) {
            val dx = yaw * GYRO_POINTS_PER_RAD * k * dt
            val dy = -pitch * GYRO_POINTS_PER_RAD * k * dt
            if (dx != 0f || dy != 0f) sink.mouseMove(dx, dy)
        } else {
            gyroX = (yaw * k / GYRO_FULL_RATE).coerceIn(-1f, 1f)
            gyroY = (pitch * k / GYRO_FULL_RATE).coerceIn(-1f, 1f)
            padDirty = true
            flushPad()
        }
    }

    // ---------------------------------------------------------------- neutral

    /** Neutral state to the game: keys, buttons, latches, sticks, macros and the cursor released. */
    fun reset() {
        for (it in items) {
            it.pressed = false
            it.latched = false
            it.running = false
            it.pointer = -1
            it.nx = 0f
            it.ny = 0f
            it.ox = it.cx
            it.oy = it.cy
            it.sector = -1
            it.aiming = false
            it.held.clear()
            it.edgeHeld = null
            it.dirs.fill(false)
        }
        macros.clear()
        taps.clear()
        for (k in keyRefs.keys.toList()) sink.key(k, false)
        keyRefs.clear()
        for (b in mouseRefs.keys.toList()) sink.mouseButton(b, false)
        mouseRefs.clear()
        padRefs.clear()
        for (s in swipes) {
            s.accX = 0f
            s.accY = 0f
            s.x = 0f
            s.y = 0f
        }
        gyroX = 0f
        gyroY = 0f
        cursorButton = -1
        cursorPending = false
        cursorPointer = -1
        scrollPointer = -1
        lookPointer = -1
        steerPointer = -1
        steerButton = -1
        pairPointer = -1
        clickAt = 0L
        rmbArmed = false
        pointers.clear()
        padDirty = true
        flushPad()
    }
}
