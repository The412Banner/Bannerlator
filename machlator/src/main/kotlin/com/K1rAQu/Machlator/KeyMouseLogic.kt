package com.K1rAQu.Machlator

import kotlin.math.abs

// What a connected (USB / Bluetooth) keyboard and mouse do in the game, without an Android class: KeyboardMouse hands
// over the events of the devices, this file says which Mac key a key is, keeps what is held and where the pointer is,
// and sends the game's keys and mouse to a KeyMouseSink (the runtime, through MachlatorJni). The PC test
// (tests/test_controls) drives the same code with a recording sink.

/** Where the keys and the mouse go. */
interface KeyMouseSink {
    /** [character]: what the key types in the phone's layout (a code point, 0 = unknown); [repeat]: the key is being held. */
    fun key(code: Int, down: Boolean, character: Int, repeat: Boolean)
    /** 0 left, 1 right, 2 middle, 3 and 4 the side buttons. */
    fun mouseButton(button: Int, down: Boolean)
    /** The mouse of a game that has locked its cursor: points, + = right / down. */
    fun mouseMove(dx: Float, dy: Float)
    /** The free cursor at a point of the picture (0..1 from its top left) and how far the mouse itself went. */
    fun mousePointer(nx: Float, ny: Float, dnx: Float, dny: Float)
    /** Wheel steps, +dy = up. */
    fun mouseScroll(dx: Float, dy: Float)
}

/**
 * Whether a device is a mouse or a touchpad, by the sources Android gives it (InputDevice.SOURCE_*). A mouse has one
 * source while it is Android's pointer and another while a window holds it (CursorInputMapper: MOUSE_RELATIVE), and the
 * change is announced as a change of the device. Up to 0.3.97 only the first was taken for a mouse: the moment the game got
 * the mouse it "was gone", was handed back, "came" again, and so on. The pointer blinked, and it reached the edges of the
 * screen and Android's gestures there.
 */
object PointerSources {
    const val MOUSE = 0x2002
    const val MOUSE_RELATIVE = 0x20004
    const val TOUCHPAD = 0x100008

    fun isPointer(sources: Int): Boolean =
        sources and MOUSE == MOUSE || sources and MOUSE_RELATIVE == MOUSE_RELATIVE || sources and TOUCHPAD == TOUCHPAD
}

/**
 * The Mac key (MacKeys: kVK_*) at the place of a key. Android passes on the kernel's own code of the key
 * (KeyEvent.getScanCode: KEY_* of linux/input-event-codes.h), which names the place on the keyboard whatever is printed
 * on it, and so does a Mac's key code. The same table as linux/host/host_input.cpp, with the keys only PC and ISO / JIS
 * keyboards have.
 */
object HardwareKeys {
    /** Not a key of a Mac: it keeps its meaning in Android (volume, media, Back, Print Screen...). */
    const val NONE = -1

    private const val X = NONE
    private val PLACES = intArrayOf(
        X, 0x35, 0x12, 0x13, 0x14, 0x15, 0x17, 0x16, 0x1A, 0x1C,     // 0..9: -, Esc, 1..8
        0x19, 0x1D, 0x1B, 0x18, 0x33, 0x30, 0x0C, 0x0D, 0x0E, 0x0F,  // 10..19: 9 0 - = Backspace Tab Q W E R
        0x11, 0x10, 0x20, 0x22, 0x1F, 0x23, 0x21, 0x1E, 0x24, 0x3B,  // 20..29: T Y U I O P [ ] Enter LCtrl
        0x00, 0x01, 0x02, 0x03, 0x05, 0x04, 0x26, 0x28, 0x25, 0x29,  // 30..39: A S D F G H J K L ;
        0x27, 0x32, 0x38, 0x2A, 0x06, 0x07, 0x08, 0x09, 0x0B, 0x2D,  // 40..49: ' ` LShift \ Z X C V B N
        0x2E, 0x2B, 0x2F, 0x2C, 0x3C, 0x43, 0x3A, 0x31, 0x39, 0x7A,  // 50..59: M , . / RShift KP* LAlt Space Caps F1
        0x78, 0x63, 0x76, 0x60, 0x61, 0x62, 0x64, 0x65, 0x6D, 0x47,  // 60..69: F2..F10 NumLock (Clear)
        0x6B, 0x59, 0x5B, 0x5C, 0x4E, 0x56, 0x57, 0x58, 0x45, 0x53,  // 70..79: ScrollLock (F14) KP7 KP8 KP9 KP- KP4..6 KP+ KP1
        0x54, 0x55, 0x52, 0x41, X, X, 0x0A, 0x67, 0x6F, 0x5E,        // 80..89: KP2 KP3 KP0 KP. - - ISO key F11 F12 JIS _
        X, X, X, X, X, X, 0x4C, 0x3E, 0x4B, X,                       // 90..99: ... KPEnter RCtrl KP/ PrintScreen
        0x3D, X, 0x73, 0x7E, 0x74, 0x7B, 0x7C, 0x77, 0x7D, 0x79,     // 100..109: RAlt - Home Up PgUp Left Right End Down PgDn
        0x72, 0x75, X, X, X, X, X, 0x51, X, 0x71,                    // 110..119: Insert (Help) Delete ... KP= - Pause (F15)
        X, X, X, X, 0x5D, 0x37, 0x36, 0x6E,                          // 120..127: ... JIS Yen LMeta RMeta Menu
    )
    private val F13_TO_F20 = intArrayOf(0x69, 0x6B, 0x71, 0x6A, 0x40, 0x4F, 0x50, 0x5A)  // 183..190

