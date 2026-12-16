package com.K1rAQu.Machlator

import android.content.Context
import java.io.File
import java.util.Properties

/**
 * Settings that the in-game panel (GameSettingsPanel) changes while the game runs and the launcher shows as well.
 *
 * The launcher and the game live in two processes (":game"), and SharedPreferences keeps one in-memory copy per
 * process: a value written by the game would be overwritten by the launcher's stale copy on its next save. These
 * values therefore live in a small file of their own that both sides read from disk every time they need it and
 * replace atomically (write + rename) when they change it.
 */
class LiveSettings {
    /** What runs the game's own MetalFX upscaler (its "MetalFX" resolution scaling): an id of [MtlfxUpscaler]. */
    var mtlfxUpscaler = MtlfxUpscaler.FSR3
    /**
     * FSR 4 (MtlfxUpscaler.FSR4) speed test: the network runs with random weights at strength 0 (the picture stays FSR 3.1's),
     * so its cost can be seen without an installed package.
     */
    var fsr4Benchmark = false
    /**
     * Not saved: whether this screen / run is in debug mode (the game's Debug tab switch). FSR 4 and its speed test are
     * Debug-only (0.2.26): with debug mode off a saved FSR 4 runs as FSR 3.1 and the speed test stays off, while the
     * saved values are kept for when debug mode is on again.
     */
    @Volatile
    var debugMode = false

    /** The upscaler that actually runs: [mtlfxUpscaler], with FSR 4 as FSR 3.1 outside debug mode. */
    fun upscalerInUse(): Int = MtlfxUpscaler.inUse(mtlfxUpscaler, debugMode)

