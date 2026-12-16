package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.os.SystemClock
import android.view.Choreographer
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.widget.FrameLayout
import kotlin.math.min

/**
 * The game screen's root. While the window holds the mouse (pointer capture) Android hands the mouse's motion to the view
 * that has the focus; the root takes it on the way there, whichever view that is.
 */
class GameRoot(ctx: Context) : FrameLayout(ctx) {
    var onCapturedPointer: ((MotionEvent) -> Boolean)? = null

    override fun dispatchCapturedPointerEvent(event: MotionEvent): Boolean =
        onCapturedPointer?.invoke(event) == true || super.dispatchCapturedPointerEvent(event)
}

/**
 * A real keyboard and mouse (USB / Bluetooth) as the Mac's. Keys go to the game by their place on the keyboard
 * (HardwareKeys) with the character they type. The mouse is taken over from Android while the game plays (pointer capture):
 * its motion arrives as it is and does not end at the edge of the screen, so the camera turns without a stop; while the
 * game's cursor is free the motion steers an arrow of ours ([arrow]), as the on-screen controls' mouse mode does. The
 * mouse goes back to Android whenever the game does not play: the settings, the layout editor, the loading picture,
 * another window.
 *
 * A controller that plays as a mouse and keys ([pad], for games that do not read controllers) goes the same way: its stick
 * steers the same arrow.
 *
 * What the devices' events mean is KeyMouseLogic and PadMouseLogic (no Android in them, tests/test_controls).
 */
