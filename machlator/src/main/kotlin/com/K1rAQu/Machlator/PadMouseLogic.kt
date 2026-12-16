package com.K1rAQu.Machlator

import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.pow

// A controller (a connected one or the one on the screen) as a mouse and keys, for games that cannot read controllers:
// a Mac game without a line of code for them hears nothing of a gamepad, whatever is sent to it. What the sticks and
// buttons mean is here, without an Android class; KeyboardMouse passes it on to the game and shows the arrow. The PC test
// (tests/test_controls) drives the same code with a recording sink.

/** Who takes a controller's state: the game's virtual controller, or [PadMouseLogic]. */
fun interface PadOutput {
    /** [buttons]: PadButtons' bits; the sticks -1..1 with +y up; the triggers 0..1. */
    fun state(buttons: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float)
}

/** What a controller is in the game. */
enum class PadMode {
    /** A controller where the game reads controllers, otherwise a mouse and keys. */
    AUTO, GAMEPAD, MOUSE;

    companion object {
        fun named(name: String?): PadMode = values().firstOrNull { it.name == name?.trim() } ?: AUTO
    }
}

/**
 * Sends the state of the controller (the connected one and the one on the screen, which never play at once) to the side
 * that [mode] names. When that changes, in the settings or because the game has begun to read controllers, the old side
 * gets a controller at rest first: nothing stays held there.
 */
class PadRouter(
    private val game: PadOutput,
    private val mouse: PadOutput,
    /** The other side has the controller from now on; true: the mouse and the keys. */
    private val onChange: (Boolean) -> Unit = {},
    /** The game reads controllers, as far as it has shown (MachlatorJni.nativeGameReadsControllers). */
    private val gameReads: () -> Boolean,
) : PadOutput {
    companion object {
        fun asMouse(mode: PadMode, gameReads: Boolean): Boolean = mode == PadMode.MOUSE || mode == PadMode.AUTO && !gameReads
    }

    var mode = PadMode.AUTO
        set(v) {
            field = v
            check()
        }

    /** The controller is a mouse and keys now. */
    var isMouse = false
        private set

    /** Looks again at who takes the controller. */
    fun check() {
        val now = asMouse(mode, gameReads())
        if (now == isMouse) return
        (if (isMouse) mouse else game).state(0, 0f, 0f, 0f, 0f, 0f, 0f)
        isMouse = now
        onChange(now)
    }

    override fun state(buttons: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float) {
        check()
        (if (isMouse) mouse else game).state(buttons, lx, ly, rx, ry, lt, rt)
    }
}

/** Where the mouse and the keys of a controller go. */
interface PadMouseSink {
    fun key(code: Int, down: Boolean)
    /** The mouse buttons held by the controller, Android's bits: 1 left, 2 right, 4 middle, 8 and 16 the side ones. */
    fun buttons(bits: Int)
    /** The mouse went by so many of its own steps, + = right / down. */
    fun move(dx: Float, dy: Float)
    /** The free cursor to a point of the picture (0..1 from its top left). */
    fun point(nx: Float, ny: Float)
    /** Steps of the wheel, + = up. */
    fun wheel(steps: Float)
}

/** What the left stick does, and the buttons that go with it. */
enum class PadScheme {
    /** Left stick = W A S D, right stick = the camera or the cursor, triggers = the mouse buttons. */
    WASD,
    /** Left stick = the figure walks where it points: the cursor goes to that side of it with the left button held. */
    WALK,
    /** Left stick = the arrow keys (the map scrolls), right stick = the cursor. */
    MAP;

    companion object {
        /** Games that walk after the cursor; everything else starts with W A S D. */
        fun forGame(gameId: String): PadScheme = if (gameId.startsWith("com.GGG.PathOfExile", ignoreCase = true)) WALK else WASD

        fun named(name: String?, fallback: PadScheme): PadScheme = values().firstOrNull { it.name == name?.trim() } ?: fallback
    }
}

/** What every button of the controller sends: the scheme's own choice, and what the player changed in it (each scheme's apart). */
class PadMouseMap(var scheme: PadScheme = PadScheme.WASD) {
    private val changes = PadScheme.values().associateWith { LinkedHashMap<Int, ControlAction?>() }
    private val changed get() = changes.getValue(scheme)

    /** null: the button does nothing. */
    fun action(button: Int): ControlAction? = if (button in changed) changed[button] else DEFAULTS.getValue(scheme)[button]

    fun set(button: Int, action: ControlAction?) = put(scheme, button, action)

    private fun put(scheme: PadScheme, button: Int, action: ControlAction?) {
        val mine = changes.getValue(scheme)
        if (action == DEFAULTS.getValue(scheme)[button]) mine.remove(button) else mine[button] = action?.copy()
    }

    /** The first button that sends [action], null: none does. */
    fun buttonOf(action: ControlAction): Int? = PadButtons.ALL.firstOrNull { (b, _) -> action(b) == action }?.first

    val isChanged: Boolean get() = changed.isNotEmpty()
    fun reset() = changed.clear()