    /** The FSR 4 speed test as it applies: only in debug mode. */
    fun fsr4BenchmarkInUse(): Boolean = debugMode && fsr4Benchmark
    /**
     * Adreno GPU Turbo: TURBO_OFF, TURBO_MAX_CLOCK (KGSL power constraint, 0.1.236), TURBO_KEEP_AWAKE (KGSL PWRCTRL, the
     * on / off switch of 0.1.98-0.1.235). Values = gfx::vk::kGpuTurbo* of runtime/graphics/vulkan/gpu_turbo.hpp.
     */
    var gpuTurbo = TURBO_OFF
    /**
     * ADPF performance hint session: ADPF_OFF, ADPF_ON, ADPF_EFFICIENT (on + prefer power efficiency). On by default
     * since 0.1.246 (the player's wish); a saved value is kept.
     */
    var adpf = ADPF_ON
    /**
     * Low latency without frame generation. Off by default: when the GPU is the limit it costs fps (logs 204159 /
     * 204758: about 6 fps); up to 0.1.197 the runtime had it on unless the marker machlator_no_low_latency existed.
     */
    var lowLatency = false
    /**
     * Debug: the frame stands still until what it draws is compiled, as before 0.3.81, when render pipelines were not yet
     * built in the background (gfx::metal::set_render_pipelines_no_wait). To compare, or to see whether something that
     * stays missing comes from there. For the player it is never on (user, 2026-12-14).
     */
    var waitForShaders = false
    fun waitsForShaders(): Boolean = debugMode && waitForShaders
    /** Presents do not wait for the display's refresh (swapchain MAILBOX): lifts the FSR 3 frame generation cap (0.1.271). */
    var unlockRefresh = false
    /** On-screen controller: shown at all, seconds without a touch before it fades out (0 = never), opacity %. */
    var padEnabled = true
    var padAutoHideSec = 5
    var padOpacity = 80
    /**
     * No longer chosen here: the layout on screen is ControlProfiles.selected. Read once, to carry the old choice over:
     * SCHEME_PAD (the virtual gamepad) or SCHEME_TOUCH (touches as the game's mouse
     * and keyboard). The settings above apply to every layout.
     */
    var controlScheme = SCHEME_PAD
    /** Look sensitivity of the touch scheme's swipe, percent. */
    var lookSens = 100
    /**
     * Keyboard-and-mouse layouts while the game's cursor is free: false = the cursor is under the finger (touch), true =
     * a pointer on screen that the finger steers (mouse; ControlsEngine.pointerMouse), at [pointerSpeed] percent.
     */
    var pointerMouse = false
    var pointerSpeed = 100
    /** Speed of a connected (USB / Bluetooth) mouse, percent: the camera and the free cursor (KeyboardMouse). */
    var mouseSpeed = 100
    /**
     * What a controller is in the game, the connected one and the one on the screen (PadMode). As a mouse and keys: what
     * its left stick and its buttons send ([padMap]) and the speed of its right stick, percent.
     */
    var padMode = PadMode.AUTO
    val padMap = PadMouseMap()
    var padMouseSpeed = 100
    /**
     * Path of Exile's profile: the game's own controller support, which its Mac program contains and does not offer
     * (runtime/profiles/pathofexile). Off by default, switched while the game runs (user, 2026-12-14).
     */
    var ownGamepad = false
    /**
     * Unreal Engine 5 games: draw without Nanite (r.Nanite=0, the meshes' fallback versions through the usual path). Taken
     * at the game's start (its saved Engine.ini, runtime/engines/ue4); off by default.
     */
    var naniteOff = false
    /** Size of every on-screen control, percent of what the layout says. */
    var padScale = 100
    /** Vibration when a control takes a press: 0 off, 1 light, 2 strong. */
    var padHaptics = 1
    /**
     * Aiming with the phone's gyroscope (ControlsEngine.GYRO_*): off, while a button marked for it is held or latched,
     * or always; its speed in percent and the two directions turned round.
     */
    var gyroMode = 0
    var gyroSens = 100
    var gyroInvertX = false
    var gyroInvertY = false
    /** HUD rows over the game: HUD_OFF .. HUD_FULL_LOG. The FPS line by default since 0.1.246 (was FULL + LOG). */
    var hudMode = HUD_FPS
    /** Where the HUD card stands (GameHud.POS_*), its opacity and its text size, percent. */
    var hudPos = 0
    var hudOpacity = 90
    var hudScale = 100
    /** The pipeline rows in the detailed HUD (the overlay's Debug page; off: the detailed HUD has none). */
    var hudPipelines = false
    /**
     * Frame generation (LSFG, needs the player's Lossless.dll): 0 = off, 2 = x2, 3 = x3; LSFG's flow scale in percent;
     * the mode (true = LSFG's performance chain, false = its quality chain).
     */
    var frameGen = 0
    var fgFlow = 50
    var fgPerformance = true
    /**
     * Which engine makes those frames: FG_ENGINE_LSFG, or FG_ENGINE_FSR = AMD FSR 3.1 frame generation built into the
     * runtime (no Lossless.dll). FSR needs the game's motion vectors, which the runtime sees while the game runs its
     * MetalFX upscaler; it makes one frame per game frame (x3 counts as x2).
     */
    var fgEngine = FG_ENGINE_LSFG
    /** LSFG's multiplier, kept while FSR 3.1 (which makes one frame, no multiplier) or "off" is chosen. */
    var lsfgMultiplier = 2
    /**
     * The present-time spatial upscaler for a game without a MetalFX upscaler (user, 2026-12-10): SPATIAL_OFF,
     * SPATIAL_FSR1 (AMD FSR 1: EASU + RCAS) or SPATIAL_SGSR1 (Qualcomm SGSR 1). It enlarges the game's frame (the chosen
     * render size) to the screen's own pixels instead of letting the phone stretch it; [spatialSharpness] in percent.
     */
    var spatialUpscaler = SPATIAL_OFF
    var spatialSharpness = 80
    /** FSR 3.1 present FG UI stabilization switches (off by default, toggled in the in-game overlay for A/B testing). */
    var fsrUiHudless = false
    var fsrUiShader = false
    /**
     * The game's own frame generation (its Frame Generation setting, "MetalFX"; 0.1.201): what makes the generated
     * frame (GAME_FG_CHOICES). Every generator interpolates: the frame lies between the previous and the real frame
     * and is shown before it, as MetalFX does (the extrapolation switch, 0.1.201-0.1.234, was removed in 0.1.235).
     */
    var gameFgEngine = GAME_FG_AUTO
    /** CPU cores the game may run on: bit i = core i; 0 = all cores (no restriction). */
    var cpuMask = 0L
    /** Frame rate limit of the game in fps, 0 = off. */
    var fpsLimit = 0
    /**
     * The refresh rate the game is told its screen has: SCREEN_RATE_PANEL (the phone's own, 90 / 120 / 144 Hz; the
     * default) or SCREEN_RATE_60. Up to 0.3.72 every game was told 60 Hz: one with vertical sync on (most Unity games)
     * never went past 60 fps, and a frame that missed its moment waited 16.7 ms for the next one instead of 8.3.
     */
    var screenRate = SCREEN_RATE_PANEL
    /** Thermal guard: 30 fps while the phone is about to overheat (gfx::metal::set_thermal_guard); on by default. */
    var thermalGuard = true
    /**
     * HDR output (game::set_hdr_output_setting): an HDR10 window when the game asks for HDR and the phone can show it.
     * Off by default (user, 2026-12-12): on a Motorola edge 70 max the HDR10 window showed Cyberpunk 2077 dark grey.
     */
    var hdrOutput = false
    /**
     * Shader compiling (gfx::metal::compile_gov): how hard the background shader / pipeline compiles (the PSO warm-up
     * at start) may heat the phone. COMPILE_FAST / COMPILE_BALANCED (default) / COMPILE_QUIET.
     */
    var compileMode = COMPILE_BALANCED
    /**
     * How much of what the game is known to need is compiled before it starts (gfx::metal::StartupBuild): START_LEAST,
     * START_EFFECTS, START_REST_IN_GAME (default) or START_ALL.
     */
    var startupBuild = START_REST_IN_GAME
    /**
     * The shape of the screen the game gets (user, 2026-12-09): ASPECT_16_9 (the launcher's sizes), ASPECT_SCREEN (the
     * device's own, wider or narrower than 16:9: no bars), ASPECT_21_9, ASPECT_16_10, ASPECT_4_3. The height is the chosen render height; the
     * width follows the ratio. Up to 0.2.44 only 16:9 or the screen's ([widescreen]).
     */
    var aspectMode = ASPECT_16_9
    /** The game renders at the screen's own aspect ratio instead of 16:9 (= aspectMode ASPECT_SCREEN). */
    var widescreen: Boolean
        get() = aspectMode == ASPECT_SCREEN
        set(v) { aspectMode = if (v) ASPECT_SCREEN else ASPECT_16_9 }
    /** The in-game panel's own settings: pause while it is open, the side it stands at (keys: OverlayPrefs). */
    val overlay = OverlayPrefs()
    /**
     * Presets of the game's own graphics groups (GameGraphics): group id -> label of the chosen level. A group that
     * is not here runs at its last level ("ultra": the game decides).
     */
    val gfxLevels = HashMap<String, String>()
    /** Crowd and traffic, percent of what the game spawns (GameGraphics.applyPopulation); 100 = the game decides. */
    var population = 100

    fun gfxLevel(g: GameGraphics.Group): Int {
        val saved = gfxLevels[g.id] ?: return g.ultra
        return g.levels.indexOfFirst { it.matches(saved) }.let { if (it < 0) g.ultra else it }
    }

    fun setGfxLevel(g: GameGraphics.Group, level: Int) {
        if (level >= g.ultra) gfxLevels.remove(g.id) else gfxLevels[g.id] = g.levels[level.coerceAtLeast(0)].key
    }

    /**
     * What the game is told, for a panel of [panelHz]. With frame generation on it stays 60: the game would otherwise
     * take the refreshes the generated frames are for.
     */
    fun toldScreenHz(panelHz: Float): Float =
        if (screenRate == SCREEN_RATE_60 || frameGen != 0 || panelHz < 60f) 60f else Math.round(panelHz).toFloat()

    /** "off" or "30 fps". */
    fun fpsLimitLabel(): String = if (fpsLimit == 0) tr("off", "выкл", "вимк") else "$fpsLimit fps"