    fun macKey(scanCode: Int): Int = when (scanCode) {
        in PLACES.indices -> PLACES[scanCode]
        in 183..190 -> F13_TO_F20[scanCode - 183]
        else -> NONE
    }

    /** Shift, Control, Option, Command, Caps Lock: keys that do not repeat and type nothing. */
    fun isModifier(macKey: Int): Boolean = macKey in 0x36..0x3E
}

/** The keyboard: which keys the game was told are down. */
class KeyboardLogic(private val out: KeyMouseSink) {
    private val held = LinkedHashMap<Int, Int>()  // Mac key -> the character it typed

    /** A key went down, or Android repeats a held one. */
    fun down(macKey: Int, character: Int) {
        // Only what can stand in a text: Enter, Tab, Backspace and the rest have the Mac's own character, which is not Android's.
        val c = if (HardwareKeys.isModifier(macKey) || character < 0x20 || character == 0x7F) 0 else character
        val repeat = macKey in held
        if (repeat && HardwareKeys.isModifier(macKey)) return
        held[macKey] = c
        out.key(macKey, true, c, repeat)
    }

    /** False: the game never heard of its "down" (pressed while the settings were open), so it is not the game's. */
    fun up(macKey: Int): Boolean {
        val c = held.remove(macKey) ?: return false
        out.key(macKey, false, c, false)
        return true
    }

    /** Nothing stays held: the settings open, the window loses the focus, the game goes to the background. */
    fun releaseAll() {
        for ((k, c) in held.toList()) {
            held.remove(k)
            out.key(k, false, c, false)
        }
    }
}

/**
 * The mouse. While the game has its cursor locked only the motion counts (the camera); otherwise the mouse steers a
 * pointer of ours over the picture, which the game's cursor follows.
 */
class MouseLogic(private val out: KeyMouseSink) {
    companion object {
        /** Android's MotionEvent.BUTTON_* and the Mac's button numbers. */
        private val BUTTONS = arrayOf(1 to 0, 2 to 1, 4 to 2, 8 to 3, 16 to 4)
        /** One step of the mouse is this part of the picture's height: 800 steps an inch cross a wide screen in three inches. */
        private const val STEPS_PER_HEIGHT = 1080f
    }

    /** The game has locked its cursor (nativeGetCursorMode() == 2); set before every event. */
    var locked = false
        set(v) {
            if (field == v) return
            field = v
            restX = 0f
            restY = 0f
        }
    /** Percent. */
    var speed = 100
    /** Width of the picture over its height. */
    var aspect = 16f / 9f

    var x = 0.5f
        private set
    var y = 0.5f
        private set
    /** Buttons the game was told are down, Android's bits: the mouse's and those a controller holds (PadMouseLogic). */
    var buttons = 0
        private set
    private var ofMouse = 0
    private var ofPad = 0

    // What a move in whole points left over: the camera gets whole numbers, as from a Mac's mouse, and nothing is lost
    // below 100 %.
    private var restX = 0f
    private var restY = 0f

    /** The mouse went by so many of its own steps, + = right / down; [percent]: the speed they count at. */
    fun move(dx: Float, dy: Float, percent: Int = speed) {
        if (dx == 0f && dy == 0f) return
        val k = percent / 100f
        if (locked) {
            restX += dx * k
            restY += dy * k
            val wx = restX.toInt()
            val wy = restY.toInt()
            if (wx == 0 && wy == 0) return
            restX -= wx
            restY -= wy
            out.mouseMove(wx.toFloat(), wy.toFloat())
        } else {
            val ny = dy * k / STEPS_PER_HEIGHT
            val nx = dx * k / STEPS_PER_HEIGHT / aspect.coerceAtLeast(0.1f)
            pointer(x + nx, y + ny, nx, ny)
        }
    }