    /** The changes of a scheme as one line: "0=K12 100=M1 5=-". */
    fun text(of: PadScheme = scheme): String = changes.getValue(of).entries.joinToString(" ") { (b, a) ->
        "$b=" + when (a?.type) {
            ControlAction.Type.KEY -> "K${a.code}"
            ControlAction.Type.MOUSE -> "M${a.code}"
            ControlAction.Type.WHEEL_UP -> "U"
            ControlAction.Type.WHEEL_DOWN -> "D"
            else -> "-"
        }
    }

    fun read(text: String?, of: PadScheme = scheme) {
        changes.getValue(of).clear()
        for (part in (text ?: "").split(' ')) {
            val button = part.substringBefore('=').toIntOrNull() ?: continue
            if (PadButtons.ALL.none { it.first == button }) continue
            val what = part.substringAfter('=', "")
            val code = what.drop(1).toIntOrNull()
            when {
                what == "-" -> put(of, button, null)
                what == "U" -> put(of, button, ControlAction(ControlAction.Type.WHEEL_UP))
                what == "D" -> put(of, button, ControlAction(ControlAction.Type.WHEEL_DOWN))
                what.startsWith("K") && code != null && code in 0..127 -> put(of, button, ControlAction.key(code))
                what.startsWith("M") && code != null && code in 0..4 -> put(of, button, ControlAction.mouse(code))
            }
        }
    }

    companion object {
        private fun key(code: Int) = ControlAction.key(code)
        private fun mouse(button: Int) = ControlAction.mouse(button)
        private const val LEFT = 0
        private const val RIGHT = 1
        private const val MIDDLE = 2

        private val CROSS = mapOf(PadButtons.UP to key(MacKeys.K1), PadButtons.RIGHT to key(MacKeys.K2),
            PadButtons.DOWN to key(MacKeys.K3), PadButtons.LEFT to key(MacKeys.K4), PadButtons.MENU to key(MacKeys.ESCAPE))

        private val DEFAULTS: Map<PadScheme, Map<Int, ControlAction>> = mapOf(
            PadScheme.WASD to CROSS + mapOf(
                PadButtons.A to key(MacKeys.SPACE), PadButtons.B to key(MacKeys.CONTROL), PadButtons.X to key(MacKeys.R),
                PadButtons.Y to key(MacKeys.E), PadButtons.LB to key(MacKeys.Q), PadButtons.RB to key(MacKeys.F),
                PadButtons.LT to mouse(RIGHT), PadButtons.RT to mouse(LEFT), PadButtons.L3 to key(MacKeys.SHIFT),
                PadButtons.R3 to mouse(MIDDLE), PadButtons.OPTIONS to key(MacKeys.TAB)),
            PadScheme.WALK to CROSS + mapOf(
                PadButtons.A to mouse(LEFT), PadButtons.B to mouse(RIGHT), PadButtons.X to key(MacKeys.Q),
                PadButtons.Y to key(MacKeys.W), PadButtons.LB to key(MacKeys.E), PadButtons.RB to key(MacKeys.R),
                PadButtons.LT to mouse(MIDDLE), PadButtons.RT to key(MacKeys.T), PadButtons.L3 to key(MacKeys.TAB),
                PadButtons.R3 to key(MacKeys.K5), PadButtons.OPTIONS to key(MacKeys.I)),
            PadScheme.MAP to CROSS + mapOf(
                PadButtons.A to mouse(LEFT), PadButtons.B to mouse(RIGHT), PadButtons.X to key(MacKeys.SPACE),
                PadButtons.Y to key(MacKeys.TAB), PadButtons.LB to ControlAction(ControlAction.Type.WHEEL_DOWN),
                PadButtons.RB to ControlAction(ControlAction.Type.WHEEL_UP), PadButtons.LT to key(MacKeys.CONTROL),
                PadButtons.RT to key(MacKeys.SHIFT), PadButtons.L3 to key(MacKeys.Q), PadButtons.R3 to mouse(MIDDLE),
                PadButtons.OPTIONS to key(MacKeys.ENTER)),
        )
    }
}

/**
 * The controller's state in, the mouse and the keys out. Everything that is held is worked out anew from the state and
 * only the differences are sent, so two controls with the same key do not let go of it for each other.
 */
class PadMouseLogic(private val out: PadMouseSink) {
    companion object {
        /** The right stick at its edge moves the mouse by so many of its steps a second (1080 = the picture's height). */
        private const val STEPS_PER_SECOND = 1500f
        /** A small tilt is for aiming: the speed grows faster than the tilt. */
        private const val CURVE = 1.8f
        private const val REST = 0.08f
        // A stick that holds keys or a button: taken at the first, let go at the second, so that it does not flutter.
        private const val TILT_ON = 0.35f
        private const val TILT_OFF = 0.25f
        private const val TRIGGER_ON = 0.4f
        private const val TRIGGER_OFF = 0.25f
        /** Half the angle between two of the eight directions: sin 22.5 degrees. */
        private const val SIDE = 0.383f
        /** The cursor of the walk: this far from the middle of the picture, parts of its height, at a small and a full tilt. */
        private const val WALK_NEAR = 0.12f
        private const val WALK_FAR = 0.32f
        private const val WHEEL_EVERY = 0.11f
        private const val LEFT_BIT = 1
    }