    /** The mask to hand to the kernel: the chosen cores, or all of them when nothing is restricted. */
    fun effectiveCpuMask(): Long = if (cpuMask == 0L) allCoresMask() else cpuMask

    fun coreEnabled(i: Int): Boolean = (effectiveCpuMask() shr i) and 1L == 1L

    /** Flips core i; false (nothing changed) when it is the last enabled one. */
    fun toggleCore(i: Int): Boolean {
        val mask = effectiveCpuMask() xor (1L shl i)
        if (mask == 0L) return false
        cpuMask = if (mask == allCoresMask()) 0L else mask
        return true
    }

    fun cpuSummary(): String =
        if (cpuMask == 0L) tr("all $CPU_COUNT", "все $CPU_COUNT", "усі $CPU_COUNT")
        else tr("${java.lang.Long.bitCount(cpuMask)} of $CPU_COUNT", "${java.lang.Long.bitCount(cpuMask)} из $CPU_COUNT",
            "${java.lang.Long.bitCount(cpuMask)} із $CPU_COUNT")

    /** The values as this object last read or wrote them: what differs from them now was changed here ([save]). */
    private var known = Properties()

    /**
     * Writes what was changed through this object. The launcher and the game each hold the settings for as long as
     * their screen lives: a value the other one changed meanwhile is in the file only, and it stays (until 0.3.8 a save
     * wrote everything, and the older of the two put its stale values back).
     */
    fun save(ctx: Context) {
        val mine = toProperties()
        val p = Properties()
        val target = file(ctx)
        if (target.exists()) runCatching { target.inputStream().use { p.load(it) } }
        for (key in mine.stringPropertyNames() + known.stringPropertyNames()) {
            val now = mine.getProperty(key)
            if (now == known.getProperty(key) && p.getProperty(key) != null) continue
            if (now == null) p.remove(key) else if (now != known.getProperty(key) || p.getProperty(key) == null) p.setProperty(key, now)
        }
        val tmp = File(target.parentFile, target.name + ".tmp")
        try {
            java.io.FileOutputStream(tmp).use { p.store(it, "Machlator live settings"); it.fd.sync() }
            if (!tmp.renameTo(target)) {
                target.delete()
                tmp.renameTo(target)
            }
            known = mine
        } catch (_: Exception) {
            tmp.delete()
        }
    }

    private fun toProperties(): Properties {
        val p = Properties()
        p.setProperty(K_MTLFX_UPSCALER, mtlfxUpscaler.toString())
        p.setProperty(K_FSR4_BENCHMARK, fsr4Benchmark.toString())
        p.setProperty(K_GPU_TURBO, gpuTurbo.toString())
        p.setProperty(K_ADPF, adpf.toString())
        p.setProperty(K_LOW_LATENCY, lowLatency.toString())
        p.setProperty(K_UNLOCK_REFRESH, unlockRefresh.toString())
        p.setProperty(K_WAIT_FOR_SHADERS, waitForShaders.toString())
        p.setProperty(K_PAD_ENABLED, padEnabled.toString())
        p.setProperty(K_PAD_AUTOHIDE, padAutoHideSec.toString())
        p.setProperty(K_PAD_OPACITY, padOpacity.toString())
        p.setProperty(K_CONTROL_SCHEME, controlScheme.toString())
        p.setProperty(K_LOOK_SENS, lookSens.toString())
        p.setProperty(K_POINTER_MOUSE, pointerMouse.toString())
        p.setProperty(K_POINTER_SPEED, pointerSpeed.toString())
        p.setProperty(K_MOUSE_SPEED, mouseSpeed.toString())
        p.setProperty(K_PAD_MODE, padMode.name)
        p.setProperty(K_PAD_SCHEME, padMap.scheme.name)
        for (scheme in PadScheme.values()) {
            padMap.text(scheme).let { if (it.isNotEmpty()) p.setProperty(K_PAD_KEYS_PREFIX + scheme.name, it) }
        }
        p.setProperty(K_PAD_MOUSE_SPEED, padMouseSpeed.toString())
        p.setProperty(K_OWN_GAMEPAD, ownGamepad.toString())
        p.setProperty(K_NANITE_OFF, naniteOff.toString())
        p.setProperty(K_PAD_SCALE, padScale.toString())
        p.setProperty(K_PAD_HAPTICS, padHaptics.toString())
        p.setProperty(K_GYRO_MODE, gyroMode.toString())
        p.setProperty(K_GYRO_SENS, gyroSens.toString())
        p.setProperty(K_GYRO_INVERT_X, gyroInvertX.toString())
        p.setProperty(K_GYRO_INVERT_Y, gyroInvertY.toString())
        p.setProperty(K_HUD_MODE, hudMode.toString())
        p.setProperty(K_HUD_POS, hudPos.toString())
        p.setProperty(K_HUD_OPACITY, hudOpacity.toString())
        p.setProperty(K_HUD_SCALE, hudScale.toString())
        p.setProperty(K_HUD_PIPELINES, hudPipelines.toString())
        p.setProperty(K_LSFG_MULT, lsfgMultiplier.toString())
        p.setProperty(K_SPATIAL, spatialUpscaler.toString())
        p.setProperty(K_SPATIAL_SHARP, spatialSharpness.toString())
        p.setProperty(K_FRAME_GEN, frameGen.toString())
        p.setProperty(K_FG_FLOW, fgFlow.toString())
        p.setProperty(K_FG_PERF, fgPerformance.toString())
        p.setProperty(K_FG_ENGINE, fgEngine.toString())
        p.setProperty(K_FSR_UI_HUDLESS, fsrUiHudless.toString())
        p.setProperty(K_FSR_UI_SHADER, fsrUiShader.toString())
        p.setProperty(K_GAME_FG_ENGINE, gameFgEngine.toString())
        p.setProperty(K_CPU_MASK, cpuMask.toString())
        p.setProperty(K_FPS_LIMIT, fpsLimit.toString())
        p.setProperty(K_SCREEN_RATE, screenRate.toString())
        p.setProperty(K_THERMAL_GUARD, thermalGuard.toString())
        p.setProperty(K_HDR_OUTPUT, hdrOutput.toString())
        p.setProperty(K_COMPILE_MODE, compileMode.toString())
        p.setProperty(K_STARTUP_BUILD, startupBuild.toString())
        p.setProperty(K_WIDESCREEN, widescreen.toString())
        p.setProperty(K_ASPECT, aspectMode.toString())
        for ((id, label) in gfxLevels) p.setProperty(K_GFX_PREFIX + id, label)
        p.setProperty(K_POPULATION, population.toString())
        overlay.write { key, value -> p.setProperty(key, value) }
        return p
    }