class KeyboardMouse(
    private val activity: Activity,
    /** The game's picture in the window. */
    private val picture: View,
    /** The game is on screen and nothing of ours is over it: keys and the mouse are the game's. */
    private val gamePlays: () -> Boolean,
    /** The runtime is there to be told. */
    private val runtimeAlive: () -> Boolean,
    /** A key or the mouse was used in the game. */
    private val onUsed: () -> Unit,
    /** Ctrl + Alt + M: the settings open or close. */
    private val onSettings: () -> Unit,
) : KeyMouseSink {
    companion object {
        private const val POLL_MS = 150L
        private const val NUDGE_MS = 500L
        private const val ASK_AGAIN_MS = 1000L

        private fun has(d: InputDevice, source: Int) = d.sources and source == source

        private fun isMouse(d: InputDevice, pads: List<InputDevice>): Boolean =
            d.isExternal && PhysicalGamepad.rejectReason(d) == null && PointerSources.isPointer(d.sources) &&
                // The touchpad of a DualShock / DualSense comes as a mouse of its own with the controller's ids.
                pads.none { it.vendorId == d.vendorId && it.productId == d.productId }

        /**
         * A keyboard, not the phone's own buttons (those are built in and have no letters) and not a controller; a
         * keyboard that calls itself a gamepad as well (some wireless receivers do) has letters and no sticks.
         */
        private fun isKeyboard(d: InputDevice): Boolean {
            if (PhysicalGamepad.rejectReason(d) != null || !has(d, InputDevice.SOURCE_KEYBOARD)) return false
            val letters = d.keyboardType == InputDevice.KEYBOARD_TYPE_ALPHABETIC
            if (PhysicalGamepad.isController(d)) return letters && !has(d, InputDevice.SOURCE_JOYSTICK)
            // Without letters: a number pad or a remote. Headphones with buttons are keyboards to Android as well: not here.
            return letters || d.isExternal && d.hasKeys(KeyEvent.KEYCODE_NUMPAD_1, KeyEvent.KEYCODE_DPAD_UP).any { it }
        }

        /** A mouse or a touchpad is connected (the overlay shows its speed then). */
        fun mousePresent(): Boolean {
            val pads = PhysicalGamepad.devices()
            return InputDevice.getDeviceIds().toList().mapNotNull { InputDevice.getDevice(it) }.any { isMouse(it, pads) }
        }
    }

    private val keys = KeyboardLogic(this)
    private val mouse = MouseLogic(this)
    private val touchpad = TouchpadLogic(mouse)
    private val pad = PadMouseLogic(object : PadMouseSink {
        override fun key(code: Int, down: Boolean) {
            if (runtimeAlive()) MachlatorJni.nativeKey(code, down)
        }
        override fun buttons(bits: Int) = mouse.setPadButtons(bits)
        override fun move(dx: Float, dy: Float) = mouse.move(dx, dy, 100)  // PadMouseLogic.speed is in it already
        override fun point(nx: Float, ny: Float) = mouse.moveTo(nx, ny)
        override fun wheel(steps: Float) = mouse.wheel(0f, steps)
    })

    /** Speed of the mouse, percent (LiveSettings.mouseSpeed). */
    var speed: Int
        get() = mouse.speed
        set(v) { mouse.speed = v }

    /** Speed of the controller's right stick as a mouse, percent (LiveSettings.padMouseSpeed). */
    var padSpeed: Int
        get() = pad.speed
        set(v) { pad.speed = v }

    /** What the controller's left stick and buttons send (LiveSettings.padMap); set again after a change in it. */
    var padMap: PadMouseMap
        get() = pad.map
        set(v) { pad.map = v }

    /** Where the free cursor is. Placed by its translation, like the on-screen controls' pointer. */
    val arrow = PointerView(activity)

    /**
     * Holds the window's focus while a keyboard or a mouse plays: without a focused view Android gives a captured mouse to
     * nobody and keeps the first arrow key for itself (it ends the touch mode). Not a text field, so no screen keyboard
     * and no input method takes part.
     */
    val focusHolder = object : View(activity) {
        override fun onPointerCaptureChange(hasCapture: Boolean) {
            super.onPointerCaptureChange(hasCapture)
            captureChanged(hasCapture)
        }
    }.apply {
        isFocusable = true
        isFocusableInTouchMode = true
        defaultFocusHighlightEnabled = false
        importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
    }

    private var keyboards: Set<Int> = emptySet()  // device ids
    private var mice: Set<Int> = emptySet()
    private var lastReport = ""

    private var playing = false
    /** The mouse (or a controller in its place) was the last thing that moved the cursor, not a finger: the arrow is shown. */
    private var steering = false
    /** It was the controller. */
    private var padSteers = false
    private var ticking = false
    private var lastTickNs = 0L
    private var cursorHidden = false
    private var lastMouseMs = 0L
    private var lastNudgeMs = 0L
    private var askedMs = 0L
    private var refusals = 0
    private var captureLines = 0
    private val place = IntArray(2)

    // ---------------------------------------------------------------- what goes to the game

    override fun key(code: Int, down: Boolean, character: Int, repeat: Boolean) {
        if (runtimeAlive()) MachlatorJni.nativeHardwareKey(code, down, character, repeat)
    }

    override fun mouseButton(button: Int, down: Boolean) {
        if (runtimeAlive()) MachlatorJni.nativeMouseButton(button, down)
    }

    override fun mouseMove(dx: Float, dy: Float) = MachlatorJni.nativeMouseMove(dx, dy)
    override fun mousePointer(nx: Float, ny: Float, dnx: Float, dny: Float) = MachlatorJni.nativeMousePointer(nx, ny, dnx, dny)
    override fun mouseScroll(dx: Float, dy: Float) = MachlatorJni.nativeMouseScroll(dx, dy)

    // ---------------------------------------------------------------- devices, who has the mouse

    /** Input devices came or went (and once at the start). */
    fun devicesChanged() {
        val pads = PhysicalGamepad.devices()
        val all = InputDevice.getDeviceIds().toList().mapNotNull { InputDevice.getDevice(it) }
        val k = all.filter { isKeyboard(it) }
        val m = all.filter { isMouse(it, pads) }
        keyboards = k.map { it.id }.toSet()
        mice = m.map { it.id }.toSet()
        fun names(l: List<InputDevice>) = if (l.isEmpty()) "none" else l.joinToString(", ") { "'${it.name}'" }
        val report = "Keyboards: ${names(k)}; mice and touchpads: ${names(m)}"
        if (report != lastReport) {
            lastReport = report
            MachlatorJni.nativeLogLine(report)
        }
        // What was held on a device that is gone has no "up" to come.
        if (keyboards.isEmpty()) keys.releaseAll()
        if (mice.isEmpty()) {
            mouse.setButtons(0)
            if (!padSteers) steering = false
        }
        update()
        poll()
    }

    private fun poll() {
        focusHolder.removeCallbacks(poller)
        if (keyboards.isNotEmpty() || mice.isNotEmpty() || padSteers) focusHolder.postDelayed(poller, POLL_MS)
    }

    /** The screen is going away. */
    fun stop() {
        focusHolder.removeCallbacks(poller)
    }

    /** Who has the keys and the mouse now: call it when anything came over the game or went. */
    fun update() {
        val now = gamePlays()
        if (playing && !now) {
            keys.releaseAll()
            pad.releaseAll()
            touchpad.cancel()
            mouse.releaseAll()
        }
        playing = now
        if (playing && (keyboards.isNotEmpty() || mice.isNotEmpty())) {
            val f = activity.currentFocus
            // The field that takes the screen keyboard's text keeps the focus it has.
            if (f !== focusHolder && f !is GameTextInput) focusHolder.requestFocus()
        }
        val want = playing && mice.isNotEmpty()
        val have = focusHolder.hasPointerCapture()
        if (want && !have) {
            val t = SystemClock.uptimeMillis()
            if (t - askedMs >= ASK_AGAIN_MS) {
                if (askedMs != 0L && ++refusals == 3) {
                    MachlatorJni.nativeLogLine("Mouse: Android does not hand it to the game's window (asked $refusals times); its own pointer is used")
                }
                askedMs = t
                focusHolder.requestPointerCapture()
            }
        } else if (!want) {
            askedMs = 0L
            if (have) focusHolder.releasePointerCapture()
        }
        updateArrow()
    }

    /** The window got the mouse or lost it (asked for in [update], or Android's own doing). */
    private fun captureChanged(has: Boolean) {
        if (has) refusals = 0
        if (captureLines < 24) {
            captureLines++
            MachlatorJni.nativeLogLine(if (has) "Mouse: the game's window holds it" else "Mouse: back with Android")
        }
        updateArrow()
    }

    /**
     * A finger is on the game: the cursor is its own now, the arrow goes until the mouse moves again. [steers]: the layout
     * on the screen moves the cursor with fingers; a virtual gamepad does not, and its stick may be what moves the arrow.
     */
    fun fingerUsed(steers: Boolean) {
        if (padSteers && !steers) return
        steering = false
        padSteers = false
        updateArrow()
    }

    // ---------------------------------------------------------------- a controller as a mouse and keys

    /** The controller's state (PadRouter sends it here when the controller is a mouse and keys). */
    fun pad(buttons: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float) {
        if (!playing) return  // let go of everything when the game stopped playing (update)
        val rest = buttons == 0 && lx == 0f && ly == 0f && rx == 0f && ry == 0f && lt == 0f && rt == 0f
        if (!rest) {
            lastMouseMs = SystemClock.uptimeMillis()
            if (!steering) cursorHidden = MachlatorJni.nativeIsCursorHidden()
            steering = true
            if (!padSteers) {
                padSteers = true
                poll()
            }
            follow()
        }
        pad.state(buttons, lx, ly, rx, ry, lt, rt)
        updateArrow()
        tick()
    }

    /** The controller is gone, or it is a controller in the game again. */
    fun padGone() {
        pad.releaseAll()
        if (!padSteers) return
        padSteers = false
        steering = false
        updateArrow()
    }

    /** While a stick or a wheel button is held the mouse goes on by itself, once for every picture of the screen. */
    private fun tick() {
        if (ticking || !playing || !pad.moves) return
        ticking = true
        lastTickNs = System.nanoTime()
        Choreographer.getInstance().postFrameCallback(ticker)
    }

    private val ticker = object : Choreographer.FrameCallback {
        override fun doFrame(frameTimeNanos: Long) {
            if (!playing || !pad.moves) {
                ticking = false
                return
            }
            val dt = ((frameTimeNanos - lastTickNs) / 1e9f).coerceIn(0f, 0.05f)
            lastTickNs = frameTimeNanos
            lastMouseMs = SystemClock.uptimeMillis()
            follow()
            pad.tick(dt)
            updateArrow()
            Choreographer.getInstance().postFrameCallback(this)
        }
    }

    /** The shape of the picture and what the game has done with its cursor. */
    private fun follow() {
        mouse.aspect = picture.width / picture.height.coerceAtLeast(1).toFloat()
        pad.aspect = mouse.aspect
        followGame()
    }

    private val poller = object : Runnable {
        override fun run() {
            update()
            if (playing && steering) {
                followGame()
                cursorHidden = MachlatorJni.nativeIsCursorHidden()
                // As ControlsView: a game looks at its cursor lock when the mouse moves, so a resting mouse sends a move by
                // nothing now and then and a menu that opened or closed by itself is noticed.
                val now = SystemClock.uptimeMillis()
                if (now - lastMouseMs >= NUDGE_MS && now - lastNudgeMs >= NUDGE_MS) {
                    lastNudgeMs = now
                    MachlatorJni.nativeMouseMove(0f, 0f)
                }
                updateArrow()
            }
            focusHolder.postDelayed(this, POLL_MS)
        }
    }

    /** What the game has done with its cursor since the last event. */
    private fun followGame() {
        mouse.locked = MachlatorJni.nativeGetCursorMode() == 2
        pad.locked = mouse.locked
        if (mouse.locked) return
        val at = MachlatorJni.nativeTakeCursorWarp()
        if (at != -1L) mouse.warped(Float.fromBits((at ushr 32).toInt()), Float.fromBits(at.toInt()))
    }

    private fun updateArrow() {
        // Without the capture the system shows its own pointer (for a mouse, not for a controller). A game that hid the
        // cursor draws one itself, or wants none.
        val on = playing && steering && !mouse.locked && !cursorHidden && (padSteers || focusHolder.hasPointerCapture()) &&
            picture.width > 0
        if (!on) {
            if (arrow.visibility != View.INVISIBLE) arrow.visibility = View.INVISIBLE
            return
        }
        arrow.setUnit(min(picture.width, picture.height) / 100f)
        arrow.held = mouse.buttons != 0
        arrow.placeTip(picture.x + mouse.x * picture.width, picture.y + mouse.y * picture.height)
        if (arrow.visibility != View.VISIBLE) arrow.visibility = View.VISIBLE
    }

    // ---------------------------------------------------------------- the mouse

    private fun mouseEvent() {
        lastMouseMs = SystemClock.uptimeMillis()
        if (!steering) {
            steering = true
            cursorHidden = MachlatorJni.nativeIsCursorHidden()
        }
        padSteers = false
        follow()
    }

    /** The mouse while the window holds it (GameRoot): motion in the mouse's own steps, a touchpad's bare fingers. */
    fun onCaptured(ev: MotionEvent): Boolean {
        if (!playing) return true
        mouseEvent()
        if (ev.isFromSource(InputDevice.SOURCE_TOUCHPAD)) bareFingers(ev) else capturedMouse(ev)
        updateArrow()
        onUsed()
        return true
    }

    private fun capturedMouse(ev: MotionEvent) {
        when (ev.actionMasked) {
            // One of these comes with every report of the mouse; the button events beside it repeat its motion.
            MotionEvent.ACTION_MOVE, MotionEvent.ACTION_HOVER_MOVE, MotionEvent.ACTION_DOWN, MotionEvent.ACTION_UP -> {
                var dx = ev.x
                var dy = ev.y
                for (i in 0 until ev.historySize) {
                    dx += ev.getHistoricalX(i)
                    dy += ev.getHistoricalY(i)
                }
                mouse.move(dx, dy)
            }
            MotionEvent.ACTION_SCROLL -> wheel(ev)
            MotionEvent.ACTION_CANCEL -> {
                mouse.releaseAll()
                return
            }
        }
        mouse.setButtons(ev.buttonState)
    }

    private fun wheel(ev: MotionEvent) = mouse.wheel(ev.getAxisValue(MotionEvent.AXIS_HSCROLL), ev.getAxisValue(MotionEvent.AXIS_VSCROLL))

    private fun bareFingers(ev: MotionEvent) {
        val width = ev.device?.getMotionRange(MotionEvent.AXIS_X, InputDevice.SOURCE_TOUCHPAD)?.range?.takeIf { it > 0f } ?: 1000f
        /** The first finger, or the point between the first two, without the finger at [but]. */
        fun at(but: Int = -1): Pair<Float, Float> {
            val on = (0 until ev.pointerCount).filter { it != but }.take(2)
            if (on.isEmpty()) return 0f to 0f
            return on.map { ev.getX(it) }.average().toFloat() / width to on.map { ev.getY(it) }.average().toFloat() / width
        }
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> at().let { (x, y) -> touchpad.fingers(ev.pointerCount, x, y, ev.eventTime) }
            MotionEvent.ACTION_POINTER_UP -> at(ev.actionIndex).let { (x, y) -> touchpad.fingers(ev.pointerCount - 1, x, y, ev.eventTime) }
            MotionEvent.ACTION_UP -> at().let { (x, y) -> touchpad.fingers(0, x, y, ev.eventTime) }
            MotionEvent.ACTION_MOVE -> at().let { (x, y) -> touchpad.move(x, y) }
            MotionEvent.ACTION_BUTTON_PRESS, MotionEvent.ACTION_BUTTON_RELEASE -> touchpad.press(ev.buttonState)
            MotionEvent.ACTION_SCROLL -> wheel(ev)
            MotionEvent.ACTION_CANCEL -> touchpad.cancel()
        }
    }

    /**
     * The mouse as Android's own pointer, over the game (Activity.dispatchTouchEvent / dispatchGenericMotionEvent): the
     * moment before the window holds it, or a system that does not hand it over. True: it was the game's.
     */
    fun onPointer(ev: MotionEvent): Boolean {
        if (!playing || ev.deviceId !in mice || !ev.isFromSource(InputDevice.SOURCE_MOUSE)) return false
        mouseEvent()
        picture.getLocationInWindow(place)
        when (ev.actionMasked) {
            MotionEvent.ACTION_HOVER_MOVE, MotionEvent.ACTION_HOVER_ENTER, MotionEvent.ACTION_MOVE, MotionEvent.ACTION_DOWN,
            MotionEvent.ACTION_UP -> mouse.moveTo((ev.x - place[0]) / picture.width.coerceAtLeast(1),
                (ev.y - place[1]) / picture.height.coerceAtLeast(1))
            MotionEvent.ACTION_SCROLL -> wheel(ev)
        }
        mouse.setButtons(if (ev.actionMasked == MotionEvent.ACTION_CANCEL) 0 else ev.buttonState)
        onUsed()
        return true
    }

    // ---------------------------------------------------------------- the keyboard

    /** True: the key was the game's, or ours. */
    fun onKey(ev: KeyEvent): Boolean {
        // The side buttons of a mouse also come as Back and Forward; the game gets them as buttons.
        if ((ev.keyCode == KeyEvent.KEYCODE_BACK || ev.keyCode == KeyEvent.KEYCODE_FORWARD) &&
            (ev.isFromSource(InputDevice.SOURCE_MOUSE) || ev.isFromSource(InputDevice.SOURCE_MOUSE_RELATIVE))) return playing
        if (ev.deviceId !in keyboards) return false
        if (ev.keyCode == KeyEvent.KEYCODE_M && ev.isCtrlPressed && ev.isAltPressed) {
            if (ev.action == KeyEvent.ACTION_DOWN && ev.repeatCount == 0) onSettings()
            return true
        }
        val key = HardwareKeys.macKey(ev.scanCode)
        if (key == HardwareKeys.NONE) return false
        if (ev.action == KeyEvent.ACTION_UP) return keys.up(key)
        if (!playing || ev.action != KeyEvent.ACTION_DOWN) return false
        keys.down(key, ev.unicodeChar)
        onUsed()
        return true
    }
}