    /**
     * The system's own pointer is at this point of the picture: a phone that does not hand the mouse over (no pointer
     * capture). It stops at the edges of the screen, and the camera with it.
     */
    fun moveTo(nx: Float, ny: Float) {
        val dx = nx - x
        val dy = ny - y
        if (dx == 0f && dy == 0f) return
        if (locked) {
            x = nx
            y = ny
            val h = STEPS_PER_HEIGHT * speed / 100f
            out.mouseMove(dx * h * aspect, dy * h)
        } else {
            pointer(nx, ny, dx, dy)
        }
    }

    private fun pointer(nx: Float, ny: Float, dnx: Float, dny: Float) {
        x = nx.coerceIn(0f, 1f)
        y = ny.coerceIn(0f, 1f)
        out.mousePointer(x, y, dnx, dny)
    }

    /** The game put its free cursor somewhere itself: the pointer goes on from there. */
    fun warped(nx: Float, ny: Float) {
        x = nx.coerceIn(0f, 1f)
        y = ny.coerceIn(0f, 1f)
    }

    /** All buttons of the mouse held now (Android's bits); the changes go to the game. */
    fun setButtons(state: Int) {
        ofMouse = state
        sendButtons()
    }

    /** The same for the buttons a controller holds: one that both hold is let go when both have. */
    fun setPadButtons(state: Int) {
        ofPad = state
        sendButtons()
    }

    private fun sendButtons() {
        val state = ofMouse or ofPad
        for ((bit, button) in BUTTONS) {
            val now = state and bit != 0
            if (now == (buttons and bit != 0)) continue
            buttons = buttons xor bit
            out.mouseButton(button, now)
        }
    }

    /** Android's wheel axes: up and right are +; a Mac counts the sideways wheel the other way. */
    fun wheel(h: Float, v: Float) {
        if (h != 0f || v != 0f) out.mouseScroll(if (h == 0f) 0f else -h, v)
    }

    fun releaseAll() {
        ofPad = 0
        setButtons(0)
        restX = 0f
        restY = 0f
    }
}

/**
 * The touchpad of a keyboard case: with the mouse handed over to the game Android no longer makes a pointer of it, it
 * reports bare fingers. One finger moves, two turn the wheel; a short tap clicks (two fingers: the right button), and so
 * does the pad pressed down.
 */
class TouchpadLogic(private val mouse: MouseLogic) {
    companion object {
        private const val TAP_MS = 220L
        /** How far a tap may slip, and how far two fingers go for one step of the wheel: parts of the pad's width. */
        private const val TAP_SLIP = 0.02f
        private const val WHEEL_STEP = 0.04f
        /** A finger across the whole pad, in steps of a mouse. */
        private const val STEPS_PER_PAD = 1600f
        private const val LEFT = 1
        private const val RIGHT = 2
    }

    private var count = 0
    private var most = 0
    private var since = 0L
    private var way = 0f
    private var lastX = 0f
    private var lastY = 0f
    private var wheelX = 0f
    private var wheelY = 0f
    private var clicked = false

    /** The fingers on the pad changed: [n] now, the first one (two: the point between them) at [x], [y], in parts of the pad's width. */
    fun fingers(n: Int, x: Float, y: Float, nowMs: Long) {
        if (count == 0 && n > 0) {
            since = nowMs
            way = 0f
            most = 0
            clicked = false
        }
        if (n > most) most = n
        if (n == 0 && count > 0 && !clicked && nowMs - since <= TAP_MS && way <= TAP_SLIP && most <= 2) {
            mouse.setButtons(if (most == 2) RIGHT else LEFT)
            mouse.setButtons(0)
        }
        count = n
        lastX = x
        lastY = y
        wheelX = 0f
        wheelY = 0f
    }

    /** The same fingers moved. */
    fun move(x: Float, y: Float) {
        val dx = x - lastX
        val dy = y - lastY
        lastX = x
        lastY = y
        way += abs(dx) + abs(dy)
        if (count == 1 || mouse.buttons != 0) {
            mouse.move(dx * STEPS_PER_PAD, dy * STEPS_PER_PAD)
        } else if (count == 2) {
            // The picture goes with the fingers, as on a Mac: fingers down = the wheel up.
            wheelX += dx / WHEEL_STEP
            wheelY += dy / WHEEL_STEP
            val sx = wheelX.toInt()
            val sy = wheelY.toInt()
            wheelX -= sx
            wheelY -= sy
            mouse.wheel(-sx.toFloat(), sy.toFloat())
        }
    }

    /** The pad's own button; pressed with two fingers on the pad it is the right one until it is let go. */
    fun press(buttonState: Int) {
        if (buttonState != 0) clicked = true
        val right = buttonState == LEFT && (mouse.buttons == RIGHT || mouse.buttons == 0 && count >= 2)
        mouse.setButtons(if (right) RIGHT else buttonState)
    }

    fun cancel() {
        count = 0
        mouse.setButtons(0)
    }
}