    companion object {
        const val HUD_OFF = 0
        const val HUD_FPS = 1
        const val HUD_FULL = 2
        const val HUD_FULL_LOG = 3
        // Label lists are getters: they follow the interface language (L10n).
        // HUD_FULL_LOG (the last log lines over the game) is no longer offered to the player (removed at the player's wish);
        // the shader warm-up run still shows them (GameActivity.hudMode).
        val HUD_LABELS get() = listOf(tr("Off", "Выкл", "Вимк"), tr("Compact", "Компактный", "Компактний"), tr("Detailed", "Подробный", "Докладний"))
        val HUD_SCALES = listOf(85, 100, 120, 140)
        val HUD_SCALE_LABELS get() = listOf(tr("Small", "Мелкий", "Дрібний"), tr("Normal", "Обычный", "Звичайний"), tr("Large", "Крупный", "Великий"), tr("Huge", "Огромный",
            "Величезний"))
        const val PAD_SCALE_MIN = 60
        const val PAD_SCALE_MAX = 140
        val HAPTIC_LABELS get() = listOf(tr("Off", "Выкл", "Вимк"), tr("Light", "Лёгкая", "Легка"), tr("Strong", "Сильная", "Сильна"))
        val GYRO_LABELS get() = listOf(tr("Off", "Выкл", "Вимк"), tr("Marked buttons", "С кнопками", "З кнопками"), tr("Always", "Всегда", "Завжди"))
        const val SCHEME_PAD = 0
        const val SCHEME_TOUCH = 1
        val SCHEME_LABELS get() = listOf(tr("Gamepad", "Геймпад", "Геймпад"), tr("Touch", "Касания", "Дотики"))
        /** [pointerMouse] as the choice the settings show: 0 = touch, 1 = mouse. */
        val POINTER_LABELS get() = listOf(tr("Touch", "Тач", "Тач"), tr("Mouse", "Мышь", "Миша"))
        // The switch of Path of Exile's profile, in the panel and in the launcher.
        val OWN_GAMEPAD_TITLE get() = tr("The game's own gamepad controls", "Управление с геймпада от самой игры",
            "Керування з геймпада від самої гри")
        val OWN_GAMEPAD_TEXT get() = tr("Path of Exile has controls for a gamepad, but its Mac version does not offer them. On: the game " +
            "goes over to them at the first press, a mouse or a touch brings the usual ones back. The game's files are not " +
            "changed, only its program in memory. The game is online: you turn this on at your own risk.",
            "В Path of Exile есть своё управление с геймпада, но версия для Mac его не предлагает. Включено: игра переходит на " +
                "него с первого нажатия, мышь или касание возвращает обычное. Файлы игры не меняются, только её программа " +
                "в памяти. Игра сетевая: включаете на свой риск.",
            "У Path of Exile є своє керування з геймпада, але версія для Mac його не пропонує. Увімкнено: гра переходить на " +
                "нього з першого натискання, миша або дотик повертає звичайне. Файли гри не змінюються, лише її програма " +
                "в пам'яті. Гра мережева: вмикаєте на свій ризик.")
        val OWN_GAMEPAD_REFUSED get() = tr("This version of the game is different inside: its own gamepad controls cannot be turned on. The " +
            "gamepad works as a mouse and keys.",
            "Эта версия игры устроена иначе: её управление с геймпада включить нельзя. Геймпад работает как мышь и клавиши.",
            "Ця версія гри влаштована інакше: її керування з геймпада ввімкнути не можна. Геймпад працює як миша й клавіші.")
        // Unreal Engine 5 games, in the launcher (Game graphics): taken at the next start.
        val NANITE_OFF_TITLE get() = tr("Without Nanite", "Без Nanite", "Без Nanite")
        val NANITE_OFF_TEXT get() = tr("Unreal Engine 5 draws most of the scene with Nanite: very detailed models drawn by compute " +
            "shaders, heavy for a phone. On: the game draws the simpler versions of the same models that its files keep " +
            "for computers without Nanite, through the usual path. Faster, but edges and far objects look coarser. Also " +
            "a way out when the picture stays black. Takes effect at the next start of the game.",
            "Unreal Engine 5 рисует большую часть сцены через Nanite: очень детальные модели, которые строят " +
                "вычислительные шейдеры, — тяжело для телефона. Включено: игра рисует обычным путём упрощённые версии тех " +
                "же моделей, которые её файлы хранят для компьютеров без Nanite. Быстрее, но края и дальние объекты " +
                "грубее. Помогает и тогда, когда картинка остаётся чёрной. Действует со следующего запуска игры.",
            "Unreal Engine 5 малює більшу частину сцени через Nanite: дуже детальні моделі, які будують обчислювальні " +
                "шейдери, — важко для телефона. Увімкнено: гра малює звичайним шляхом спрощені версії тих самих моделей, " +
                "які її файли зберігають для комп'ютерів без Nanite. Швидше, але краї й далекі об'єкти грубіші. Допомагає " +
                "і тоді, коли картинка лишається чорною. Діє з наступного запуску гри.")
        /** The console variables the game's settings here ask of an Unreal game ("name=value" lines; "" = none). */
        fun ueCvars(s: LiveSettings): String = if (s.naniteOff) "r.Nanite=0" else ""
        const val LOOK_SENS_MIN = 20
        const val LOOK_SENS_MAX = 300
        val AUTO_HIDE_SECONDS = listOf(0, 3, 5, 10)
        val AUTO_HIDE_LABELS get() = listOf(tr("Never", "Нет", "Ні"), tr("3 s", "3 с", "3 с"), tr("5 s", "5 с", "5 с"), tr("10 s", "10 с", "10 с"))
        val FRAME_GEN_VALUES = listOf(0, 2, 3)
        val FRAME_GEN_LABELS get() = listOf(tr("Off", "Выкл", "Вимк"), "×2", "×3")
        val FG_FLOW_VALUES = listOf(25, 50, 75, 100)
        const val ASPECT_16_9 = 0
        const val ASPECT_SCREEN = 1
        const val ASPECT_21_9 = 2
        const val ASPECT_16_10 = 3
        const val ASPECT_4_3 = 4
        /** The choices in the order shown (index = aspectMode). */
        val ASPECT_LABELS get() = listOf("16:9", tr("Screen", "Экран", "Екран"), "21:9", "16:10", "4:3")

        /** Width / height of [mode]; [screen] is the device's own (long side / short side). */
        fun aspectRatio(mode: Int, screen: Double): Double = when (mode) {
            ASPECT_SCREEN -> screen
            ASPECT_21_9 -> 21.0 / 9.0
            ASPECT_16_10 -> 16.0 / 10.0
            ASPECT_4_3 -> 4.0 / 3.0
            else -> 16.0 / 9.0
        }
        const val FG_ENGINE_LSFG = 0
        const val FG_ENGINE_FSR = 1
        val FG_ENGINE_LABELS get() = listOf("LSFG", "FSR 3.1")

        /**
         * The engine that really runs: FSR 3.1 needs the motion vectors of the game's MetalFX upscaler, so a game that has
         * never run it ([mfxRan] = MetalFxProbe.hasRun) gets LSFG; the choice stands and counts from its first pass.
         */
        fun effectiveFgEngine(chosen: Int, mfxRan: Boolean): Int = if (mfxRan) chosen else FG_ENGINE_LSFG
        const val ADPF_OFF = 0
        const val ADPF_ON = 1
        const val ADPF_EFFICIENT = 2
        val ADPF_LABELS get() = listOf(tr("Off", "Выкл", "Вимк"), tr("On", "Вкл", "Увімк"), tr("Eco", "Эконом", "Економ"))
        /** The hint of an FSR 4 that cannot be chosen (no package, speed test off). */
        val FSR4_NEEDS_PACKAGE get() = tr("Install the FSR 4 package (Debug tab, FSR 4) or turn on its speed test",
            "Установите пакет FSR 4 (вкладка «Отладка», FSR 4) или включите его тест скорости",
            "Встановіть пакет FSR 4 (вкладка «Налагодження», FSR 4) або увімкніть його тест швидкості")
        const val TURBO_OFF = 0
        const val TURBO_MAX_CLOCK = 1
        const val TURBO_KEEP_AWAKE = 2
        val TURBO_LABELS get() = listOf(tr("Off", "Выкл", "Вимк"), tr("Max clock", "Макс. частота", "Макс. частота"), tr("Awake", "Не спать", "Не спати"))
        /** What the launcher's status box and the HUD say for a GPU Turbo mode ("" = off). */
        fun turboLabel(mode: Int): String = when (mode) {
            TURBO_MAX_CLOCK -> tr("Max clock", "Макс. частота", "Макс. частота")
            TURBO_KEEP_AWAKE -> tr("Awake", "Не спать", "Не спати")
            else -> ""
        }
        const val GAME_FG_AUTO = 0
        const val GAME_FG_CAMERA = 1
        const val GAME_FG_VECTORS = 2
        const val GAME_FG_LSFG = 3
        /** AMD FSR 3.1 frame generation, built into the runtime: the game's vectors and depth plus optical flow. */
        const val GAME_FG_FSR = 4
        /**
         * What the generator segment offers, in order (0.1.202). METALFX = the game's motion vectors when it gives
         * them (MetalFX upscaler on), the camera otherwise - what MetalFX itself does with those inputs. "Vectors
         * only" (GAME_FG_VECTORS) behaved the same and is gone from the choice; a saved one loads as METALFX.
         */
        val GAME_FG_CHOICES = listOf(GAME_FG_AUTO, GAME_FG_CAMERA, GAME_FG_LSFG, GAME_FG_FSR)
        val GAME_FG_LABELS get() = listOf("MetalFX", tr("Camera", "Камера", "Камера"), "LSFG", "FSR 3.1")
        fun gameFgIndex(engine: Int): Int = GAME_FG_CHOICES.indexOf(engine).coerceAtLeast(0)

        private const val K_MTLFX_UPSCALER = "mtlfx_upscaler"
        private const val K_FSR4_BENCHMARK = "fsr4_benchmark"
        private const val K_GPU_TURBO = "gpu_turbo"
        private const val K_ADPF = "adpf"
        private const val K_LOW_LATENCY = "low_latency"
        private const val K_UNLOCK_REFRESH = "unlock_refresh"
        private const val K_WAIT_FOR_SHADERS = "wait_for_shaders"
        private const val K_PAD_ENABLED = "pad_enabled"
        private const val K_PAD_AUTOHIDE = "pad_autohide_sec"
        private const val K_PAD_OPACITY = "pad_opacity"
        private const val K_CONTROL_SCHEME = "control_scheme"
        private const val K_LOOK_SENS = "look_sens"
        private const val K_POINTER_MOUSE = "pointer_mouse"
        private const val K_POINTER_SPEED = "pointer_speed"
        private const val K_MOUSE_SPEED = "mouse_speed"
        private const val K_PAD_MODE = "pad_mode"
        private const val K_PAD_SCHEME = "pad_scheme"
        private const val K_PAD_KEYS_PREFIX = "pad_keys."
        private const val K_PAD_MOUSE_SPEED = "pad_mouse_speed"
        private const val K_OWN_GAMEPAD = "own_gamepad"
        private const val K_NANITE_OFF = "nanite_off"
        private const val K_PAD_SCALE = "pad_scale"
        private const val K_PAD_HAPTICS = "pad_haptics"
        private const val K_GYRO_MODE = "gyro_mode"
        private const val K_GYRO_SENS = "gyro_sens"
        private const val K_GYRO_INVERT_X = "gyro_invert_x"
        private const val K_GYRO_INVERT_Y = "gyro_invert_y"
        private const val K_HUD_MODE = "hud_mode"
        private const val K_HUD_POS = "hud_pos"
        private const val K_HUD_OPACITY = "hud_opacity"
        private const val K_HUD_SCALE = "hud_scale"
        private const val K_HUD_PIPELINES = "hud_pipelines"
        private const val K_LSFG_MULT = "lsfg_multiplier"
        private const val K_SPATIAL = "spatial_upscaler"
        private const val K_SPATIAL_SHARP = "spatial_sharpness"
        const val SPATIAL_OFF = 0
        const val SPATIAL_FSR1 = 1
        const val SPATIAL_SGSR1 = 2
        val SPATIAL_LABELS get() = listOf(tr("Off", "Выкл", "Вимк"), "AMD FSR 1", "Snapdragon SGSR 1")
        /** LSFG's multipliers (frame generation "off" is a choice of its own). */
        val LSFG_MULTIPLIERS = listOf(2, 3)
        private const val K_FRAME_GEN = "frame_gen"
        private const val K_FG_FLOW = "fg_flow"
        private const val K_FG_PERF = "fg_performance"
        // ("fg_engine" and "game_fg_extrapolate2" of 0.1.202-0.1.234 are no longer read; the next save drops them.
        // The engine choice of 2026-12-08, LSFG or FSR 3.1, has a key of its own.)
        private const val K_FG_ENGINE = "fg_present_engine"
        private const val K_FSR_UI_HUDLESS = "fsr_ui_hudless"
        private const val K_FSR_UI_SHADER = "fsr_ui_shader"
        private const val K_GAME_FG_ENGINE = "game_fg_engine"
        private const val K_CPU_MASK = "cpu_mask"
        private const val K_FPS_LIMIT = "fps_limit"
        private const val K_SCREEN_RATE = "screen_rate"
        const val SCREEN_RATE_PANEL = 0
        const val SCREEN_RATE_60 = 1
        val SCREEN_RATE_LABELS get() = listOf(tr("As the phone's", "Как у телефона", "Як у телефона"), tr("60 Hz", "60 Гц", "60 Гц"))
        private const val K_WIDESCREEN = "widescreen"
        private const val K_ASPECT = "aspect_mode"
        private const val K_THERMAL_GUARD = "thermal_guard"
        private const val K_HDR_OUTPUT = "hdr_output"
        private const val K_COMPILE_MODE = "compile_mode"
        const val COMPILE_FAST = 0
        const val COMPILE_BALANCED = 1
        const val COMPILE_QUIET = 2
        private const val K_STARTUP_BUILD = "startup_build"
        const val START_LEAST = 0         // what it would stand still for; the rest when the game asks for it
        const val START_EFFECTS = 1       // that and Unreal Engine's particle effects
        const val START_REST_IN_GAME = 2  // those two, then the rest while the game runs, on the slowest cores
        const val START_ALL = 3           // everything before the game
        val START_LABELS get() = listOf(tr("Minimum", "Минимум", "Мінімум"), tr("Effects", "Эффекты", "Ефекти"),
            tr("Background", "В фоне", "У фоні"), tr("All", "Всё", "Усе"))
        fun startupBuildText(choice: Int): String = when (choice) {
            START_LEAST -> tr("Before the game: only what it would stand still for. The rest is compiled when the game needs it: " +
                "the fastest start, but some things appear a moment later, and an effect can stop the game when it first plays.",
                "До игры — только то, ради чего она бы остановилась. Остальное собирается, когда понадобится: самый быстрый " +
                    "запуск, но часть объектов появляется чуть позже, а новый эффект может остановить игру.",
                "До гри — лише те, заради чого вона б зупинилася. Решта збирається, коли знадобиться: найшвидший запуск, " +
                    "але частина об'єктів з'являється трохи пізніше, а новий ефект може зупинити гру.")
            START_EFFECTS -> tr("The same and fire, smoke and sparks of Unreal Engine games: they do not stop the game when they first " +
                "appear. The rest is compiled when the game needs it.",
                "То же и огонь, дым, искры игр на Unreal Engine: они не остановят игру при первом появлении. Остальное " +
                    "собирается, когда понадобится.",
                "Те саме й вогонь, дим, іскри ігор на Unreal Engine: вони не зупинять гру під час першої появи. Решта " +
                    "збирається, коли знадобиться.")
            START_REST_IN_GAME -> tr("Recommended. The same as Effects; everything else the game has shown before is compiled while you " +
                "play, on the slow cores, after what the game asks for itself.",
                "Рекомендуется. То же, что «Эффекты», а всё остальное, что игра уже показывала, собирается во время игры на слабых " +
                    "ядрах, после того, что она просит сама.",
                "Рекомендовано. Те саме, що «Ефекти», а все інше, що гра вже показувала, збирається під час гри на слабких " +
                    "ядрах, після того, що вона просить сама.")
            else -> tr("Everything the game has shown before is compiled before it starts. The longest start after an update or a " +
                "change of driver; nothing is left for the game. It can be skipped on the start screen.",
                "Всё, что игра уже показывала, собирается до её запуска. Самый долгий запуск после обновления или смены " +
                    "драйвера, зато во время игры ничего не остаётся. На экране запуска это можно пропустить.",
                "Усе, що гра вже показувала, збирається до її запуску. Найдовший запуск після оновлення чи зміни драйвера, " +
                    "зате під час гри нічого не залишається. На екрані запуску це можна пропустити.")
        }
        val COMPILE_LABELS get() = listOf(tr("Fast", "Быстро", "Швидко"), tr("Balanced", "Сбалансированно", "Збалансовано"), tr("Quiet", "Тихо", "Тихо"))
        private const val K_GFX_PREFIX = "gfx."
        private const val K_POPULATION = "gfx_population"

        /**
         * The limit slider moves in steps of [FPS_STEP]: its lowest position means "off", the rest are frames per
         * second (10, 15, ... 120: up to the refresh rate of a 120 Hz panel; before 0.1.182 the top was 60).
         */
        const val FPS_LIMIT_MIN = 10
        const val FPS_LIMIT_MAX = 120
        const val FPS_STEP = 5
        const val FPS_SLIDER_OFF = FPS_LIMIT_MIN - FPS_STEP
        fun fpsFromSlider(pos: Int): Int = if (pos < FPS_LIMIT_MIN) 0 else pos.coerceAtMost(FPS_LIMIT_MAX)
        fun fpsToSlider(fps: Int): Int =
            if (fps == 0) FPS_SLIDER_OFF
            else ((fps + FPS_STEP / 2) / FPS_STEP * FPS_STEP).coerceIn(FPS_LIMIT_MIN, FPS_LIMIT_MAX)
        fun fpsSliderText(pos: Int): String = if (pos < FPS_LIMIT_MIN) tr("off", "выкл", "вимк") else "$pos fps"

        /** Cores of this device (at most 64 fit the mask). */
        val CPU_COUNT: Int = Runtime.getRuntime().availableProcessors().coerceIn(1, 64)

        /** Mask with every core of this device set. */
        fun allCoresMask(): Long = if (CPU_COUNT >= 64) -1L else (1L shl CPU_COUNT) - 1L

        /** "CPU 7\n3.2 GHz" for every core: the labels of the core picker (launcher and in-game panel). */
        fun coreLabels(): List<String> = (0 until CPU_COUNT).map { i ->
            val mhz = coreMaxMhz(i)
            if (mhz > 0) "CPU $i\n" + String.format(java.util.Locale.US, tr("%.1f GHz", "%.1f ГГц", "%.1f ГГц"), mhz / 1000.0)
            else "CPU $i"
        }

        /**
         * This phone's core classes by maximum clock, slowest first: "8 cores: 2×2.0 + 2×2.8 + 3×3.0 + 1×3.2 GHz" on a
         * Snapdragon 8s Gen 4; "8 cores" when sysfs does not tell the clocks.
         */
        fun coreClassesText(): String {
            val n = CPU_COUNT
            val head = countText(n, "core", "cores", "ядро", "ядра", "ядер", "ядро", "ядра", "ядер")
            val mhz = (0 until CPU_COUNT).map { coreMaxMhz(it) }
            if (mhz.all { it == 0 }) return head
            val classes = mhz.groupBy { it }.toSortedMap().entries.joinToString(" + ") { (m, cores) ->
                if (m == 0) "${cores.size}×?" else "${cores.size}×" + String.format(java.util.Locale.US, "%.1f", m / 1000.0)
            }
            return "$head: $classes " + tr("GHz", "ГГц", "ГГц")
        }

        /** Maximum frequency of core i in MHz (0 when sysfs does not tell): tells the big cores from the small ones. */
        fun coreMaxMhz(i: Int): Int = try {
            File("/sys/devices/system/cpu/cpu$i/cpufreq/cpuinfo_max_freq").readText().trim().toInt() / 1000
        } catch (_: Exception) {
            0
        }

        private fun file(ctx: Context): File = File(GameLibrary.currentDir(ctx), "live_settings.properties")

        /**
         * Reads the file; values it does not hold yet come from the launcher's old SharedPreferences keys (builds up
         * to 0.1.97 kept GPU Turbo and the HUD log switch there), then from the defaults.
         */
        fun load(ctx: Context): LiveSettings {
            val s = LiveSettings()
            val p = Properties()
            val f = file(ctx)
            if (f.exists()) {
                try {
                    f.inputStream().use { p.load(it) }
                } catch (_: Exception) {
                }
            }
            val old = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)
            fun int(key: String, fallback: Int): Int = p.getProperty(key)?.trim()?.toIntOrNull() ?: fallback
            fun bool(key: String, fallback: Boolean): Boolean =
                p.getProperty(key)?.trim()?.let { it == "true" } ?: fallback
            s.mtlfxUpscaler = MtlfxUpscaler.stored(int(K_MTLFX_UPSCALER, 0))
            s.fsr4Benchmark = bool(K_FSR4_BENCHMARK, false)
            // Up to 0.1.235 the value was "true" / "false" (on = what is KEEP AWAKE now).
            s.gpuTurbo = when (val v = p.getProperty(K_GPU_TURBO)?.trim()) {
                null -> if (old.getBoolean(LogStorage.KEY_GPU_TURBO, false)) TURBO_KEEP_AWAKE else TURBO_OFF
                "true" -> TURBO_KEEP_AWAKE
                "false" -> TURBO_OFF
                else -> v.toIntOrNull()?.takeIf { it in TURBO_OFF..TURBO_KEEP_AWAKE } ?: TURBO_OFF
            }
            s.adpf = int(K_ADPF, ADPF_ON).coerceIn(ADPF_OFF, ADPF_EFFICIENT)
            s.lowLatency = bool(K_LOW_LATENCY, false)
            s.unlockRefresh = bool(K_UNLOCK_REFRESH, false)
            s.waitForShaders = bool(K_WAIT_FOR_SHADERS, false)
            s.padEnabled = bool(K_PAD_ENABLED, true)
            s.padAutoHideSec = int(K_PAD_AUTOHIDE, 5).let { if (it in AUTO_HIDE_SECONDS) it else 5 }
            s.padOpacity = int(K_PAD_OPACITY, 80).coerceIn(20, 100)
            s.controlScheme = int(K_CONTROL_SCHEME, SCHEME_PAD).let { if (it == SCHEME_TOUCH) it else SCHEME_PAD }
            s.lookSens = int(K_LOOK_SENS, 100).coerceIn(LOOK_SENS_MIN, LOOK_SENS_MAX)
            s.pointerMouse = bool(K_POINTER_MOUSE, false)
            s.pointerSpeed = int(K_POINTER_SPEED, 100).coerceIn(LOOK_SENS_MIN, LOOK_SENS_MAX)
            s.mouseSpeed = int(K_MOUSE_SPEED, 100).coerceIn(LOOK_SENS_MIN, LOOK_SENS_MAX)
            s.padMode = PadMode.named(p.getProperty(K_PAD_MODE))
            s.padMap.scheme = PadScheme.named(p.getProperty(K_PAD_SCHEME), PadScheme.forGame(GameLibrary.current?.bundleId ?: ""))
            for (scheme in PadScheme.values()) s.padMap.read(p.getProperty(K_PAD_KEYS_PREFIX + scheme.name), scheme)
            s.padMouseSpeed = int(K_PAD_MOUSE_SPEED, 100).coerceIn(LOOK_SENS_MIN, LOOK_SENS_MAX)
            s.ownGamepad = bool(K_OWN_GAMEPAD, false)
            s.naniteOff = bool(K_NANITE_OFF, false)
            // Without a saved mode: the old HUD log switch of builds up to 0.1.97 if the launcher still has it,
            // otherwise the FPS line.
            val hudFallback = when {
                !old.contains(LogStorage.KEY_HUD_LOG) -> HUD_FPS
                old.getBoolean(LogStorage.KEY_HUD_LOG, true) -> HUD_FULL
                else -> HUD_FULL
            }
            s.hudMode = int(K_HUD_MODE, hudFallback).coerceIn(HUD_OFF, HUD_FULL)
            s.hudPos = int(K_HUD_POS, 0).coerceIn(0, 5)
            s.hudOpacity = int(K_HUD_OPACITY, 90).coerceIn(20, 100)
            s.hudScale = int(K_HUD_SCALE, 100).let { if (it in HUD_SCALES) it else 100 }
            s.hudPipelines = bool(K_HUD_PIPELINES, false)
            s.spatialUpscaler = int(K_SPATIAL, SPATIAL_OFF).coerceIn(SPATIAL_OFF, SPATIAL_SGSR1)
            s.spatialSharpness = (int(K_SPATIAL_SHARP, 80).coerceIn(0, 100) / 5) * 5
            s.padScale = int(K_PAD_SCALE, 100).coerceIn(PAD_SCALE_MIN, PAD_SCALE_MAX)
            s.padHaptics = int(K_PAD_HAPTICS, 1).coerceIn(0, 2)
            s.gyroMode = int(K_GYRO_MODE, 0).coerceIn(0, 2)
            s.gyroSens = int(K_GYRO_SENS, 100).coerceIn(LOOK_SENS_MIN, LOOK_SENS_MAX)
            s.gyroInvertX = bool(K_GYRO_INVERT_X, false)
            s.gyroInvertY = bool(K_GYRO_INVERT_Y, false)
            s.frameGen = int(K_FRAME_GEN, 0).let { if (it in FRAME_GEN_VALUES) it else 0 }
            s.fgFlow = int(K_FG_FLOW, 50).let { if (it in FG_FLOW_VALUES) it else 50 }
            s.fgPerformance = bool(K_FG_PERF, true)
            s.fgEngine = if (int(K_FG_ENGINE, FG_ENGINE_LSFG) == FG_ENGINE_FSR) FG_ENGINE_FSR else FG_ENGINE_LSFG
            // Before 0.2.x the multiplier was only frameGen: an LSFG run carries it over.
            s.lsfgMultiplier = int(K_LSFG_MULT, if (s.fgEngine == FG_ENGINE_LSFG && s.frameGen in LSFG_MULTIPLIERS) s.frameGen else 2)
                .let { if (it in LSFG_MULTIPLIERS) it else 2 }
            s.fsrUiHudless = bool(K_FSR_UI_HUDLESS, false)
            s.fsrUiShader = bool(K_FSR_UI_SHADER, false)
            s.gameFgEngine = int(K_GAME_FG_ENGINE, GAME_FG_AUTO).let { if (it in GAME_FG_CHOICES) it else GAME_FG_AUTO }
            // A mask that names every core, or none of this device's, means "no restriction".
            s.cpuMask = (p.getProperty(K_CPU_MASK)?.trim()?.toLongOrNull() ?: 0L) and allCoresMask()
            if (s.cpuMask == allCoresMask()) s.cpuMask = 0L
            s.fpsLimit = int(K_FPS_LIMIT, 0).let { if (it == 0) 0 else it.coerceIn(FPS_LIMIT_MIN, FPS_LIMIT_MAX) }
            s.screenRate = int(K_SCREEN_RATE, SCREEN_RATE_PANEL).coerceIn(SCREEN_RATE_PANEL, SCREEN_RATE_60)
            s.thermalGuard = bool(K_THERMAL_GUARD, true)
            s.hdrOutput = bool(K_HDR_OUTPUT, false)
            s.compileMode = int(K_COMPILE_MODE, COMPILE_BALANCED).coerceIn(COMPILE_FAST, COMPILE_QUIET)
            // Up to 0.3.86 a switch in the launcher's preferences: compile before the start, or not.
            s.startupBuild = int(K_STARTUP_BUILD, if (LogStorage.gamePrefs(ctx).getBoolean(LogStorage.KEY_PSO_WARMUP, true))
                START_REST_IN_GAME else START_LEAST).coerceIn(START_LEAST, START_ALL)
            // (0.1.102 / 0.1.103 kept this switch in the launcher's preferences.)
            s.widescreen = bool(K_WIDESCREEN, old.getBoolean(LogStorage.KEY_WIDESCREEN, false))
            // The ratio (0.2.45); a file from before it has only the widescreen switch, read just above.
            p.getProperty(K_ASPECT)?.trim()?.toIntOrNull()?.let { s.aspectMode = it.coerceIn(ASPECT_16_9, ASPECT_4_3) }
            for (g in GameGraphics.groups) {
                p.getProperty(K_GFX_PREFIX + g.id)?.trim()?.let { saved ->
                    g.levels.firstOrNull { it.matches(saved) }?.let { s.gfxLevels[g.id] = it.key }
                }
            }
            s.population = (int(K_POPULATION, 100).coerceIn(0, 100) / 5) * 5
            s.overlay.read { key -> p.getProperty(key) }
            s.known = s.toProperties()
            return s
        }
    }
}