    /** Set again after a change in it: what is held then is let go and taken anew. */
    var map = PadMouseMap()
        set(v) {
            field = v
            update()
        }
    /** Percent, of the right stick. */
    var speed = 100
    /** The game has locked its cursor: the mouse turns the camera and there is nothing to point with. */
    var locked = false
        set(v) {
            if (field == v) return
            field = v
            update()  // a menu opened or closed: the left stick walks differently then
        }
    /** Width of the picture over its height. */
    var aspect = 16f / 9f

    private var mask = 0
    private var lx = 0f
    private var ly = 0f
    private var rx = 0f
    private var ry = 0f
    private var lt = false
    private var rt = false
    private var tilted = false

    private val keys = LinkedHashSet<Int>()
    private var bits = 0
    private var wheel = 0       // the wheel's direction while a button holds it
    private var wheelIn = 0f    // seconds to its next step
    private var atX = -1f
    private var atY = -1f

    /** The sticks are +y up, as the game's virtual controller has them. */
    fun state(mask: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float) {
        this.mask = mask
        this.lx = lx
        this.ly = ly
        this.rx = rx
        this.ry = ry
        this.lt = lt >= if (this.lt) TRIGGER_OFF else TRIGGER_ON
        this.rt = rt >= if (this.rt) TRIGGER_OFF else TRIGGER_ON
        update()
    }

    private fun held(button: Int): Boolean = when (button) {
        PadButtons.LT -> lt
        PadButtons.RT -> rt
        else -> mask and (1 shl button) != 0
    }

    private val walks: Boolean get() = tilted && map.scheme == PadScheme.WALK && !locked

    private fun update() {
        val tilt = hypot(lx, ly)
        tilted = tilt >= if (tilted) TILT_OFF else TILT_ON
        val wanted = LinkedHashSet<Int>()
        var buttons = 0
        var turn = 0
        for ((button, _) in PadButtons.ALL) {
            if (!held(button)) continue
            val a = map.action(button) ?: continue
            when (a.type) {
                ControlAction.Type.KEY -> wanted += a.code
                ControlAction.Type.MOUSE -> buttons = buttons or (1 shl a.code)
                ControlAction.Type.WHEEL_UP -> turn = 1
                ControlAction.Type.WHEEL_DOWN -> turn = -1
                ControlAction.Type.PAD -> {}
            }
        }
        if (walks) {
            walkTo(tilt)
            buttons = buttons or LEFT_BIT
        } else {
            atX = -1f
            if (tilted) {
                val arrows = map.scheme == PadScheme.MAP
                if (ly / tilt > SIDE) wanted += if (arrows) MacKeys.UP else MacKeys.W
                if (ly / tilt < -SIDE) wanted += if (arrows) MacKeys.DOWN else MacKeys.S
                if (lx / tilt < -SIDE) wanted += if (arrows) MacKeys.LEFT else MacKeys.A
                if (lx / tilt > SIDE) wanted += if (arrows) MacKeys.RIGHT else MacKeys.D
            }
        }
        for (k in keys.toList()) if (k !in wanted) {
            keys -= k
            out.key(k, false)
        }
        for (k in wanted) if (keys.add(k)) out.key(k, true)
        if (buttons != bits) {
            bits = buttons
            out.buttons(bits)
        }
        if (turn != wheel) {
            wheel = turn
            if (turn != 0) {
                out.wheel(turn.toFloat())
                wheelIn = WHEEL_EVERY
            }
        }
    }

    /** The cursor beside the figure, which stands in the middle of the picture; before the button goes down. */
    private fun walkTo(tilt: Float) {
        val far = WALK_NEAR + (WALK_FAR - WALK_NEAR) * ((tilt - TILT_OFF) / (1f - TILT_OFF)).coerceIn(0f, 1f)
        val x = 0.5f + lx / tilt * far / aspect.coerceAtLeast(0.1f)
        val y = 0.5f - ly / tilt * far
        if (abs(x - atX) < 0.001f && abs(y - atY) < 0.001f) return
        atX = x
        atY = y
        out.point(x, y)
    }

    /** Something goes on by itself while the controller is held as it is: [tick] is wanted at every picture. */
    val moves: Boolean get() = hypot(rx, ry) > REST || wheel != 0

    /** [dt] seconds went by. */
    fun tick(dt: Float) {
        val tilt = hypot(rx, ry)
        // While the figure walks the cursor is the left stick's.
        if (tilt > REST && !walks) {
            val way = tilt.coerceAtMost(1f).pow(CURVE) * STEPS_PER_SECOND * speed / 100f * dt
            out.move(rx / tilt * way, -ry / tilt * way)
        }
        if (wheel != 0) {
            wheelIn -= dt
            if (wheelIn <= 0f) {
                wheelIn += WHEEL_EVERY
                out.wheel(wheel.toFloat())
            }
        }
    }

    /** Nothing stays held: the settings open, the game goes to the background, the controller is gone. */
    fun releaseAll() = state(0, 0f, 0f, 0f, 0f, 0f, 0f)
}
