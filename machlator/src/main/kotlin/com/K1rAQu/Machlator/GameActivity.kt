package com.K1rAQu.Machlator

import android.app.Activity
import android.app.ActivityManager
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ActivityInfo
import android.os.Build
import android.graphics.Color
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.BatteryManager
import android.os.PowerManager
import android.os.Process
import android.os.SystemClock
import android.system.Os
import android.system.OsConstants
import android.hardware.input.InputManager
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.Toast
import java.io.File
import java.util.Locale
import kotlin.math.abs

class GameActivity : Activity(), SurfaceHolder.Callback {
    companion object {
        // Process-wide (the game runs in the ":game" process): Android may destroy and recreate this
        // activity while it is in the background; the new instance must reattach to the running game
        // instead of starting a second nativeRunGame in the same process.
        @Volatile
        private var gameRunning = false
        /** The store's sign-in of this run is over: a screen made anew while the game runs does not show it again. */
        @Volatile
        private var storeStepDone = false
        /** The screen in front; the start's thread talks to this one (the system may have made it anew meanwhile). */
        @Volatile
        private var front: GameActivity? = null
        /** nativeRunGame returned: nothing native may be called any more, from any screen of this process. */
        @Volatile
        private var gameReturned = false

        /** After the system reports the end of this screen's coming up (and of the turn): the last frames of it. */
        private const val SCREEN_SETTLE_MS = 120L
        /** The longest the start waits for that report, counted from the surface: about three turns' worth. */
        private const val SCREEN_SETTLE_TIMEOUT_MS = 1500L
        /** The system's animation of the screen turning on its side, after the new shape arrived (endTurn). */
        private const val TURN_SETTLE_MS = 500L
        /** The screen was touched so recently that a key or the mouse does not take the on-screen controls away. */
        private const val FINGER_RESTS_MS = 5000L
        /** The longest the loading picture waits for that turn. */
        private const val TURN_TIMEOUT_MS = 2000L

        const val EXTRA_GAME_ROOT = "game_root"
        const val EXTRA_PROFILE_ID = "profile_id"
        const val EXTRA_GAME_ID = "game_id"                   // GameLibrary id: whose settings and data this run uses
        const val EXTRA_APP_BUNDLE = "app_bundle"
        const val EXTRA_EXE_PATH = "exe_path"
        const val EXTRA_DATA_DIR = "data_dir"
        const val EXTRA_LOG_PATH = "log_path"
        const val EXTRA_ALARM_SEC = "alarm_sec"
        const val EXTRA_DEBUG_LOG = "debug_log"
        const val EXTRA_DEBUG_MODE = "debug_mode"             // the Debug tab's switch: Debug-only choices (FSR 4) apply
        const val EXTRA_SHADER_DEBUG = "shader_debug"
        const val EXTRA_PSO_WARMUP_ONLY = "pso_warmup_only"
        const val EXTRA_RENDER_WIDTH = "render_width"
        const val EXTRA_RENDER_HEIGHT = "render_height"
        const val EXTRA_VK_DRIVER_DIR = "vk_driver_dir"
        const val EXTRA_VK_DRIVER_LIB = "vk_driver_lib"
        const val EXTRA_TU_DEBUG = "tu_debug"
        const val EXTRA_TU_AUTOTUNE = "tu_autotune_algo"
        const val EXTRA_IR3_DEBUG = "ir3_shader_debug"
        const val EXTRA_GPU_TURBO = "gpu_turbo"
        const val EXTRA_PERF_DIAG = "perf_diagnostics"
        const val EXTRA_GPU_BREADCRUMBS = "gpu_breadcrumbs"
        const val EXTRA_SPLIT_DRAWS = "split_indexed_draws"   // MachlatorJni.SPLIT_DRAWS_*: Debug switch, 0 = Auto
        const val EXTRA_AB_FLAGS = "ab_flags"
        const val EXTRA_LSFG_DLL = "lsfg_dll"                 // path of the player's Lossless.dll, "" = no frame gen
        const val EXTRA_GAME_RAM_MB = "game_ram_mb"           // memory the game is told the machine has; 0 = real
        // "Steam" mode: the app id to sign the Steam host in for on the start screen (steamSignIn); 0 = offline.
        const val EXTRA_STEAM_APP_ID = "steam_app_id"
        const val EXTRA_DISCORD_STUB = "discord_stub"         // a bundled Discord SDK replaced by the runtime's stub
        const val EXTRA_STEAM_DRM_FREE = "steam_drm_free"    // offline Steam API pretends init succeeded
        const val EXTRA_MAC_ADDRESS = "mac_address"           // Mac App Store game: en0 address of the Mac it came from
        const val EXTRA_GAME_ARGS = "game_args"               // arguments another app of the game gave it ([Relaunch])

        /**
         * Render width for `height` in an aspect mode (LiveSettings.ASPECT_*), a multiple of 8; `screen` is the screen's
         * long side / short side, any shape: wider than 16:9 (phones) or narrower (tablets, foldables). At 16:9 it is
         * `width16x9`, the launcher's own width for that height.
         */
        fun renderWidth(mode: Int, height: Int, width16x9: Int, screen: Double): Int {
            val aspect = LiveSettings.aspectRatio(mode, screen)
            if (Math.abs(aspect - 16.0 / 9.0) <= 0.01) return width16x9
            return (Math.round(height * aspect / 8.0).toInt() * 8).coerceAtLeast(16)
        }
        /** How long the game may take to save and end when the player quits (quitGame). */
        private const val QUIT_GAME_MS = 6000L
        private const val LOG_ROWS = 3

        /** 16:9 render resolutions offered by the launcher: label, width, height. */
        val RESOLUTIONS: List<Triple<String, Int, Int>> = listOf(
            Triple("240p", 426, 240),
            Triple("360p", 640, 360),
            Triple("480p", 854, 480),
            Triple("540p", 960, 540),
            Triple("720p", 1280, 720),
            Triple("900p", 1600, 900),
            Triple("1080p", 1920, 1080),
            Triple("1440p", 2560, 1440),
            Triple("4K", 3840, 2160),
        )
        const val DEFAULT_RENDER_HEIGHT = 1080

        fun resolutionForHeight(h: Int): Triple<String, Int, Int> =
            RESOLUTIONS.firstOrNull { it.third == h } ?: RESOLUTIONS.first { it.third == DEFAULT_RENDER_HEIGHT }

        /**
         * Parts of thermal zone names that mark a zone which is not a temperature reading: stepped throttling levels,
         * cooling devices, limits-management and hotplug / isolation zones, trip set points, virtual (skin-model)
         * zones. Matched against the lower-case zone type.
         */
        // A sensor this far above the next hottest of its kind is a momentary misreading (maxTempC).
        private const val TEMP_SPIKE_C = 25.0
        private val NOT_A_SENSOR = listOf("step", "cdev", "cooling", "lmh", "limit", "hotplug", "isolat", "trip", "throttl", "virt")
    }

    // The size the game renders at (runtime DisplayConfig: the NSScreen / CGDisplay size it sees).
    private var gameWidth = 1920
    private var gameHeight = 1080

    /** SurfaceView that keeps the given aspect ratio inside the space its parent offers. */
    private class AspectSurfaceView(ctx: Context, private var aw: Int, private var ah: Int) : SurfaceView(ctx) {
        /** A new aspect ratio (the game's screen changed its size): the view is measured again. */
        fun setAspect(w: Int, h: Int) {
            if (w == aw && h == ah) return
            aw = w
            ah = h
            requestLayout()
        }

        override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
            val w = MeasureSpec.getSize(widthMeasureSpec)
            val h = MeasureSpec.getSize(heightMeasureSpec)
            if (w == 0 || h == 0) {
                super.onMeasure(widthMeasureSpec, heightMeasureSpec)
                return
            }
            var vw = w
            var vh = (w.toLong() * ah / aw).toInt()
            if (vh > h) {
                vh = h
                vw = (h.toLong() * aw / ah).toInt()
            }
            // The render width is rounded to a multiple of 8, so a picture of the screen's own shape misses it by a few
            // pixels: up to 1 % is filled instead of leaving a thin bar.
            if (w - vw <= w / 100 && h - vh <= h / 100) {
                vw = w
                vh = h
            }
            setMeasuredDimension(vw, vh)
        }
    }

    private var launched: Boolean
        get() = gameRunning
        set(v) { gameRunning = v }
    // The HUD card over the game (GameHud): its rows are filled here, from the runtime's counters and the phone's sensors.
    private lateinit var hud: GameHud
    private val perfHandler = Handler(Looper.getMainLooper())
    /** Reads the temperatures, /proc and sysfs for the HUD and the log ([onSensorThread]). */
    private val sensorThread by lazy { android.os.HandlerThread("mlr-sensors", Process.THREAD_PRIORITY_BACKGROUND).apply { start() } }
    private val sensorHandler by lazy { Handler(sensorThread.looper) }
    private val sensorJobs = java.util.concurrent.atomic.AtomicInteger(0)

    /** [work] on the sensor thread; left out while that thread is behind, and once the runtime is gone. */
    private fun onSensorThread(work: () -> Unit) {
        if (sensorJobs.get() >= 2 || isDestroyed) return
        sensorJobs.incrementAndGet()
        val posted = sensorHandler.post {
            try { if (!gameReturned) work() } catch (e: Exception) { android.util.Log.w("MLR_UI", "sensors: $e") } finally { sensorJobs.decrementAndGet() }
        }
        if (!posted) sensorJobs.decrementAndGet()
    }
    // [4]: frames added by frame generation (cumulative), [5]: stub shaders, [6]: GPU busy ns seen from the CPU
    private val perfStats = LongArray(7)
    private var stubToastShown = false
    private var fgWindowMs = 0L
    private var fgWindowFrames = 0L
    private var fgRate = 0.0
    // Detailed HUD: pipelines being built, queued and done (two rows; the second only while something happens).
    private val pipeStats = LongArray(12)
    // The game's MetalFX upscaler (nativeGetMtlfxState): its first pass, and the detailed HUD's FSR 4 row.
    private val mtlfxState = IntArray(9)
    // Detailed HUD, a game from a PC: transfer rate and how many reads the phone's cache answered (runtime/vfs).
    private val netStats = LongArray(7)
    private var netPrev = LongArray(3)  // bytes fetched, hits, misses at the previous sample
    private var netPrevAt = 0L
    // Totals of the last 5 s, one sample per 0.5 s (waits, wait ns, skips): the rates of the row.
    private val pipeHistory = ArrayDeque<LongArray>()
    private var cpuTempZones: List<File>? = null  // thermal_zone*/temp of CPU / GPU sensors, found on first use
    private var gpuTempZones: List<File>? = null
    private var lastThermalStatus = -1  // PowerManager.currentThermalStatus last written to the log
    private var lastBatteryKey = ""     // battery band / charging / power saver last written to the log
    private var lastGpuQueueNs = 0L
    private lateinit var controlsView: ControlsView
    // The other control scheme: touches as the game's mouse and keyboard (live.controlScheme picks one).
    private lateinit var controls: ControlProfiles
    private lateinit var editor: ControlsEditor
    private lateinit var activityManager: ActivityManager
    private val memInfo = ActivityManager.MemoryInfo()
    private val cores = Runtime.getRuntime().availableProcessors().coerceAtLeast(1)
    private var lastLoadWallMs = 0L
    private var lastCpuMs = 0L
    private var lastGpuBusyNs = 0L
    private var kgslReadable = true
    private var tick = 0
    // Refresh rate last handed to the runtime. Android switches the display's rate on its own while the game runs
    // (log 204159 started at 120 Hz, SurfaceFlinger showed the game at 60 Hz): the HUD loop re-reads it.
    private var sentDisplayHz = 0f
    // Display mode asked for while the game runs (0 = none asked yet), and the surface whose frame-rate vote was set
    // (updatePreferredDisplayMode).
    private var requestedModeId = 0
    private var votedSurface: Surface? = null
    private var votedSurfaceHz = 0f
    // Runtime GPU timestamps (the HUD GPU-load fallback needs them).
    private var perfDiag = false
    private var abFlags = 0  // MachlatorJni.AB_*: A/B switches of the runtime audit (launcher debug mode)
    // Values the settings panel changes while the game runs (shared with the launcher through a file).
    private lateinit var live: LiveSettings

    /**
     * What the launcher found about MetalFX in the game's files (MetalFxProbe, its cache in the game's data folder);
     * null = not searched yet.
     */
    private val metalFx: MetalFxProbe.Support? by lazy {
        GameLibrary.current?.let { MetalFxProbe.cached(File(GameLibrary.dataDir(this, it.id), "metalfx.txt")) }
    }

    /**
     * The game has run its MetalFX upscaler, in an earlier run or in this one (checkMetalFxRun). Decides the overlay's
     * upscaler and frame generation choices and the engine that runs.
     */
    private var mfxRan = false
    private lateinit var settingsPanel: GameSettingsPanel
    // The PSO compile screen has no game picture: its progress is the log, so the full HUD always shows there.
    private var psoWarmupOnly = false
    private val hudMode: Int get() = if (psoWarmupOnly) LiveSettings.HUD_FULL_LOG else live.hudMode

    /** Adreno GPU load from kgsl sysfs (system-wide); null when SELinux denies the read on this device. */
    private fun readKgslBusy(): Int? {
        if (!kgslReadable) return null
        for (path in arrayOf(
            "/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage",
            "/sys/class/kgsl/kgsl-3d0/devfreq/gpu_load",
        )) {
            try {
                val v = File(path).readText().trim().removeSuffix("%").trim().toIntOrNull()
                if (v != null) return v.coerceIn(0, 100)
            } catch (_: Exception) {
            }
        }
        kgslReadable = false
        return null
    }

    /**
     * Finds the readable CPU / GPU sensors under /sys/class/thermal (empty when SELinux denies the reads) and writes
     * what it found to the log once.
     *
     * Besides the real sensors, vendors expose zones with "cpu" / "gpu" in the name that are not readings: stepped
     * throttling levels, cooling devices, limits and set points (friend's log 2026-12-02, Motorola edge 70 max / SM8845:
     * "CPU 105.0 C" at start with the GPU at 32 C, the battery at 21 C and thermal status none - the hottest "cpu" zone
     * was one of those). They are left out by name, and by value at start: a chip sensor far above the other sensors of
     * its kind, or one that would be throttling hard while the phone is cool, holds something else. A real sensor that
     * heats up later keeps being read; the check only runs once, when the HUD starts.
     */
    private fun findTempZones() {
        class Zone(val type: String, val file: File, val c: Double)
        val cpu = ArrayList<Zone>()
        val gpu = ArrayList<Zone>()
        val left = ArrayList<String>()
        val fmt = { c: Double -> String.format(Locale.US, "%.1f", c) }
        try {
            File("/sys/class/thermal").listFiles()?.sortedBy { it.name.removePrefix("thermal_zone").toIntOrNull() ?: 0 }
                ?.forEach { zone ->
                    if (!zone.name.startsWith("thermal_zone")) return@forEach
                    val type = try { File(zone, "type").readText().trim().lowercase(Locale.US) } catch (_: Exception) { return@forEach }
                    val temp = File(zone, "temp")
                    val c = readTempC(temp) ?: return@forEach
                    // Sensor names differ by SoC vendor: Qualcomm cpu-0-0-0 / cpuss-0 / gpuss-0, MediaTek mtktscpu /
                    // cpu-big-core0 / soc_max / gpu1, Samsung Exynos and Google Tensor BIG / MID / LITTLE / G3D.
                    val list = when {
                        type.contains("cpu") || type == "big" || type == "mid" || type == "little" -> cpu
                        type.contains("gpu") || type == "g3d" -> gpu
                        else -> return@forEach
                    }
                    if (NOT_A_SENSOR.any { type.contains(it) }) {
                        left.add("${type} ${fmt(c)} (name: not a sensor)")
                        return@forEach
                    }
                    list.add(Zone(type, temp, c))
                }
        } catch (_: Exception) {
        }
        val battTenths = registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
            ?.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, Int.MIN_VALUE) ?: Int.MIN_VALUE
        val batt = if (battTenths != Int.MIN_VALUE) battTenths / 10.0 else null
        val cool = (getSystemService(Context.POWER_SERVICE) as PowerManager).currentThermalStatus <=
            PowerManager.THERMAL_STATUS_LIGHT
        // At start the sensors of one kind sit close together (cores under load differ by ~10-20 C): one far above
        // the middle of the others is not a reading. With too few sensors to compare, a chip sensor at a level where
        // it would be throttling hard while the phone is cool and the battery cold is not one either.
        fun plausible(list: ArrayList<Zone>): List<File> {
            val median = list.map { it.c }.sorted().let { if (it.isEmpty()) 0.0 else it[it.size / 2] }
            return list.filter { z ->
                val why = when {
                    list.size >= 3 && z.c > median + 25.0 -> "far above the other sensors of its kind (middle ${fmt(median)})"
                    cool && z.c >= 95.0 && batt != null && batt < 40.0 && z.c > batt + 55.0 ->
                        "too hot for a cool phone (battery ${fmt(batt)})"
                    else -> null
                }
                if (why != null) left.add("${z.type} ${fmt(z.c)} ($why)")
                why == null
            }.map { it.file }
        }
        val cpuFiles = plausible(cpu)
        val gpuFiles = plausible(gpu).toMutableList()
        val kgsl = File("/sys/class/kgsl/kgsl-3d0/temp")
        val kgslC = if (gpuFiles.isEmpty()) readTempC(kgsl) else null
        if (kgslC != null) gpuFiles.add(kgsl)
        cpuTempZones = cpuFiles
        gpuTempZones = gpuFiles
        fun names(list: ArrayList<Zone>, kept: List<File>) =
            list.filter { kept.contains(it.file) }.joinToString(", ") { "${it.type} ${fmt(it.c)}" }.ifEmpty { "none" }
        MachlatorJni.nativeLogLine(
            "Temperature sensors: CPU = max of ${cpuFiles.size} (${names(cpu, cpuFiles)}) | GPU = max of ${gpuFiles.size} (" +
                (if (kgslC != null) "kgsl-3d0 ${fmt(kgslC)}" else names(gpu, gpuFiles)) + ")" +
                (if (left.isNotEmpty()) " | left out: ${left.joinToString(", ")}" else ""),
        )
    }

    /**
     * What the start screen's steps said (the store's sign-in). The runtime's log is not open while they run, so up to
     * 0.3.59 these lines reached logcat only, and a log of a start that needed "Try again" did not say why
     * (2026-12-13). They are kept here and written with the run's first facts ([logStartFacts]).
     */
    private val startNotes = java.util.concurrent.ConcurrentLinkedQueue<String>()
    private fun startNote(line: String) {
        startNotes += line
        MachlatorJni.nativeLogLine(line)
    }

    /** Sensor value in degrees C (sysfs reports millidegrees on Qualcomm, degrees on some sensors). */
    /**
     * Once per run, into the runtime log: the launcher's game file check that let this start through, and how the
     * previous game process ended. A log that stops without a crash report (friends' logs 2026-11-30 and 2026-12-03:
     * the first intro frames, then back to the launcher) can be an outside kill, the game's own exit or a lost tail;
     * the system keeps the reason (ApplicationExitInfo), so the next run's log says which it was.
     */
    private fun logStartFacts() {
        while (true) MachlatorJni.nativeLogLine("Before the game started: " + (startNotes.poll() ?: break))
        try {
            val am = getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager
            val me = android.os.Process.myPid()
            val all = am.getHistoricalProcessExitReasons(packageName, 0, 16)
            val prev = all.firstOrNull { it.processName.endsWith(":game") && it.pid != me }
            MachlatorJni.nativeLogLine(
                if (prev == null) "Previous game process: no exit record kept by the system" else "Previous game process ${exitRecord(prev)}")
            // The Steam host's ends too: a game started with Steam ends when its host does (Valve's client asserts).
            all.filter { it.processName.endsWith(":steam") }.take(4).forEach {
                MachlatorJni.nativeLogLine("Earlier Steam host process ${exitRecord(it)}")
            }
        } catch (e: Exception) {
            MachlatorJni.nativeLogLine("Previous game process: exit record not readable ($e)")
        }
    }

    private fun exitRecord(r: android.app.ApplicationExitInfo): String {
        val reason = when (r.reason) {
            android.app.ApplicationExitInfo.REASON_EXIT_SELF -> "EXIT_SELF (the process called exit)"
            android.app.ApplicationExitInfo.REASON_SIGNALED -> "SIGNALED (killed by a signal)"
            android.app.ApplicationExitInfo.REASON_LOW_MEMORY -> "LOW_MEMORY (low memory killer)"
            android.app.ApplicationExitInfo.REASON_CRASH -> "CRASH (Java)"
            android.app.ApplicationExitInfo.REASON_CRASH_NATIVE -> "CRASH_NATIVE"
            android.app.ApplicationExitInfo.REASON_ANR -> "ANR"
            android.app.ApplicationExitInfo.REASON_INITIALIZATION_FAILURE -> "INITIALIZATION_FAILURE"
            android.app.ApplicationExitInfo.REASON_PERMISSION_CHANGE -> "PERMISSION_CHANGE"
            android.app.ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE -> "EXCESSIVE_RESOURCE_USAGE"
            android.app.ApplicationExitInfo.REASON_USER_REQUESTED -> "USER_REQUESTED"
            android.app.ApplicationExitInfo.REASON_USER_STOPPED -> "USER_STOPPED"
            android.app.ApplicationExitInfo.REASON_DEPENDENCY_DIED -> "DEPENDENCY_DIED"
            android.app.ApplicationExitInfo.REASON_OTHER -> "OTHER"
            else -> "reason ${r.reason}"
        }
        val at = java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.US).format(java.util.Date(r.timestamp))
        return "(pid ${r.pid}) ended at $at: $reason, status ${r.status}" +
            " (for SIGNALED / CRASH_NATIVE the signal number), importance ${r.importance}," +
            " rss ${r.rss / 1024} MiB, pss ${r.pss / 1024} MiB" + (r.description?.let { " | $it" } ?: "")
    }

    private fun readTempC(f: File): Double? = try {
        val raw = f.readText().trim().toLong()
        val c = if (raw > 1000 || raw < -1000) raw / 1000.0 else raw.toDouble()
        if (c > -40.0 && c < 150.0) c else null
    } catch (_: Exception) {
        null
    }

    /**
     * The hottest sensor of a kind, without a lone spike: one Snapdragon core sensor can read ~105 °C for a moment
     * while its neighbours sit at 50-60 °C and the system's thermal status stays "none" (user report, 0.2.82, CPU at
     * 8 %). A reading more than [TEMP_SPIKE_C] above the next hottest of at least three is skipped (logged, rarely);
     * a real heat-up moves the neighbouring cores too and is shown.
     */
    private fun maxTempC(zones: List<File>?): Double? {
        val all = zones?.mapNotNull { readTempC(it) }?.sortedDescending() ?: return null
        if (all.isEmpty()) return null
        if (all.size >= 3 && all[0] - all[1] > TEMP_SPIKE_C) {
            val now = SystemClock.uptimeMillis()
            if (now - lastSpikeLogAt > 60_000L) {
                lastSpikeLogAt = now
                MachlatorJni.nativeLogLine(String.format(Locale.US,
                    "HUD: temperature spike skipped: one sensor at %.1f C, the next hottest at %.1f C (%d sensors; logged once a minute)",
                    all[0], all[1], all.size))
            }
            return all[1]
        }
        return all[0]
    }
    private var lastSpikeLogAt = Long.MIN_VALUE / 2

    /**
     * A temperature as a HUD value: plain while it is fine, amber when hot, red when about to throttle. Chip sensors
     * (CPU / GPU) by where Snapdragon parts start and keep throttling (~85-95 °C); the battery by Android's own limits
     * for charging and warnings (~42-45 °C).
     */
    private fun tempValue(c: Double?, battery: Boolean): CharSequence {
        if (c == null) return "—"
        val text = String.format(Locale.US, "%.0f°", c)
        val (hot, crit) = if (battery) 42.0 to 45.0 else 85.0 to 95.0
        return when {
            c >= crit -> hud.colored(text, Ui.DANGER)
            c >= hot -> hud.colored(text, Ui.WARN)
            else -> text
        }
    }

    /**
     * CPU / GPU / battery temperatures for the detailed HUD. The system thermal status is not shown; it goes to the
     * log when it changes.
     */
    private fun updateTemps() {
        if (cpuTempZones == null) {
            findTempZones()
            logStartFacts()
        }
        val battery = registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        val battTenths = battery?.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, Int.MIN_VALUE) ?: Int.MIN_VALUE
        val cpu = maxTempC(cpuTempZones)
        // The background shader compiles (PSO warm-up) slow down as the CPU heats up (compile_gov).
        if (cpu != null) MachlatorJni.nativeSetCpuTemp(cpu.toFloat())
        val gpu = maxTempC(gpuTempZones)
        val batt = if (battTenths != Int.MIN_VALUE) battTenths / 10.0 else null
        val parts = arrayListOf<Pair<String, CharSequence>>(
            "CPU" to tempValue(cpu, false), "GPU" to tempValue(gpu, false), tr("Battery", "Батарея", "Батарея") to tempValue(batt, true))
        // Battery charge: on a nearly empty battery the phone's battery limiter lowers GPU / CPU clocks with no thermal
        // status at all (log 20261201_160858: 2 %, every shader 20-25 % slower than an hour before on a hotter phone).
        val level = battery?.getIntExtra(BatteryManager.EXTRA_LEVEL, -1) ?: -1
        val scale = battery?.getIntExtra(BatteryManager.EXTRA_SCALE, 100) ?: 100
        val pct = if (level >= 0 && scale > 0) level * 100 / scale else -1
        val plugged = (battery?.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) ?: 0) != 0
        val pm = getSystemService(Context.POWER_SERVICE) as PowerManager
        val saver = pm.isPowerSaveMode
        if (pct in 0..15 && !plugged) parts += tr("charge", "заряд", "заряд") to hud.colored("$pct%", Ui.DANGER)
        val tempsText = hud.line(*parts.toTypedArray())
        runOnUiThread { hud.temps.text = tempsText }
        val batteryKey = "${when { pct < 0 -> -1; pct <= 5 -> 5; pct <= 10 -> 10; pct <= 15 -> 15; pct <= 20 -> 20; else -> 100 }}" +
            "/$plugged/$saver"
        if (batteryKey != lastBatteryKey) {
            MachlatorJni.nativeLogLine(
                "Battery: ${if (pct >= 0) "$pct %" else "?"}, ${if (plugged) "charging" else "not charging"}, power " +
                    "saver ${if (saver) "ON" else "off"}" +
                    if (pct in 0..15 && !plugged) " - LOW: the phone may lower GPU / CPU clocks to protect the battery " +
                        "(fps drops with no thermal status)" else "",
            )
            lastBatteryKey = batteryKey
        }
        val status = pm.currentThermalStatus
        if (status != lastThermalStatus) {
            val name = when (status) {
                PowerManager.THERMAL_STATUS_NONE -> "none"
                PowerManager.THERMAL_STATUS_LIGHT -> "light"
                PowerManager.THERMAL_STATUS_MODERATE -> "moderate"
                PowerManager.THERMAL_STATUS_SEVERE -> "severe"
                PowerManager.THERMAL_STATUS_CRITICAL -> "critical"
                PowerManager.THERMAL_STATUS_EMERGENCY -> "emergency"
                else -> "shutdown"
            }
            val f = { c: Double? -> if (c != null) String.format(Locale.US, "%.1f", c) else "-" }
            MachlatorJni.nativeLogLine(
                "Thermal status ${if (lastThermalStatus < 0) "at start" else "changed"}: $name " +
                    "(CPU ${f(cpu)} C, GPU ${f(gpu)} C, battery ${f(batt)} C)",
            )
            lastThermalStatus = status
        }
    }

    /** Resident memory of this process (the game), bytes. */
    private fun readProcessRss(): Long = try {
        val pages = File("/proc/self/statm").readText().trim().split(' ')[1].toLong()
        pages * Os.sysconf(OsConstants._SC_PAGESIZE)  // 4 KiB or 16 KiB pages
    } catch (_: Exception) {
        0L
    }

    // The game's threads' CPU time at the last look (tid -> utime + stime, clock ticks) and when that was.
    private var threadTicks = HashMap<Int, Long>()
    private var threadTicksMs = 0L
    private val clockTicks = runCatching { Os.sysconf(OsConstants._SC_CLK_TCK) }.getOrDefault(100L).coerceAtLeast(1L)

    /**
     * The busiest thread of this process over the time since the last call, in percent of one core (0..100); -1 on the
     * first call or when /proc/self/task cannot be read. A process may read its own threads' stat files.
     */
    private fun busiestThreadPct(nowMs: Long): Int {
        val tasks = File("/proc/self/task").listFiles() ?: return -1
        val ticks = HashMap<Int, Long>(tasks.size * 2)
        var top = 0L
        for (t in tasks) {
            val tid = t.name.toIntOrNull() ?: continue
            val s = runCatching { File(t, "stat").readText() }.getOrNull() ?: continue
            // Fields after the name in parentheses (the name may hold spaces): state is field 3, utime 14, stime 15.
            val f = s.substring(s.lastIndexOf(')') + 2).split(' ')
            val v = (f.getOrNull(11)?.toLongOrNull() ?: continue) + (f.getOrNull(12)?.toLongOrNull() ?: 0L)
            ticks[tid] = v
            val before = threadTicks[tid] ?: continue
            if (v - before > top) top = v - before
        }
        val dt = nowMs - threadTicksMs
        val first = threadTicksMs == 0L
        threadTicks = ticks
        threadTicksMs = nowMs
        if (first || dt <= 0) return -1
        return (top * 1000L * 100L / clockTicks / dt).coerceIn(0L, 100L).toInt()
    }

    /** CPU / GPU / RAM line, refreshed once a second (rates over that second). */
    private fun updateLoadLine(gpuBusyNs: Long, gpuQueueNs: Long) {
        val now = SystemClock.elapsedRealtime()
        val cpuMs = Process.getElapsedCpuTime()
        val dtMs = now - lastLoadWallMs
        // The busiest thread: read only while the detailed HUD shows it (a hundred-odd small files a second).
        val topThreadPct = if (hud.detailed) busiestThreadPct(now) else { threadTicksMs = 0L; -1 }
        if (lastLoadWallMs != 0L && dtMs > 0) {
            // Apps cannot read /proc/stat since Android 8: CPU is this process's load (all its threads' CPU time,
            // CLOCK_PROCESS_CPUTIME_ID) over the cores it may run on: all of them, or the ones left by the "CPU cores
            // for the game" setting (2026-12-10: up to then always all of them, so a game held to 4 cores never
            // showed more than 50 %).
            val usable = if (live.cpuMask != 0L) java.lang.Long.bitCount(live.effectiveCpuMask()).coerceIn(1, cores) else cores
            val cpuPct = ((cpuMs - lastCpuMs) * 100L / (dtMs * usable)).coerceIn(0L, 100L)
            // GPU load: kgsl sysfs (system-wide) where the device lets apps read it; otherwise how long our own
            // command buffers kept the GPU busy over wall time: GPU timestamps with performance diagnostics on, the
            // submit -> completion spans the runtime always tracks otherwise.
            val kgsl = readKgslBusy()
            val tsNs = gpuBusyNs - lastGpuBusyNs
            val busyNs = if (perfDiag && tsNs > 0L) tsNs else gpuQueueNs - lastGpuQueueNs
            val gpuPct = kgsl?.toLong() ?: (busyNs / 10_000L / dtMs).coerceIn(0L, 100L)
            activityManager.getMemoryInfo(memInfo)
            val usedB = memInfo.totalMem - memInfo.availMem
            val gb = 1024.0 * 1024.0 * 1024.0
            // The row is built only while it is on screen; the counters below stay current either way.
            if (hud.detailed) {
                val loadText = hud.line(
                    "CPU" to "$cpuPct%",
                    // The busiest thread's share of one core: a game held back by one thread (its main or render
                    // thread at 100 %) shows a low total above.
                    tr("thread", "поток", "потік") to (if (topThreadPct >= 0) "$topThreadPct%" else "—"),
                    "GPU" to "$gpuPct%",
                    tr("RAM", "ОЗУ", "ОЗП") to String.format(Locale.US, tr("%.1f / %.1f GB", "%.1f / %.1f ГБ", "%.1f / %.1f ГБ"), usedB / gb, memInfo.totalMem / gb),
                    tr("game", "игра", "гра") to String.format(Locale.US, tr("%.1f GB", "%.1f ГБ", "%.1f ГБ"), readProcessRss() / gb),
                )
                runOnUiThread { hud.load.text = loadText }
            }
        }
        lastLoadWallMs = now
        lastCpuMs = cpuMs
        lastGpuBusyNs = gpuBusyNs
        lastGpuQueueNs = gpuQueueNs
    }

    private lateinit var loadingView: LoadingView
    /** Bannerlator's launch and exit screens over this one (a start from Bannerlator's library; BannerlatorHost). */
    private var blScreen: BannerlatorHost.GameScreen? = null

    private fun blCall(what: String, call: (BannerlatorHost.GameScreen) -> Unit) {
        val screen = blScreen ?: return
        try {
            call(screen)
        } catch (e: Throwable) {
            android.util.Log.w("Machlator", "Bannerlator screen ($what)", e)
        }
    }

    /**
     * The game's start waits for the screen. This screen lies on its side and the launcher usually stands upright, so
     * the system turns the picture as this screen comes up; the store's sign-in and the runtime's start (threads on
     * every core) began at that very moment and the turn stuttered (user, 2026-12-10: give the start a pause). The
     * start's thread waits here until the system says its animation of this screen coming up is over
     * ([onEnterAnimationComplete], which covers the turn) and a moment more; a system that never says so is not waited
     * for longer than [SCREEN_SETTLE_TIMEOUT_MS]. Until then the loading picture does not move either.
     */
    private val screenSettled = java.util.concurrent.CountDownLatch(1)
    private var screenSettledBy = "nothing: the wait ran out"

    private fun settleScreen(by: String) {
        if (screenSettled.count == 0L) return
        screenSettledBy = by
        if (::loadingView.isInitialized) loadingView.still = false
        if (launched) {
            perfHandler.removeCallbacks(perfUpdater)
            perfHandler.postDelayed(perfUpdater, 250L)
        }
        screenSettled.countDown()
    }

    override fun onEnterAnimationComplete() {
        super.onEnterAnimationComplete()
        perfHandler.postDelayed({ settleScreen("the system's animation ended") }, SCREEN_SETTLE_MS)
    }

    /** The start stood upright (onCreate): the screen turns on its side when the game presents its first frame. */
    private var turnWhenReady = false
    /** That turn is under way: the loading picture stays, unmoving, until the screen lies on its side. */
    private var turning = false

    private fun beginTurn() {
        turnWhenReady = false
        turning = true
        loadingView.still = true
        requestedOrientation = android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
        // A system that does not turn the screen (it may ignore the request on some devices) is not waited for.
        perfHandler.postDelayed({ endTurn("no turn within $TURN_TIMEOUT_MS ms") }, TURN_TIMEOUT_MS)
    }

    private fun endTurn(how: String) {
        if (!turning) return
        turning = false
        if (quitting) return  // the closing picture stays, the controls stay away
        if (!gameReturned) MachlatorJni.nativeLogLine("Start screen: stood upright while loading, turned on its side at the game's first frame ($how)")
        showGameUi()
        loadingView.finish()
        blCall("first frame") { it.firstFrame() }
        reportGameState(loading = false)
    }

    /** The on-screen controls and the HUD, held back while the screen stood upright (onCreate). */
    private fun showGameUi() {
        if (quitting) return
        if (controlsView.visibility != View.VISIBLE) {
            controlsView.visibility = View.VISIBLE
            controlsView.wake()
        }
        hud.held = false
    }

    override fun onConfigurationChanged(newConfig: android.content.res.Configuration) {
        super.onConfigurationChanged(newConfig)
        if (newConfig.orientation != android.content.res.Configuration.ORIENTATION_LANDSCAPE) return
        if (turning) {
            // The new shape arrives when the system starts its animation of the turn: the picture goes after it.
            perfHandler.postDelayed({ endTurn("turned") }, TURN_SETTLE_MS)
        } else if (turnWhenReady) {
            // The player turned the phone while the game loads: the loading goes on, on its side from here on (no
            // way back upright), with the controls and the HUD as in a start from a launcher on its side.
            turnWhenReady = false
            requestedOrientation = android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
            perfHandler.postDelayed({ if (!isDestroyed) showGameUi() }, TURN_SETTLE_MS)
            if (launched && !gameReturned) MachlatorJni.nativeLogLine("Start screen: the player turned the phone on its side while the game loads")
        }
    }

    /** The start screen shows the store's sign-in (before the runtime starts): its progress is not the runtime's. */
    @Volatile private var storeSigningIn = false
    /** "Start without Steam" pressed while the Steam host signs in. */
    @Volatile private var steamSkipped = false
    private val startupProgress = IntArray(4)  // stage, done, total, compile heat level
    private var startupSinceMs = 0L
    private var gfxApplied = false

    /**
     * Android Game Mode (2026-12-04): the app declares itself a game with a game mode config (res/xml/game_mode_config.xml:
     * performance and battery modes, no system downscaling or fps override), so the system's game dashboard and the
     * vendor's game tools (OPPO / OnePlus Game Space, Xiaomi Game Turbo...) can apply their performance profile to it
     * by package, as they do for known games. The mode itself is the player's choice in that dashboard: an app cannot
     * set it. Here it is logged, and the start-up phase is reported as loading (GameState, Android 13+), which some
     * firmwares use to raise CPU clocks while a game loads.
     */
    private var gameModeLogged = false
    private fun reportGameState(loading: Boolean) {
        try {
            val gm = getSystemService(android.app.GameManager::class.java) ?: return
            if (!gameModeLogged) {
                gameModeLogged = true
                val mode = when (val m = gm.gameMode) {
                    android.app.GameManager.GAME_MODE_UNSUPPORTED -> "UNSUPPORTED (the system has no game mode for this app)"
                    android.app.GameManager.GAME_MODE_STANDARD -> "STANDARD"
                    android.app.GameManager.GAME_MODE_PERFORMANCE -> "PERFORMANCE"
                    android.app.GameManager.GAME_MODE_BATTERY -> "BATTERY"
                    4 -> "CUSTOM"  // GAME_MODE_CUSTOM, Android 14
                    else -> "mode $m"
                }
                MachlatorJni.nativeLogLine("Android game mode: $mode (chosen by the player in the system's game dashboard / " +
                    "the vendor's game space; this app declares performance and battery modes)")
            }
            if (android.os.Build.VERSION.SDK_INT >= 33) {
                val mode = if (loading) android.app.GameState.MODE_NONE else android.app.GameState.MODE_GAMEPLAY_UNINTERRUPTIBLE
                gm.setGameState(android.app.GameState(loading, mode))
            }
        } catch (e: Exception) {
            MachlatorJni.nativeLogLine("Android game mode: not available ($e)")
        }
    }

    /** The loading screen of the start-up phase; gone for good once the game has presented a frame. */
    private fun updateStartupNote(frames: Long) {
        if (quitting || loadingView.visibility != View.VISIBLE || loadingView.alpha < 1f) return
        // The store's sign-in has the screen (and its own clock) until it is done.
        if (storeSigningIn) return
        if (frames > 0) {
            // A start that stood upright: the screen turns on its side first, under this picture (beginTurn).
            if (turnWhenReady) {
                beginTurn()
                return
            }
            if (turning) return
            loadingView.finish()
            blCall("first frame") { it.firstFrame() }
            reportGameState(loading = false)
            return
        }
        if (startupSinceMs == 0L) {
            startupSinceMs = SystemClock.elapsedRealtime()
            reportGameState(loading = true)
        }
        val secs = (SystemClock.elapsedRealtime() - startupSinceMs) / 1000
        MachlatorJni.nativeGetStartupProgress(startupProgress)
        val (stage, done, total) = startupProgress
        blCall("progress") {
            val what = when (stage) {
                1 -> "Preparing shaders"
                2, 6 -> "Compiling pipelines"
                5 -> "Preparing effects"
                3 -> "Loading the game"
                4 -> "The game is starting"
                else -> "Starting"
            }
            val counted = (stage == 1 || stage == 2 || stage == 5 || stage == 6) && total > 0
            it.progress(stage, if (counted) "$what · ${done * 100L / total} % · $done / $total" else "$what · $secs s")
        }
        loadingView.set(stage, done, total, secs, startupProgress[3],
            skip = if (psoWarmupOnly) null else ({ MachlatorJni.nativeSkipStartupCompiling() }))
    }

    /**
     * HDR output (0.1.110 test, Control on the owner's phone: the HDR10 swapchain was made and its window dataspace
     * confirmed, yet turning HDR on in the game changed nothing visible). Android composes an HDR10 layer at the
     * display's current HDR/SDR ratio: without a request from the app the system may keep it at 1 (the PQ picture is
     * tone-mapped into the SDR range). While the game's swapchain is HDR10 the window asks for HDR
     * (Window.colorMode = COLOR_MODE_HDR); it goes back to the default when the game turns HDR off. The ratio the system
     * gives (Display.getHdrSdrRatio, API 34) goes into the log at the switch, 2 s later and on every change.
     */
    private var hdrWindow = false
    private var hdrRatioLogs = 0
    private var hdrRatioListener: java.util.function.Consumer<android.view.Display>? = null

    private fun hdrRatioText(): String {
        if (Build.VERSION.SDK_INT < 34) return "HDR/SDR ratio: not reported before Android 14"
        val d = display ?: return "HDR/SDR ratio: no display"
        return if (d.isHdrSdrRatioAvailable) String.format(Locale.US, "HDR/SDR ratio %.2f", d.hdrSdrRatio)
        else "HDR/SDR ratio: not available on this display"
    }

    private fun updateHdrWindowMode() {
        val on = MachlatorJni.nativeIsHdrOutput()
        if (on == hdrWindow) return
        hdrWindow = on
        window.colorMode = if (on) ActivityInfo.COLOR_MODE_HDR else ActivityInfo.COLOR_MODE_DEFAULT
        MachlatorJni.nativeLogLine("HDR window: game swapchain ${if (on) "HDR10" else "SDR"} -> window color mode " +
            "${if (on) "HDR" else "default"} (now ${window.colorMode}); ${hdrRatioText()}")
        perfHandler.postDelayed({
            MachlatorJni.nativeLogLine("HDR window 2 s after the switch (${if (hdrWindow) "HDR" else "SDR"}): ${hdrRatioText()}")
        }, 2000L)
        if (Build.VERSION.SDK_INT >= 34 && hdrRatioListener == null) {
            val d = display
            if (d != null && d.isHdrSdrRatioAvailable) {
                val l = java.util.function.Consumer<android.view.Display> { disp ->
                    if (hdrRatioLogs < 20) {
                        hdrRatioLogs++
                        MachlatorJni.nativeLogLine(String.format(Locale.US,
                            "HDR window: display HDR/SDR ratio changed to %.2f (game HDR %s)", disp.hdrSdrRatio,
                            if (hdrWindow) "on" else "off"))
                    }
                }
                d.registerHdrSdrRatioChangedListener(mainExecutor, l)
                hdrRatioListener = l
            }
        }
    }

    // FSR 3.1 frame generation that cannot work (FsrFgHint): told once per new reason, as a long toast, so the player
    // knows to turn on the game's MetalFX upscaler (or to send the log). The same reason again only after a minute.
    private var fsrHint = FsrFgHint.NONE
    private var fsrHintShownCode = FsrFgHint.NONE
    private var fsrHintShownMs = 0L

    private fun checkFsrFgHint() {
        val code = MachlatorJni.nativeGetFsrFgHint()
        val prev = fsrHint
        fsrHint = code
        if (code == prev) return  // told already while this reason lasts
        val text = FsrFgHint.text(code) ?: return
        val now = SystemClock.elapsedRealtime()
        // A reason that comes and goes is told again only after a minute.
        if (code == fsrHintShownCode && now - fsrHintShownMs < 60_000L) return
        fsrHintShownCode = code
        fsrHintShownMs = now
        Toast.makeText(this, text, Toast.LENGTH_LONG).show()
    }

    /**
     * The first MetalFX upscaler pass ever seen in this game: from now on it counts as a game that runs MetalFX (kept for
     * its later starts). What was held back until then follows at once: the choice of FSR 3.1 / SGSR 2 takes the place of
     * FSR 1 / SGSR 1, and a saved FSR 3.1 frame generation takes over from LSFG.
     */
    private fun checkMetalFxRun() {
        if (mfxRan || psoWarmupOnly) return
        MachlatorJni.nativeGetMtlfxState(mtlfxState)
        if (mtlfxState[0] == 0) return
        mfxRan = true
        GameLibrary.current?.let { MetalFxProbe.noteRun(GameLibrary.dataDir(this, it.id)) }
        MachlatorJni.nativeLogLine("MetalFX: the game ran its upscaler for the first time (${MtlfxUpscaler.label(mtlfxState[1])}, " +
            "${mtlfxState[2]}x${mtlfxState[3]} -> ${mtlfxState[4]}x${mtlfxState[5]}): FSR 3.1 / SGSR 2 and FSR 3.1 frame " +
            "generation are offered from now on")
        overlayFacts.mfxUpscaler = true
        applySpatialUpscaler()
        MachlatorJni.nativeSetFrameGenEngine(LiveSettings.effectiveFgEngine(live.fgEngine, mfxRan))
        settingsPanel.factsChanged()
    }

    private val perfUpdater = object : Runnable {
        override fun run() {
            if (!launched) return
            MachlatorJni.nativeGetPerfStats(perfStats)
            val fpsX10 = perfStats[0]
            val frames = perfStats[1]
            val fpsStr = "${fpsX10 / 10}.${fpsX10 % 10}"
            // Average frame time over the same window the FPS is measured on.
            val msStr = if (fpsX10 > 0) String.format(Locale.US, tr("%.1f ms", "%.1f мс", "%.1f мс"), 10_000.0 / fpsX10) else tr("— ms", "— мс", "— мс")
            // Frames added by frame generation, per second, over a window of at least a second.
            val nowMs = SystemClock.elapsedRealtime()
            if (nowMs - fgWindowMs >= 1000L) {
                fgRate = if (fgWindowMs != 0L) (perfStats[4] - fgWindowFrames) * 1000.0 / (nowMs - fgWindowMs) else 0.0
                fgWindowFrames = perfStats[4]
                fgWindowMs = nowMs
            }
            if (tick % 4 == 0) {
                checkMetalFxRun()
                checkFsrFgHint()
            }
            // LSFG stands in for FSR 3.1 while the game gives no motion vectors (fsrHint 1).
            val fgName = if (LiveSettings.effectiveFgEngine(live.fgEngine, mfxRan) == LiveSettings.FG_ENGINE_FSR &&
                fsrHint != FsrFgHint.NO_VECTORS_LSFG) "FSR" else "LSFG"
            val fgStr = if (fgRate > 0.5) String.format(Locale.US, tr("%.1f with $fgName", "%.1f с $fgName", "%.1f с $fgName"), fpsX10 / 10.0 + fgRate) else ""
            val mode = hudMode
            // Temperatures (every 2 s) also when the HUD is off: their thermal-status log line keeps working.
            // The sensors and /proc are read on a thread of their own (up to 0.3.7 here: hundreds of small files on the
            // thread that draws the controls and takes the touches).
            if (tick % 8 == 0) onSensorThread { updateTemps() }
            // Frame count and draws per second are in the log ("Present frame" lines), not on screen.
            if (mode != LiveSettings.HUD_OFF) hud.setFps(fpsStr, msStr, fgStr)
            showShaderStubs(perfStats[5])
            updateStartupNote(frames)
            updatePreferredDisplayMode()
            checkDisplayRate()
            updateHdrWindowMode()
            // The saved presets of the game's graphics groups go in once the game can take them (its config system
            // exists and it draws); the runtime keeps them if the game applies its own settings later.
            if (!gfxApplied && frames > 0 && tick % 4 == 0) gfxApplied = GameGraphics.applyAll(live, intent.getStringExtra(EXTRA_PROFILE_ID) ?: "")
            // The load line keeps its counters current even while hidden (its rates are differences).
            if (tick % 4 == 0) {
                val gpuBusyNs = perfStats[3]
                val gpuQueueNs = perfStats[6]
                onSensorThread { updateLoadLine(gpuBusyNs, gpuQueueNs) }
            }
            if (tick % 2 == 0 && hud.showsPipelines) updatePipelineRows()
            if (tick % 2 == 0) updateFsr4Row(mode >= LiveSettings.HUD_FULL)
            if (tick % 4 == 0 && mode >= LiveSettings.HUD_FULL) updateNetRow()
            tick++
            if (mode == LiveSettings.HUD_FULL_LOG) showRecentLog()
            perfHandler.postDelayed(this, 250L)
        }
    }

    /**
     * The display's current refresh rate (Display.refreshRate: the rate this app's frames are shown at, frame rate
     * overrides included) to the runtime when it changed. Read every HUD tick (250 ms), so a switch reaches frame
     * pacing within a quarter of a second.
     */
    private fun checkDisplayRate() {
        val hz = display?.refreshRate ?: return
        if (hz < 24f || hz > 480f) return
        if (kotlin.math.abs(hz - sentDisplayHz) < 0.5f) return
        sentDisplayHz = hz
        MachlatorJni.nativeSetDisplayRate(hz)
    }

    /** The screen's HDR capabilities for the runtime log (evidence for HDR output; the game still sees SDR). */
    @Suppress("DEPRECATION")  // supportedHdrTypes: the replacement (Display.Mode.supportedHdrTypes) needs API 34
    private fun sendDisplayHdr() {
        val caps = try { display?.hdrCapabilities } catch (_: Throwable) { null }
        var types = 0
        caps?.supportedHdrTypes?.forEach { t -> if (t in 1..4) types = types or (1 shl (t - 1)) }
        MachlatorJni.nativeSetDisplayHdr(types, caps?.desiredMaxLuminance ?: 0f,
            caps?.desiredMaxAverageLuminance ?: 0f, caps?.desiredMinLuminance ?: 0f)
    }

    /**
     * While the game runs, the display stays at its fastest mode at the current resolution (120 / 144 / 165 Hz ...
     * whatever the panel has), asked for twice:
     *  - the window's preferredDisplayModeId (the mode itself), and
     *  - a frame-rate vote on the game's surface (Surface.setFrameRate, FIXED_SOURCE, change always). The vote replaces
     *    the system's guess of the content's frame rate: without it adaptive-refresh panels follow the game's fps down
     *    and up (friend's log 2026-12-02, Motorola edge 70 max: 241 switches between 120 / 60 / 30 / 24 Hz in 17 min,
     *    30 Hz with a 30 fps limit, 24 Hz when the game fell to 24 fps), and every switch is a frame shown late or
     *    twice. A frame that misses a 30 Hz refresh waits 33 ms; at 120 Hz it waits 8 ms.
     * Frame generation needs the fast mode anyway (log 235340: FSR 3 FG at 60 Hz = 30 real frames). Both are
     * requests: the system's own limits win (the player's refresh-rate setting, battery saver, heat), and the rate the
     * display really runs at reaches frame pacing through checkDisplayRate. Not on the PSO compile screen.
     */
    private fun updatePreferredDisplayMode() {
        if (psoWarmupOnly || gameReturned) return
        val d = display ?: return
        val cur = d.mode
        val sameSize = d.supportedModes.filter {
            it.physicalWidth == cur.physicalWidth && it.physicalHeight == cur.physicalHeight
        }
        val fastest = sameSize.maxByOrNull { it.refreshRate } ?: return
        if (fastest.modeId != requestedModeId) {
            requestedModeId = fastest.modeId
            val lp = window.attributes
            lp.preferredDisplayModeId = fastest.modeId
            window.attributes = lp
            val rates = sameSize.map { String.format(Locale.US, "%.0f", it.refreshRate) }.distinct().joinToString(" / ")
            MachlatorJni.nativeLogLine(
                String.format(
                    Locale.US,
                    "Display mode: the game runs at the fastest mode %d (%.0f Hz, %dx%d; modes at this size: %s Hz; " +
                        "now %.0f Hz), the game's surface votes for the same rate - the system may keep a lower rate " +
                        "(refresh-rate setting, battery saver, heat)",
                    fastest.modeId, fastest.refreshRate, cur.physicalWidth, cur.physicalHeight, rates, d.refreshRate,
                ),
            )
        }
        voteSurfaceFrameRate(fastest.refreshRate)
    }

    /** Frame-rate vote of the game's surface (see updatePreferredDisplayMode); again for every new surface. */
    private fun voteSurfaceFrameRate(hz: Float) {
        if (!::surfaceView.isInitialized) return
        val surface = surfaceView.holder.surface
        if (!surface.isValid) return
        if (surface === votedSurface && hz == votedSurfaceHz) return
        try {
            surface.setFrameRate(hz, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE, Surface.CHANGE_FRAME_RATE_ALWAYS)
            votedSurface = surface
            votedSurfaceHz = hz
        } catch (e: Exception) {
            votedSurface = surface  // no retry every tick
            votedSurfaceHz = hz
            MachlatorJni.nativeLogLine("Display mode: the surface's frame-rate vote failed: $e")
        }
    }

    /**
     * Full-HUD "Pipelines" rows, every 0.5 s. Busy: what is being built (graphics / compute), how many the game stands
     * still for right now (its draws and dispatches), what is queued (first what a left-out draw has asked for), done
     * (from the driver's cache / compiled, AIR->SPIR-V translations), waits and left-out draws over the last 5 s, and the
     * last compile with its time.
     * Quiet: one short row, "Pipelines: idle, N built". Both say so when background compiling is switched off: the game then
     * stands still for every new pipeline.
     */
    private fun updatePipelineRows() {
        val s = pipeStats
        val last = MachlatorJni.nativeGetPipelineStats(s)
        pipeHistory.addLast(longArrayOf(s[7], s[8], s[9]))
        while (pipeHistory.size > 11) pipeHistory.removeFirst()  // 10 steps of 0.5 s = 5 s
        val old = pipeHistory.first()
        val waits = s[7] - old[0]
        val waitMs = (s[8] - old[1]) / 1_000_000
        val skips = s[9] - old[2]
        val building = s[0] + s[1]
        val queued = s[2] + s[3]
        val built = s[4] + s[5]
        val noBackground = if (!live.waitsForShaders()) emptyArray<Pair<String, CharSequence>>()
            else arrayOf<Pair<String, CharSequence>>(tr("in the background", "сборка в фоне", "збірка у фоні") to tr("off", "выкл", "вимк"))
        if (building == 0L && queued == 0L && waits == 0L && skips == 0L && s[11] == 0L) {
            hud.pipe.text = hud.line(tr("Pipelines", "Пайплайны", "Пайплайни") to String.format(Locale.US, tr("idle, %d built", "простой, собрано %d",
                "простій, зібрано %d"), built), *noBackground)
            hud.pipe2.visibility = android.view.View.GONE
            return
        }
        hud.pipe.text = hud.line(
            tr("Pipelines: building", "Пайплайны: строятся", "Пайплайни: будуються") to String.format(Locale.US, tr("%d gfx + %d compute", "%d гр. + %d выч.",
                "%d гр. + %d обч."), s[0], s[1]),
            tr("the game waits for", "игра ждёт", "гра чекає") to "${s[11]}",
            tr("queue", "очередь", "черга") to String.format(Locale.US, tr("%d first + %d background", "%d первыми + %d фон", "%d першими + %d фон"), s[2], s[3]),
            tr("done", "готово", "готово") to String.format(Locale.US, tr("%d cached + %d new, %d translated", "%d кэш + %d новых, %d перев.",
                "%d кеш + %d нових, %d перекл."), s[4], s[5], s[6]),
            *noBackground,
        )
        val parts = arrayListOf<Pair<String, CharSequence>>(
            tr("Last 5 s: waits", "За 5 с: ожиданий", "За 5 с: очікувань") to String.format(Locale.US, tr("%d (%d ms)", "%d (%d мс)", "%d (%d мс)"), waits, waitMs),
            tr("skips", "пропусков", "пропусків") to "$skips",
        )
        if (last.isNotEmpty()) parts += tr("last", "последний", "останній") to String.format(Locale.US, tr("%s %.1f ms", "%s %.1f мс", "%s %.1f мс"), last, s[10] / 10.0)
        hud.pipe2.text = hud.line(*parts.toTypedArray())
        hud.pipe2.visibility = android.view.View.VISIBLE
    }

    /**
     * Full-HUD FSR 4 row, every 0.5 s, while FSR 4 is the chosen MetalFX upscaler: "FSR4 <path> <µs> мкс" while the
     * network runs (path dot = OpSDot, plain = unpacked products; "calibrating" while both are measured), or why FSR 3.1
     * runs alone.
     */
    private fun updateFsr4Row(full: Boolean) {
        val fsr4Text = hud.fsr4
        if (!full || live.upscalerInUse() != MtlfxUpscaler.FSR4) {
            fsr4Text.visibility = android.view.View.GONE
            return
        }
        MachlatorJni.nativeGetMtlfxState(mtlfxState)
        val state = mtlfxState[6]
        val us = mtlfxState[7]
        val path = mtlfxState[8] and 15
        val bench = if (mtlfxState[8] and 16 != 0) tr(" (speed test)", " (тест скорости)", " (тест швидкості)") else ""
        val pathName = when (path) {
            1 -> "dot"
            2 -> "plain"
            else -> tr("calibrating", "калибровка", "калібрування")
        }
        fsr4Text.text = when (state) {
            1 -> if (us > 0) "FSR4 $pathName $us " + tr("µs", "мкс", "мкс") + bench else "FSR4 $pathName$bench"
            2 -> "FSR4 → FSR 3.1: " + MachlatorJni.nativeGetFsr4Reason()
            else -> tr("FSR4: waiting for the game's MetalFX upscaler", "FSR4: ждёт апскейлер MetalFX игры", "FSR4: чекає апскейлер MetalFX гри")
        }
        fsr4Text.setTextColor(if (state == 2) Ui.WARN else Ui.MUTED)
        fsr4Text.visibility = android.view.View.VISIBLE
    }

    /**
     * Full-HUD network row of a game from a PC, every second: MB/s received from the PC, the share of block reads the
     * phone's cache answered (over the last second), the cache's fill and errors. Hidden for a game on the phone.
     */
    private fun updateNetRow() {
        val netText = hud.net
        if (!MachlatorJni.nativeGetNetStats(netStats)) {
            netText.visibility = android.view.View.GONE
            return
        }
        val now = android.os.SystemClock.elapsedRealtime()
        val dt = if (netPrevAt == 0L) 0L else now - netPrevAt
        val bytes = netStats[0] - netPrev[0]
        val hits = netStats[1] - netPrev[1]
        val misses = netStats[2] - netPrev[2]
        netPrev = longArrayOf(netStats[0], netStats[1], netStats[2])
        netPrevAt = now
        val mbs = if (dt > 0) bytes / 1e6 / (dt / 1000.0) else 0.0
        val hitPct = if (hits + misses > 0) hits * 100 / (hits + misses) else 100L
        val totalPct = if (netStats[1] + netStats[2] > 0) netStats[1] * 100 / (netStats[1] + netStats[2]) else 100L
        val parts = arrayListOf<Pair<String, CharSequence>>(
            tr("PC", "ПК", "ПК") to String.format(Locale.US, tr("%.1f MB/s", "%.1f МБ/с", "%.1f МБ/с"), mbs),
            tr("from cache", "из кэша", "з кешу") to String.format(Locale.US, tr("%d%% (all %d%%)", "%d%% (всего %d%%)", "%d%% (усього %d%%)"), hitPct, totalPct),
            tr("cache", "кэш", "кеш") to String.format(Locale.US, tr("%.1f / %.1f GB", "%.1f / %.1f ГБ", "%.1f / %.1f ГБ"), netStats[4] / 1e9, netStats[5] / 1e9),
        )
        if (netStats[6] > 0) parts += tr("errors", "ошибок", "помилок") to hud.colored("${netStats[6]}", Ui.WARN)
        netText.text = hud.line(*parts.toTypedArray())
        netText.visibility = android.view.View.VISIBLE
    }

    /** Last runtime log lines into the HUD rows; the newest line is always in the bottom row. */
    private fun showRecentLog() {
        val lines = MachlatorJni.nativeGetRecentLog(LOG_ROWS).split('\n')
        for (i in 0 until LOG_ROWS) {
            val src = i - (LOG_ROWS - lines.size)
            hud.log[i].text = if (src >= 0) lines[src] else ""
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        front = this
        // This screen comes up on the picture the launcher already shows (the same LoadingView): no animation of its
        // coming up, whoever starts it, or that picture is seen appearing a second time over itself.
        if (Build.VERSION.SDK_INT >= 34) overrideActivityTransition(OVERRIDE_TRANSITION_OPEN, 0, 0)
        // Which way the screen stands (the manifest fixes none). The launcher standing upright: the loading picture
        // stays upright, as the launcher's own picture of the start was, and the screen turns on its side only when the
        // game has a frame to show (user, 2026-12-10: turned at the start, in the middle of the heaviest work, it
        // stuttered). The launcher on its side, or a game that already runs: on its side from the start.
        turnWhenReady = !launched &&
            resources.configuration.orientation == android.content.res.Configuration.ORIENTATION_PORTRAIT
        // Upright is not locked: a player who turns the phone while the game loads gets the loading picture on its
        // side at once (user, 2026-12-10), by the phone's sensor alone (SCREEN_ORIENTATION_SENSOR). With
        // SCREEN_ORIENTATION_USER (0.3.7 to 0.3.10) a phone with auto-rotate switched off only offered the system's
        // "rotate" button, one more tap (the user again); the game itself has always turned by the sensor.
        // onConfigurationChanged then keeps the screen on its side.
        requestedOrientation = if (turnWhenReady) android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR
                               else android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
        L10n.load(this)  // the ":game" process: the language the launcher had when the game was started
        // Which game: before any setting is read (live settings and the control layout are filed per game).
        GameLibrary.select(this, intent.getStringExtra(EXTRA_GAME_ID))
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        perfDiag = intent.getBooleanExtra(EXTRA_PERF_DIAG, false)
        abFlags = intent.getIntExtra(EXTRA_AB_FLAGS, 0)
        psoWarmupOnly = intent.getBooleanExtra(EXTRA_PSO_WARMUP_ONLY, false)
        live = LiveSettings.load(this)
        live.debugMode = intent.getBooleanExtra(EXTRA_DEBUG_MODE, false)  // FSR 4 and its speed test are Debug-only
        mfxRan = GameLibrary.current?.let { MetalFxProbe.hasRun(GameLibrary.dataDir(this, it.id)) } == true
        activityManager =getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager

        val root = GameRoot(this).apply {
            setBackgroundColor(Color.BLACK)
        }

        // The game renders at its NSScreen size (runtime DisplayConfig = the launcher's resolution choice). The
        // surface gets exactly that size and the view is fitted (aspect kept) and centered: the system compositor
        // scales it onto the screen with black bars, so the runtime draws straight into the swapchain with no
        // extra copy.
        gameWidth = intent.getIntExtra(EXTRA_RENDER_WIDTH, 1920).coerceIn(160, 7680)
        gameHeight = intent.getIntExtra(EXTRA_RENDER_HEIGHT, 1080).coerceIn(90, 4320)
        // ASPECT_SCREEN: the game gets a screen with the device's own aspect ratio (a phone's 20:9, a tablet's 16:10 or
        // 3:2) instead of 16:9, so its picture fills the whole screen. It is a real view of that shape, not a stretch;
        // the height stays what the launcher chose, the width follows.
        baseGameWidth = gameWidth
        if (!psoWarmupOnly && live.aspectMode != LiveSettings.ASPECT_16_9) setAspectSize(live.aspectMode)
        surfaceView = AspectSurfaceView(this, gameWidth, gameHeight)
        // The surface has the render size: the phone scales it, the game draws straight into it. With FSR 1 / SGSR 1
        // chosen (a game that runs no MetalFX upscaler) it has the screen's own size and the runtime enlarges the frame.
        applySurfaceSize()
        surfaceView.holder.addCallback(this)
        root.addView(
            surfaceView,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT,
                Gravity.CENTER,
            ),
        )

        // The HUD: one small card (GameHud) under the controls, so it never takes a touch. Its place, opacity and size
        // are the player's (applyHudMode).
        hud = GameHud(this)
        hud.setFps("0.0", tr("— ms", "— мс", "— мс"), "")
        hud.load.text = hud.line("CPU" to "—", "GPU" to "—", tr("RAM", "ОЗУ", "ОЗП") to "—")
        hud.pipe.text = hud.line(tr("Pipelines", "Пайплайны", "Пайплайни") to "—")
        val overlay = hud.root
        root.addView(overlay, FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT))
        applyHudMode()

        // What the runtime is busy with until the first frame (LoadingView): without it a long PSO warm-up or the
        // game's own start-up is a black screen that looks like a hang. Under the HUD (the warm-up run shows the log
        // there), over the game's surface.
        // It opens on the store's sign-in when the game has one; the shaders and the game follow.
        loadingView = LoadingView(this, GameLibrary.current?.name ?: "", GameLibrary.current?.let { GameLibrary.iconFile(this, it.id) },
            store = if (storeStepDone) "" else launchStore())
        // Nothing on it moves until the screen has turned and the start begins (settleScreen).
        loadingView.still = screenSettled.count != 0L
        // The sign-in's buttons take touches over the on-screen controls until it is done (finishStoreStep).
        if (!storeStepDone && launchStore().isNotEmpty()) {
            storeSigningIn = true
            loadingView.translationZ = 1000f
        }
        root.addView(
            loadingView,
            root.indexOfChild(overlay),
            FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT),
        )
        // Started from Bannerlator's library: its launch screen over this one until the first frame (BannerlatorHost).
        if (intent.getBooleanExtra(BannerlatorHost.EXTRA_BL_LAUNCH, false)) {
            blScreen = BannerlatorHost.gameScreen
            blCall("attach") {
                it.attach(this, root, intent.getStringExtra(BannerlatorHost.EXTRA_BL_TITLE) ?: GameLibrary.current?.name ?: "",
                    intent.getStringExtra(BannerlatorHost.EXTRA_BL_COVER) ?: "", Runnable { quitGame() })
            }
        }

        // On-screen controls over the whole window: one view that runs the layout chosen for this game (a virtual
        // gamepad, keyboard and mouse, or the player's own; ControlProfiles). Its gear opens the settings panel.
        controls = ControlStore.load(this)
        controlsView = ControlsView(this)
        controlsView.padOutput = padRouter
        controlsView.toGame = { x, y ->
            // The picture is the surface view (centred, its aspect kept): the touch as a fraction of it.
            val w = surfaceView.width.coerceAtLeast(1)
            val h = surfaceView.height.coerceAtLeast(1)
            android.graphics.PointF((x - surfaceView.x) / w, (y - surfaceView.y) / h)
        }
        root.addView(
            controlsView,
            FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT),
        )
        root.addView(
            controlsView.pointerView,
            FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.TOP or Gravity.LEFT),
        )
        gyroAim = GyroAim(this) { yaw, pitch, dt -> controlsView.gyro(yaw, pitch, dt) }
        // A connected keyboard and mouse: the mouse's arrow lies over the controls, under the panel and the editor.
        keyMouse = KeyboardMouse(this, surfaceView, gamePlays = { gameTakesInput() }, runtimeAlive = { launched && !gameReturned },
            onUsed = { keyMouseUsed() }, onSettings = { if (settingsPanel.isShown) settingsPanel.hide() else openSettings() })
        root.onCapturedPointer = { ev -> keyMouse.onCaptured(ev) }
        root.addView(keyMouse.focusHolder, FrameLayout.LayoutParams(1, 1, Gravity.TOP or Gravity.START))
        root.addView(
            keyMouse.arrow,
            FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.TOP or Gravity.LEFT),
        )
        applyPadSettings()
        controlsView.onGearTap = { openSettings() }
        controlsView.onSwitchLayout = { switchLayout() }
        controlsView.onPointerMode = { switchPointerMode() }
        // The keyboard button: the Android keyboard types into the game's focused text field. It opens over the game
        // (ADJUST_NOTHING: the surface keeps its size, the game is not resized or paused).
        textInput = GameTextInput(this)
        root.addView(textInput, FrameLayout.LayoutParams(1, 1, Gravity.TOP or Gravity.START))
        window.setSoftInputMode(android.view.WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING or
            android.view.WindowManager.LayoutParams.SOFT_INPUT_STATE_HIDDEN)
        controlsView.onKeyboardTap = { textInput.toggle() }
        editor = ControlsEditor(this) { finishLayoutEditor() }
        root.addView(
            editor.root,
            FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT),
        )

        // What this run was started with: the overlay offers what can change now and reports the rest as facts that
        // take a restart (OverlayModel).
        overlayFacts = OverlayFacts(
            profileId = intent.getStringExtra(EXTRA_PROFILE_ID) ?: "",
            // LSFG can be switched on in a run that shows the game and got a Lossless.dll from the launcher. (The
            // built-in FSR 3.1 engine needs nothing from the launch: the frame generation card offers it in any run.)
            frameGenLaunched = !psoWarmupOnly && !intent.getStringExtra(EXTRA_LSFG_DLL).isNullOrEmpty(),
            warmupRun = psoWarmupOnly,
            renderWidth = gameWidth,
            renderHeight = gameHeight,
            driver = intent.getStringExtra(EXTRA_VK_DRIVER_LIB) ?: "",
            gameRamMb = intent.getIntExtra(EXTRA_GAME_RAM_MB, 0),
            version = runCatching { packageManager.getPackageInfo(packageName, 0).versionName }.getOrNull() ?: "",
            logPath = intent.getStringExtra(EXTRA_LOG_PATH) ?: "",
            gameName = GameLibrary.current?.name ?: "",
            debugMode = live.debugMode,
            mfxKnown = metalFx != null,
            mfxNamed = metalFx?.upscalerNamed == true,
            mfxUpscaler = mfxRan,
            mfxFrameGen = metalFx?.frameInterpolation == true,
        )
        settingsPanel = GameSettingsPanel(
            this,
            live,
            overlayFacts,
            onAspect = { mode -> applyAspect(mode) },
            controls = { controls },
            onPadChanged = { applyPadSettings() },
            onEditLayout = { startLayoutEditor() },
            onSwitchLayout = { switchLayout() },
            onHudChanged = { applyHudMode() },
            onUpscaler = { applySpatialUpscaler() },
            onExit = { quitGame() },
            onVisibility = { shown ->
                if (!shown) controlsView.wake()
                applyGameFocus()
                keyMouse.update()
            },
            onFrameProbe = { label -> requestFrameProbe(label) },
        )
        // A window of controls the game shows before its picture (a launcher's options, an updater's sign-in): drawn over
        // the game and its controls, under this panel (UiForms).
        root.addView(
            UiForms.host(this) {
                applyGameFocus()
                keyMouse.update()
            },
            FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT),
        )
        root.addView(
            settingsPanel.root,
            FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT),
        )
        (getSystemService(Context.INPUT_SERVICE) as InputManager).registerInputDeviceListener(inputListener, perfHandler)
        refreshControllers(announce = false)

        // A start that stands upright shows the loading picture alone (user, 2026-12-10): the on-screen controls and
        // the HUD are laid out for a screen on its side and come when it has turned (endTurn). The warm-up run never
        // turns and keeps its log card.
        if (turnWhenReady && !psoWarmupOnly) {
            controlsView.visibility = View.INVISIBLE
            hud.held = true
        }

        setContentView(root)
        window.insetsController?.let { ctrl ->
            ctrl.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
            ctrl.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    }

    private lateinit var surfaceView: AspectSurfaceView
    private lateinit var textInput: GameTextInput
    private lateinit var overlayFacts: OverlayFacts
    private var lastSurfaceW = 0
    private var lastSurfaceH = 0

    /** The launcher's 16:9 width for the chosen render height (gameWidth differs in another aspect mode). */
    private var baseGameWidth = 1920

    /** Sets gameWidth for an aspect mode (LiveSettings.ASPECT_*): the height stays, the width follows the ratio. */
    private fun setAspectSize(mode: Int) {
        val b = windowManager.currentWindowMetrics.bounds
        val screen = maxOf(b.width(), b.height()).toDouble() / minOf(b.width(), b.height()).coerceAtLeast(1)
        gameWidth = renderWidth(mode, gameHeight, baseGameWidth, screen)
        android.util.Log.i("MLR_UI", "aspect mode $mode: window ${b.width()}x${b.height()}, the game gets ${gameWidth}x$gameHeight")
    }

    /**
     * The panel's aspect choice while the game runs: the view and the surface take the new shape and the runtime
     * tells the game that its screen changed size (as macOS does on a window resize). A game that does not follow
     * keeps rendering the old size, fitted into the new surface with bars; the setting then applies at the next start.
     */
    private fun applyAspect(mode: Int) {
        setAspectSize(mode)
        surfaceView.setAspect(gameWidth, gameHeight)
        overlayFacts.renderWidth = gameWidth
        applySurfaceSize()
        MachlatorJni.nativeSetDisplaySize(gameWidth, gameHeight)
    }

    /** The spatial upscaler that runs: the player's choice, for a game that runs no MetalFX upscaler of its own. */
    private fun spatialUpscalerInUse(): Int = if (psoWarmupOnly || mfxRan) LiveSettings.SPATIAL_OFF else live.spatialUpscaler

    /**
     * The size of the surface's buffers: the render size (the phone's compositor scales it), or with FSR 1 / SGSR 1 the
     * screen's own pixels at the game's aspect ratio, so the runtime enlarges the frame with the upscaler. The game's
     * screen stays the render size either way. No enlargement when the render size already fills the screen.
     */
    private fun surfaceSize(): Pair<Int, Int> {
        if (spatialUpscalerInUse() == LiveSettings.SPATIAL_OFF) return gameWidth to gameHeight
        val b = windowManager.currentWindowMetrics.bounds
        val sw = maxOf(b.width(), b.height())
        val sh = minOf(b.width(), b.height())
        var w = sw
        var h = (sw.toLong() * gameHeight / gameWidth.coerceAtLeast(1)).toInt()
        if (h > sh) {
            h = sh
            w = (sh.toLong() * gameWidth / gameHeight.coerceAtLeast(1)).toInt()
        }
        w = w and 1.inv()
        h = h and 1.inv()
        return if (w <= gameWidth || h <= gameHeight) gameWidth to gameHeight else w to h
    }

    /** Gives the surface the size [surfaceSize] says (a change rebuilds the swapchain: surfaceChanged). */
    private fun applySurfaceSize() {
        val (w, h) = surfaceSize()
        surfaceView.holder.setFixedSize(w, h)
    }

    /** The overlay changed the spatial upscaler or its sharpness: the runtime and the surface follow at once. */
    private fun applySpatialUpscaler() {
        MachlatorJni.nativeSetPresentUpscaler(spatialUpscalerInUse(), live.spatialSharpness)
        applySurfaceSize()
    }

    /**
     * Shaders the runtime runs as empty stubs because GPU faults were blamed on them (shader_cache/v<N>/gpu_faults.txt).
     * The picture is then incomplete -- in 0.1.176-0.1.189 the volumetric fog was such a stub on Turnip for hours
     * without anyone noticing -- so it is shown in every HUD mode, and once as a toast for a hidden HUD.
     */
    private fun showShaderStubs(count: Long) {
        if (count <= 0L) return
        // Shown with the HUD off too.
        hud.warn(tr("Shaders stubbed after GPU faults: $count — the picture is incomplete (reset: launcher → Game graphics)", "Шейдеров-заглушек после сбоев GPU: $count — картинка неполная (сброс: лаунчер → Графика игры)",
            "Шейдерів-заглушок після збоїв GPU: $count — картинка неповна (скидання: лаунчер → Графіка гри)"))
        if (!stubToastShown) {
            stubToastShown = true
            Toast.makeText(this, tr("Shaders disabled after GPU faults: $count — the picture is incomplete. Reset: " +
                "launcher → \"Game graphics\".", "Отключено шейдеров после сбоев GPU: $count — картинка неполная. " +
                "Сброс: лаунчер → «Графика игры».",
                    "Вимкнено шейдерів після збоїв GPU: $count — картинка неповна. Скидання: лаунчер → «Графіка гри»."), Toast.LENGTH_LONG).show()
        }
    }

    /**
     * The HUD card by the player's settings: rows by mode (off / compact: fps and frame time / detailed: + load,
     * temperatures, pipelines; the shader warm-up run adds the last log lines), its place, opacity and size. With the
     * HUD off the card stays only for the stub-shader warning (showShaderStubs) and the app's own messages: a run with
     * shaders stubbed after GPU faults is never shown without saying so.
     */
    private fun applyHudMode() {
        // The warm-up run shows the log: its card is wide and stays at the top left.
        if (psoWarmupOnly) hud.apply(hudMode, GameHud.POS_TOP_LEFT, 100, 100)
        else hud.apply(hudMode, live.hudPos, live.hudOpacity, live.hudScale, live.hudPipelines)
    }

    private lateinit var gyroAim: GyroAim

    private fun applyPadSettings() {
        // The layout chosen in the panel; whatever the previous one held is released by the view.
        if (controlsView.profile !== controls.selected) controlsView.profile = controls.selected
        controlsView.active = true
        controlsView.lookSens = live.lookSens
        controlsView.pointerMouse = live.pointerMouse
        controlsView.pointerSpeed = live.pointerSpeed
        // A real controller replaces the on-screen controls, and so do a real keyboard and mouse while they are used; only
        // the gear stays, and it always fades out then.
        val outOfSight = physicalConnected || keyMouseInUse
        controlsView.controlsEnabled = live.padEnabled && !outOfSight
        val hideMs = live.padAutoHideSec * 1000L
        controlsView.autoHideMs = if (outOfSight && hideMs == 0L) 3000L else hideMs
        keyMouse.speed = live.mouseSpeed
        keyMouse.padSpeed = live.padMouseSpeed
        keyMouse.padMap = live.padMap
        padRouter.mode = live.padMode
        MachlatorJni.nativeSetControllerPresent(live.padMode != PadMode.MOUSE &&
            (physicalConnected || controlsView.controlsEnabled && !controlsView.engine.isKbm))
        controlsView.baseAlpha = live.padOpacity / 100f
        controlsView.scale = live.padScale / 100f
        controlsView.hapticLevel = live.padHaptics
        controlsView.setGyro(live.gyroMode, live.gyroSens, live.gyroInvertX, live.gyroInvertY)
        applyGyro()
    }

    /** The gyroscope is listened to only while aiming with it is on, the game is in front and no real controller plays. */
    private fun applyGyro() {
        if (!::gyroAim.isInitialized) return
        val on = live.gyroMode != ControlsEngine.GYRO_OFF && live.padEnabled && !physicalConnected && resumed && !psoWarmupOnly
        if (on) gyroAim.start() else gyroAim.stop()
    }

    private var resumed = false

    /** The "next layout" button of the on-screen controls: the game's next layout comes on screen and is remembered. */
    private fun switchLayout() {
        if (controls.profiles.size < 2) {
            Toast.makeText(this, tr("This game has one layout: add another in the settings", "У игры одна раскладка: добавьте вторую в настройках",
                "У гри одна розкладка: додайте другу в налаштуваннях"), Toast.LENGTH_SHORT).show()
            return
        }
        val p = controls.selectNext()
        ControlStore.save(this, controls)
        applyPadSettings()
        Toast.makeText(this, tr("Layout: ${p.name}", "Раскладка: ${p.name}", "Розкладка: ${p.name}"), Toast.LENGTH_SHORT).show()
    }

    /** The touch / mouse button of the on-screen controls: what a finger does while the game's cursor is free. */
    private fun switchPointerMode() {
        live.pointerMouse = !live.pointerMouse
        live.save(this)
        applyPadSettings()
        Toast.makeText(this, if (live.pointerMouse) tr("Mouse: the finger steers the pointer", "Мышь: палец ведёт стрелку", "Миша: палець веде стрілку")
            else tr("Touch: the cursor is under the finger", "Тач: курсор под пальцем", "Тач: курсор під пальцем"), Toast.LENGTH_SHORT).show()
    }

    private fun openSettings() {
        // Not over a start that still stands upright (a controller's button): the panel is made for a screen on its side.
        // Nor once the game is on its way out.
        if (turnWhenReady || turning || quitting) return
        if (::editor.isInitialized && editor.isShown) finishLayoutEditor()
        // Whatever was held on the controls is released: the panel takes the touches from here on.
        controlsView.reset()
        settingsPanel.show()
    }

    /** Layout editor for the layout on screen: the controls stop reaching the game until Done. */
    private fun startLayoutEditor() {
        settingsPanel.hide()
        // Edit the full set even when a physical controller hid the buttons.
        controlsView.controlsEnabled = true
        controlsView.editing = true
        editor.show(controlsView, controls)
        keyMouse.update()
    }

    private fun finishLayoutEditor() {
        if (!editor.isShown) return
        editor.hide()
        controlsView.editing = false
        ControlStore.save(this, controls)
        applyPadSettings()
        keyMouse.update()
    }

    // ---- a real keyboard and mouse (USB / Bluetooth) ----

    private lateinit var keyMouse: KeyboardMouse
    /** They play: the on-screen controls are out of sight until a finger touches the screen. */
    private var keyMouseInUse = false
    private var keyMouseAnnounced = false
    private var lastFingerMs = 0L

    /** The game is on screen with nothing of ours over it: keys and the mouse are the game's. */
    private fun gameTakesInput(): Boolean = launched && !gameReturned && resumed && !quitting && !psoWarmupOnly &&
        hasWindowFocus() && loadingView.visibility != View.VISIBLE && !UiForms.isShown &&
        ::settingsPanel.isInitialized && !settingsPanel.isShown && !editor.isShown

    /**
     * A key was pressed in the game or the mouse used. Not the mere presence of a device hides the controls: some phones
     * list a keyboard or a mouse nobody has connected. And not while the screen is being touched: a player with a keyboard
     * and no mouse turns the camera with a finger.
     */
    private fun keyMouseUsed() {
        if (!keyMouseAnnounced) {
            keyMouseAnnounced = true
            Toast.makeText(this, tr("Keyboard and mouse play in the game. Settings: Ctrl + Alt + M",
                "Клавиатура и мышь работают в игре. Настройки: Ctrl + Alt + M",
                "Клавіатура й миша працюють у грі. Налаштування: Ctrl + Alt + M"), Toast.LENGTH_LONG).show()
        }
        if (keyMouseInUse || controlsView.engine.pointerCount > 0 ||
            SystemClock.uptimeMillis() - lastFingerMs < FINGER_RESTS_MS) return
        keyMouseInUse = true
        applyPadSettings()
    }

    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        if (::keyMouse.isInitialized && !quitting) {
            if (keyMouse.onPointer(ev)) return true
            if (gameTakesInput()) {
                lastFingerMs = SystemClock.uptimeMillis()
                if (ev.actionMasked == MotionEvent.ACTION_DOWN) {
                    keyMouse.fingerUsed(steers = controlsView.controlsEnabled && controlsView.engine.isKbm)
                    if (keyMouseInUse) {
                        keyMouseInUse = false
                        applyPadSettings()
                    }
                }
            }
        }
        return super.dispatchTouchEvent(ev)
    }

    /** A dialog, the notification shade or another window took the keys, or gave them back. */
    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (::keyMouse.isInitialized) keyMouse.update()
    }

    // ---- controllers: the one on the screen and real ones (USB / Bluetooth) ----

    /** A controller for the game, or a mouse and keys for a game that does not read controllers (PadMode). */
    private val padRouter = PadRouter(
        game = { buttons, lx, ly, rx, ry, lt, rt -> MachlatorJni.nativeSetGamepadState(buttons, lx, ly, rx, ry, lt, rt) },
        mouse = { buttons, lx, ly, rx, ry, lt, rt ->
            if (::keyMouse.isInitialized) {
                if (buttons != 0 || lt > 0.4f || rt > 0.4f || maxOf(abs(lx), abs(ly), abs(rx), abs(ry)) > 0.4f) announcePadMouse()
                keyMouse.pad(buttons, lx, ly, rx, ry, lt, rt)
            }
        },
        onChange = { asMouse -> if (!asMouse && ::keyMouse.isInitialized) keyMouse.padGone() },
        gameReads = { MachlatorJni.nativeGameReadsControllers() })
    private var padMouseAnnounced = false

    /** Once a run: the controller is a mouse and keys here, and which of its buttons clicks. */
    private fun announcePadMouse() {
        if (padMouseAnnounced || !gameTakesInput()) return
        padMouseAnnounced = true
        val click = live.padMap.buttonOf(ControlAction.mouse(0))?.let { PadButtons.name(it) }
        val how = if (click == null) tr("The gamepad works as a mouse and keys.", "Геймпад работает как мышь и клавиши.",
            "Геймпад працює як миша й клавіші.")
        else tr("The gamepad works as a mouse and keys, $click is the left mouse button.",
            "Геймпад работает как мышь и клавиши, $click — левая кнопка мыши.",
            "Геймпад працює як миша й клавіші, $click — ліва кнопка миші.")
        val where = if (intent.getStringExtra(EXTRA_PROFILE_ID) == OverlayModel.PROFILE_POE && !live.ownGamepad)
            tr("The game's own gamepad controls: settings, Profile", "Управление с геймпада от самой игры: настройки, «Профиль»",
                "Керування з геймпада від самої гри: налаштування, «Профіль»")
        else tr("To change it: settings, Controls", "Изменить: настройки, «Управление»", "Змінити: налаштування, «Керування»")
        Toast.makeText(this, how + "\n" + where, Toast.LENGTH_LONG).show()
    }

    private val physicalPad = PhysicalGamepad(onModeButton = {
        if (settingsPanel.isShown) settingsPanel.hide() else openSettings()
    }, out = padRouter)
    private var physicalConnected = false
    private var physicalNames: List<String> = emptyList()
    private var lastControllerReport = ""

    private val inputListener = object : InputManager.InputDeviceListener {
        override fun onInputDeviceAdded(deviceId: Int) = refreshControllers(announce = true)
        override fun onInputDeviceRemoved(deviceId: Int) = refreshControllers(announce = true)
        override fun onInputDeviceChanged(deviceId: Int) = refreshControllers(announce = false)
    }

    /** Looks at the connected input devices; hides / restores the on-screen controller when a real one comes or goes. */
    private fun refreshControllers(announce: Boolean) {
        val report = PhysicalGamepad.report()
        if (report != lastControllerReport) {
            lastControllerReport = report
            MachlatorJni.nativeLogLine(report)
        }
        Rumble.devicesChanged()
        keyMouse.devicesChanged()
        val names = PhysicalGamepad.connected()
        val now = names.isNotEmpty()
        val changed = now != physicalConnected || names != physicalNames
        physicalNames = names
        if (now != physicalConnected) {
            physicalConnected = now
            // What the departed source was holding must not stay pressed in the game.
            if (now) {
                controlsView.reset()
            } else {
                physicalPad.reset()
            }
            keyMouse.padGone()
            applyPadSettings()
        }
        if (announce && changed) {
            Toast.makeText(
                this,
                if (now) tr("Controller: ${names.joinToString()} — touch controls hidden", "Контроллер: ${names.joinToString()} — сенсорное управление скрыто",
                    "Контролер: ${names.joinToString()} — сенсорне керування сховано")
                else tr("Controller disconnected — touch controls are back", "Контроллер отключён — сенсорное управление возвращено",
                    "Контролер від'єднано — сенсорне керування повернуто"),
                Toast.LENGTH_SHORT,
            ).show()
        }
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        // The game is on its way out (showClosing): no key or controller button reaches it or the panel any more. The
        // system's own keys (volume; Back, which handleBack ignores by then) go their usual way.
        if (quitting) return if (event.isSystem) super.dispatchKeyEvent(event) else true
        // Escape on a keyboard closes the panel or the layout editor, as Back does.
        if (event.keyCode == KeyEvent.KEYCODE_ESCAPE && (settingsPanel.isShown || editor.isShown)) {
            if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) handleBack()
            return true
        }
        // A form of the game's is on screen (UiForms): a keyboard and a controller work its fields and buttons the Android
        // way (A presses, the D-pad moves between them). A key the game had down is still let go there; the controller's
        // mode button still opens the panel.
        if (UiForms.isShown && event.keyCode != KeyEvent.KEYCODE_BUTTON_MODE) {
            if (event.action == KeyEvent.ACTION_UP && keyMouse.onKey(event)) return true
            return super.dispatchKeyEvent(event)
        }
        if (keyMouse.onKey(event)) return true
        if (physicalPad.onKey(event)) return true
        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(ev: MotionEvent): Boolean {
        if (quitting) return true
        if (UiForms.isShown) return super.dispatchGenericMotionEvent(ev)  // the form's (Android moves the focus with a stick)
        if (physicalPad.onMotion(ev)) return true
        if (keyMouse.onPointer(ev)) return true
        return super.dispatchGenericMotionEvent(ev)
    }

    override fun onDestroy() {
        (getSystemService(Context.INPUT_SERVICE) as InputManager).unregisterInputDeviceListener(inputListener)
        if (Build.VERSION.SDK_INT >= 34) hdrRatioListener?.let { l -> runCatching { display?.unregisterHdrSdrRatioChangedListener(l) } }
        // The HUD updater re-posts itself every 250 ms and holds this Activity: it stops with the window (a recreated
        // window starts its own in surfaceCreated). The process-exit timers stay: they are posted when the game ends.
        perfHandler.removeCallbacks(perfUpdater)
        if (::keyMouse.isInitialized) keyMouse.stop()
        sensorThread.quitSafely()
        if (front === this) front = null
        super.onDestroy()
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        // A new layer behind the same Surface object: its frame-rate vote is set again on the next HUD tick.
        votedSurface = null
        if (launched) {
            // Back from the background (possibly in a recreated activity): hand the new surface to the running game.
            MachlatorJni.nativeSurfaceAvailable(holder.surface)
            perfHandler.removeCallbacks(perfUpdater)
            perfHandler.postDelayed(perfUpdater, 250L)
            return
        }
        launched = true

        // The chosen render size, not the surface frame: the runtime hands it to the game as its screen size.
        val width = gameWidth
        val height = gameHeight

        val gameRoot = intent.getStringExtra(EXTRA_GAME_ROOT) ?: "/sdcard/cyport-android/game"
        val profileId = intent.getStringExtra(EXTRA_PROFILE_ID) ?: ""
        val appBundle = intent.getStringExtra(EXTRA_APP_BUNDLE) ?: ""
        val exePath = intent.getStringExtra(EXTRA_EXE_PATH) ?: ""
        val dataDir = intent.getStringExtra(EXTRA_DATA_DIR)
            ?: GameLibrary.dataDir(this, GameLibrary.current?.id ?: "unknown").absolutePath
        val logPath = intent.getStringExtra(EXTRA_LOG_PATH) ?: ""
        val alarmSec = intent.getIntExtra(EXTRA_ALARM_SEC, 0)
        val debugLog = intent.getBooleanExtra(EXTRA_DEBUG_LOG, false)
        val shaderDebug = intent.getBooleanExtra(EXTRA_SHADER_DEBUG, false)
        val psoWarmupOnly = this.psoWarmupOnly
        val vkDriverDir = intent.getStringExtra(EXTRA_VK_DRIVER_DIR) ?: ""
        val vkDriverLib = intent.getStringExtra(EXTRA_VK_DRIVER_LIB) ?: ""
        val tuDebug = intent.getStringExtra(EXTRA_TU_DEBUG) ?: ""
        val tuAutotune = intent.getStringExtra(EXTRA_TU_AUTOTUNE) ?: ""
        val ir3Debug = intent.getStringExtra(EXTRA_IR3_DEBUG) ?: ""
        val gpuTurbo = intent.getIntExtra(EXTRA_GPU_TURBO, LiveSettings.TURBO_OFF)
        val gpuBreadcrumbs = !psoWarmupOnly && intent.getBooleanExtra(EXTRA_GPU_BREADCRUMBS, false)
        val lsfgDll = if (psoWarmupOnly) "" else intent.getStringExtra(EXTRA_LSFG_DLL) ?: ""
        val displayHz = (display?.refreshRate ?: 60f).let { if (it >= 24f && it <= 480f) it else 60f }
        sentDisplayHz = displayHz  // the start value goes through nativeRunGame; changes through checkDisplayRate
        MachlatorJni.nativeSetFpsLimit(if (psoWarmupOnly) 0 else live.fpsLimit)
        // The fastest mode the game's window asks for (updatePreferredDisplayMode), not what the launcher's screen ran at.
        val panelHz = display?.let { d ->
            d.supportedModes.filter { it.physicalWidth == d.mode.physicalWidth && it.physicalHeight == d.mode.physicalHeight }
                .maxOfOrNull { it.refreshRate }
        } ?: displayHz
        MachlatorJni.nativeSetGameScreenRate(live.toldScreenHz(panelHz))
        MachlatorJni.nativeSetThermalGuard(!psoWarmupOnly && live.thermalGuard)
        MachlatorJni.nativeSetCompileMode(live.compileMode)
        MachlatorJni.nativeSetLowLatency(!psoWarmupOnly && live.lowLatency)
        // Not in the PSO warm-up: it compiles everything itself, on its own threads.
        MachlatorJni.nativeSetPipelinesNoWait(!psoWarmupOnly && !live.waitsForShaders())
        MachlatorJni.nativeSetPresentUnlocked(!psoWarmupOnly && live.unlockRefresh)
        MachlatorJni.nativeSetGameFg(live.gameFgEngine)
        // The engine of frame generation at present, before the run: with the built-in FSR 3.1 chosen the swapchain is
        // made with the two extra images its generated frames need (LSFG gets them through its DLL).
        MachlatorJni.nativeSetFrameGenEngine(if (psoWarmupOnly) LiveSettings.FG_ENGINE_LSFG else LiveSettings.effectiveFgEngine(live.fgEngine, mfxRan))
        MachlatorJni.nativeSetFsrUiFix(!psoWarmupOnly && live.fsrUiHudless, !psoWarmupOnly && live.fsrUiShader)
        // FSR 4 and its speed test apply only in debug mode (outside it a saved FSR 4 runs as FSR 3.1).
        MachlatorJni.nativeSetMtlfxUpscaler(live.upscalerInUse())
        // The spatial upscaler (a game that runs no MetalFX upscaler): the surface already has the screen's size for it.
        MachlatorJni.nativeSetPresentUpscaler(spatialUpscalerInUse(), live.spatialSharpness)
        // FSR 4's network: the installed package (read and checked by the runtime now: MLR_FSR4 lines) and the speed test.
        MachlatorJni.nativeSetFsr4(Components.fsr4Package(this).takeIf { it.isFile }?.absolutePath ?: "", live.fsr4BenchmarkInUse())
        MachlatorJni.nativeSetAdpf(if (psoWarmupOnly) LiveSettings.ADPF_OFF else live.adpf)
        // Before the game reads hw.memsize: how much memory it is told the machine has (its pools scale with it).
        MachlatorJni.nativeSetReportedMemoryMb(intent.getIntExtra(EXTRA_GAME_RAM_MB, 0))
        MachlatorJni.nativeSetDiscordStub(intent.getBooleanExtra(EXTRA_DISCORD_STUB, true))
        MachlatorJni.nativeSetSteamDrmFree(intent.getBooleanExtra(EXTRA_STEAM_DRM_FREE, false))
        MachlatorJni.nativeSetHdrOutput(!psoWarmupOnly && live.hdrOutput)
        MachlatorJni.nativeSetGameGamepad(!psoWarmupOnly && live.ownGamepad)
        // Unreal games: the console variables of this game's settings (Nanite off), put in its saved Engine.ini at start.
        MachlatorJni.nativeSetUeCvars(LiveSettings.ueCvars(live))
        MachlatorJni.nativeSetMacAddress(intent.getStringExtra(EXTRA_MAC_ADDRESS) ?: "")
        MachlatorJni.nativeSetIndexedDrawSplit(intent.getIntExtra(EXTRA_SPLIT_DRAWS, MachlatorJni.SPLIT_DRAWS_AUTO))
        // The game's HTTP(S) and certificate checks (NSURLConnection, SecTrust: online services such as Epic's) go to
        // Android's network stack (HostNet). The PSO warm-up runs no game code that would use it.
        MachlatorJni.nativeSetHostNet(!psoWarmupOnly)
        sendDisplayHdr()
        // Core restriction before the game's threads exist: they inherit it from this thread. The CPU count the game is
        // told is the number of cores left (runtime: device::usable_cpu_count).
        if (live.cpuMask != 0L) MachlatorJni.nativeSetCpuAffinity(live.effectiveCpuMask())
        // The phone's SoC by name for the log and for the CPU name the game reads (one table: SocNames.kt).
        MachlatorJni.nativeSetSocName(SocNames.brand())
        // The game's controller rumble (CoreHaptics): the real controller's motors, else the phone's vibrator.
        Rumble.attach(this)
        if (!psoWarmupOnly) MachlatorJni.attachUrlOpener(this)
        if (!psoWarmupOnly) UiForms.attach()
        // A game that quits and starts another app of its own (The Long Dark's WINTERMUTE build): the launcher starts it.
        if (!psoWarmupOnly) {
            Relaunch.runningDataDir = dataDir
            MachlatorJni.attachRelauncher(this)
        }
        // The HUD's updater (it finds the temperature sensors on its first runs, on this thread) starts with the game's
        // start, after the screen's turn (settleScreen), not in the middle of it.
        if (screenSettled.count == 0L) perfHandler.postDelayed(perfUpdater, 250L)
        // Keeps the game process from being reclaimed first when another app comes to the front.
        if (!psoWarmupOnly) GameKeepAliveService.start(this, GameLibrary.current)
        // The start waits for the screen's turn (screenSettled), but not for a system that never reports its end.
        perfHandler.postDelayed({ settleScreen("no word from the system in $SCREEN_SETTLE_TIMEOUT_MS ms") }, SCREEN_SETTLE_TIMEOUT_MS)

        Thread({
            val heldSince = SystemClock.elapsedRealtime()
            runCatching { screenSettled.await(SCREEN_SETTLE_TIMEOUT_MS + 1000L, java.util.concurrent.TimeUnit.MILLISECONDS) }
            android.util.Log.i("MLR_START", "the start waited ${SystemClock.elapsedRealtime() - heldSince} ms for the screen ($screenSettledBy)")
            // A game started through a launch script (launcher.sh / Launch.sh): what the library read from it, as data.
            GameLibrary.current?.takeIf { it.launchArgs.isNotEmpty() || it.launchEnv.isNotEmpty() || it.launchCwd.isNotEmpty() }?.let {
                if (!psoWarmupOnly) MachlatorJni.nativeSetLaunchScript(it.launchArgs.toTypedArray(), it.launchEnv.toTypedArray(), it.launchCwd)
            }
            // Started by another app of the game as it quit: the arguments it gave (a store's sign-in may replace them).
            intent.getStringArrayExtra(EXTRA_GAME_ARGS)?.takeIf { it.isNotEmpty() && !psoWarmupOnly }?.let { MachlatorJni.nativeSetStoreArgs(it) }
            // 1. The store's sign-in, on the start screen (user, 2026-12-10), before anything is compiled: a game
            // installed from Epic starts the way Epic's launcher starts it, signed in with a fresh one-time code; a game
            // started with Steam waits for the Steam host. The player may start without it, or close.
            if (!psoWarmupOnly && !storeSignIn(appBundle, logPath)) {
                GameKeepAliveService.stop(this)
                runOnUiThread { finish(); Process.killProcess(Process.myPid()) }
                return@Thread
            }
            // 2. The shaders and pipelines, then 3. the game: both inside nativeRunGame (runtime start-up stages).
            // A game from a PC (runtime/vfs): the runtime mirrors its folder and fetches the files from that PC.
            val netGame = GameLibrary.current?.takeIf { it.isNet }
            if (netGame != null) {
                val h = NetHosts.find(this, netGame.netHost)
                val ok = h != null && MachlatorJni.nativeSetNetGame(h.addr, h.port, h.clientId, h.keyHex, netGame.netRoot,
                    netGame.netBase, GameLibrary.gameDir(this, netGame.id).absolutePath, NetHosts.cacheLimitMb(this).toLong())
                if (!ok) {
                    GameKeepAliveService.stop(this)
                    runOnUiThread {
                        hud.say(tr("The PC of this game is not paired any more.",
                            "ПК этой игры больше не сопряжён.",
                            "ПК цієї гри більше не спарено."))
                        perfHandler.postDelayed({ finish(); Process.killProcess(Process.myPid()) }, 3000L)
                    }
                    return@Thread
                }
            }
            val code = MachlatorJni.nativeRunGame(
                holder.surface,
                width,
                height,
                gameRoot,
                dataDir,
                logPath,
                alarmSec,
                debugLog,
                shaderDebug,
                psoWarmupOnly,
                vkDriverDir,
                vkDriverLib,
                tuDebug,
                gpuTurbo,
                live.startupBuild,
                perfDiag,
                tuAutotune,
                ir3Debug,
                lsfgDll,
                live.frameGen,
                live.fgFlow,
                live.fgPerformance,
                displayHz,
                abFlags,
                gpuBreadcrumbs,
                profileId,
                appBundle,
                exePath,
                GameLibrary.current?.bundleId ?: "",
            )
            // The runtime is gone once nativeRunGame returned (it saved the pipeline cache and flushed the log
            // itself): nothing native may be called from here on.
            gameReturned = true
            runOnUiThread {
                if (psoWarmupOnly) {
                    // Leave the summary (last log lines) on screen for a moment.
                    launched = false
                    showRecentLog()
                    hud.say(if (code == 0) tr("PSO compilation finished", "Компиляция PSO завершена", "Компіляцію PSO завершено") else tr("PSO compilation: error ($code)", "Компиляция PSO: ошибка ($code)",
                        "Компіляція PSO: помилка ($code)"))
                    perfHandler.postDelayed({
                        finish()
                        Process.killProcess(Process.myPid())
                    }, 4000L)
                } else {
                    hud.say(tr("Exited with code $code — the log is saved.", "Завершено с кодом: $code — лог сохранён.",
                        "Завершено з кодом: $code — лог збережено."))
                    // The game's main() returned after it asked for another app: the launcher starts that one.
                    if (logPath.isNotEmpty()) Relaunch.handOver(this, java.io.File(java.io.File(logPath).parentFile, Relaunch.FILE_NAME))
                    GameKeepAliveService.stop(this)
                    finish()
                    Process.killProcess(Process.myPid())
                }
            }
        }, "MachlatorGame").start()
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        // A size change of the surface the game already draws into (widescreen switched in the panel): the
        // runtime rebuilds its swapchain at the new size. The first call after a (re)creation only records the size.
        if (launched && lastSurfaceW != 0 && (width != lastSurfaceW || height != lastSurfaceH)) {
            MachlatorJni.nativeSurfaceResized(width, height)
        }
        lastSurfaceW = width
        lastSurfaceH = height
    }

    override fun onPause() {
        super.onPause()
        // Fingers lifted while backgrounded never deliver ACTION_UP: release everything in the game.
        if (::controlsView.isInitialized) controlsView.reset()
        // A layout being edited is kept even if the app is closed from the background.
        if (::editor.isInitialized && editor.isShown) ControlStore.save(this, controls)
        if (launched) physicalPad.reset()
        resumed = false
        if (::keyMouse.isInitialized) keyMouse.update()
        applyGameFocus()
        applyGyro()
    }

    override fun onResume() {
        super.onResume()
        resumed = true
        applyGameFocus()
        applyGyro()
    }

    // What the game was last told about its focus (null: nothing yet).
    private var focusSent: Boolean? = null

    /**
     * Tells the game whether its window has the focus (the runtime sends it the AppKit "became key" / "resigned key"
     * events): it has while this activity is in front, unless the overlay is open and the player chose to pause the
     * game while it is (LiveSettings.overlay.pauseOnOpen). A game that pauses by itself without the focus then
     * pauses behind the panel, exactly as it does when the app goes to the background.
     */
    private fun applyGameFocus() {
        if (!launched) return
        val paused = ::settingsPanel.isInitialized && settingsPanel.isShown && live.overlay.pauseOnOpen && !psoWarmupOnly
        val focused = resumed && !paused
        if (focusSent == focused) return
        focusSent = focused
        MachlatorJni.nativeSetAppFocused(focused)
    }

    // Memory pressure (docs/runtime-audit.md V1): the GPU allocator frees its empty blocks. The call only wakes the
    // runtime's allocator thread, so it is safe on the UI thread.
    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        if (launched) MachlatorJni.nativeTrimMemory(level)
    }

    // Android lets no thread touch the surface once this returns: the runtime releases its swapchain inside the call
    // (waits for the GPU to go idle, a frame at most; docs/runtime-audit.md V1).
    override fun surfaceDestroyed(holder: SurfaceHolder) {
        if (launched && !gameReturned) MachlatorJni.nativeSurfaceLost()
    }

    /** The store this start signs in to first, as the start screen names it; "" = none (the warm-up run never does). */
    private fun launchStore(): String {
        if (psoWarmupOnly) return ""
        if (intent.getIntExtra(EXTRA_STEAM_APP_ID, 0) > 0) return "Steam"
        val bundle = intent.getStringExtra(EXTRA_APP_BUNDLE) ?: ""
        if (bundle.isNotEmpty() && runCatching { EpicStore.installedFor(this, bundle) }.getOrNull() != null) return "Epic Games"
        return ""
    }

    private enum class StoreAnswer { RETRY, WITHOUT, CLOSE }

    /**
     * A choice on the start screen (from the game thread): the buttons of [choices], the first one the main one. Waits
     * for the tap; CLOSE when the window goes away meanwhile. Until 2026-12-09 the Epic dialog's wait never ended when
     * the dialog did not come up or the window closed under it: here the window is checked twice a second.
     */
    private fun askOnStartScreen(stage: String, detail: String, hint: String, choices: List<Pair<String, StoreAnswer>>): StoreAnswer {
        val answer = java.util.concurrent.LinkedBlockingQueue<StoreAnswer>()
        var shownOn: GameActivity? = null
        while (true) {
            // The system may take the screen away and make it anew (the app in the background): the question goes on
            // the new one. Only a screen the player closed is an answer.
            val a = front
            if (a != null && a !== shownOn) {
                shownOn = a
                a.runOnUiThread {
                    if (a.isFinishing) { answer.offer(StoreAnswer.CLOSE); return@runOnUiThread }
                    if (!a.isDestroyed) a.loadingView.signIn(stage, detail, hint, choices.map { (label, c) -> label to { answer.offer(c); Unit } })
                }
            }
            answer.poll(500, java.util.concurrent.TimeUnit.MILLISECONDS)?.let { return it }
            if (front == null && (shownOn ?: this).isFinishing) return StoreAnswer.CLOSE
        }
    }

    private fun showSignIn(stage: String, detail: String, hint: String = "", choices: List<Pair<String, () -> Unit>> = emptyList()) =
        runOnUiThread { front?.let { if (!it.isDestroyed) it.loadingView.signIn(stage, detail, hint, choices) } }

    /** The store's step is over: the start screen goes on to the shaders, the runtime's own stages take over. */
    private fun finishStoreStep() = runOnUiThread {
        storeStepDone = true
        storeSigningIn = false
        val a = front ?: return@runOnUiThread
        a.storeSigningIn = false
        if (a.isDestroyed || a.quitting) return@runOnUiThread
        a.loadingView.translationZ = 0f
        a.loadingView.signedIn()
    }

    /**
     * Step 1 of a start (user, 2026-12-10: on the start screen, before the pipelines are compiled; up to then on the
     * game's page in the launcher): the store's sign-in, on this (game) thread before the runtime starts. False: the
     * player chose to close. A game without a store: nothing to do, true.
     */
    private fun storeSignIn(appBundle: String, logPath: String): Boolean {
        val ok = when {
            intent.getIntExtra(EXTRA_STEAM_APP_ID, 0) > 0 -> steamSignIn(intent.getIntExtra(EXTRA_STEAM_APP_ID, 0), logPath)
            appBundle.isNotEmpty() -> epicSignIn(appBundle)
            else -> true
        }
        if (ok) finishStoreStep()
        return ok
    }

    /**
     * For a game the Epic store installed: asks Epic for a one-time sign-in code and hands the runtime the arguments
     * Epic's launcher gives. Without the network, or when Epic refuses, the player is told so on the start screen and
     * chooses: try again, start signed out (the game itself decides what it allows) or close. Nothing is faked.
     */
    private fun epicSignIn(appBundle: String): Boolean {
        val inst = EpicStore.installedFor(this, appBundle) ?: return true
        val title = LoadingView.signInTitle("Epic Games")
        while (true) {
            showSignIn(title, tr("Asking Epic for a one-time sign-in code…", "Запрашиваю у Epic одноразовый код входа…",
                "Запитую в Epic одноразовий код входу…"))
            val why = try {
                MachlatorJni.nativeSetStoreArgs(EpicStore.launchArguments(this, inst).toTypedArray())
                return true
            } catch (e: Throwable) {
                StoreLog.i("MLR_EPIC", "launch: ${inst.appName}: no sign-in code: $e")
                e.message ?: e.toString()
            }
            when (askOnStartScreen(tr("Could not sign in to Epic Games", "Не удалось войти в Epic Games", "Не вдалося увійти в Epic Games"), why,
                tr("The game starts signed in to the account: that needs the network and a valid sign-in in the Stores tab. " +
                    "Signed out, a game that needs the network will not let you in.",
                    "Игра запускается со входом в аккаунт: нужны сеть и действующий вход на вкладке «Магазины». Без входа " +
                        "игра, которой нужна сеть, дальше не пустит.",
                    "Гра запускається зі входом в обліковий запис: потрібні мережа і чинний вхід на вкладці «Магазини». " +
                    "Без входу гра, якій потрібна мережа, далі не пустить."),
                listOf(tr("Try again", "Повторить", "Повторити") to StoreAnswer.RETRY, tr("Start signed out", "Запустить без входа", "Запустити без входу") to StoreAnswer.WITHOUT,
                    tr("Close", "Закрыть", "Закрити") to StoreAnswer.CLOSE))) {
                StoreAnswer.RETRY -> continue
                StoreAnswer.WITHOUT -> return true
                StoreAnswer.CLOSE -> return false
            }
        }
    }

    /**
     * "Steam" mode: the Steam host (process ":steam", Valve's client signed in with the launcher's Steam session) gets
     * ready first; the game's own libsteam_api is then given Valve's client (steam_bridge.cpp), which reaches the host on
     * loopback. While it signs in, "Start without Steam" ends the wait; when it cannot sign in, the player chooses: try
     * again, start offline or close. Whether the account owns the game is Steam's answer alone.
     */
    private fun steamSignIn(app: Int, logPath: String): Boolean {
        val title = LoadingView.signInTitle("Steam")
        val hint = tr("The Steam account of the Stores tab. Achievements, friends and online play work through it.",
            "Аккаунт Steam со вкладки «Магазины». Через него работают достижения, друзья и сетевая игра.",
            "Обліковий запис Steam із вкладки «Магазини». Через нього працюють досягнення, друзі та мережева гра.")
        val offlineHint = tr("Without Steam the game starts offline: no achievements, friends or online play.",
            "Без Steam игра запустится офлайн: без достижений, друзей и сетевой игры.",
            "Без Steam гра запуститься офлайн: без досягнень, друзів і мережевої гри.")
        // The host's log next to the game's: machlator_<time>.log -> steam_host_<time>.log.
        val hostLog = File(logPath).takeIf { logPath.isNotEmpty() }?.let { File(it.parentFile, it.name.replace("machlator_", "steam_host_")).path }
        val t0 = SystemClock.elapsedRealtime()
        // A host that runs but has lost its sign-in. Seen 2026-12-13 (The Long Dark): the launcher's own Steam session
        // had taken the host's place ten minutes earlier (SteamSession.loginId), Valve's client did not sign in again
        // by itself, and the wait below ran its whole minute before "Try again" started the host anew. No game uses
        // the host at this point (this is the game's process, before the runtime starts): it is started anew at once.
        if (SteamHost.alive(this) && SteamHost.status(this)["state"] == "reconnecting") {
            startNote("Steam: the host runs but has lost its sign-in (state reconnecting): started anew")
            SteamHost.stop(this)
            val until = SystemClock.elapsedRealtime() + 5000
            while (SteamHost.alive(this) && SystemClock.elapsedRealtime() < until) Thread.sleep(200)
        }
        while (true) {
            steamSkipped = false
            val cannot = SteamHost.start(this, app, hostLog)
            val failed = cannot ?: run {
                showSignIn(title, tr("Starting the Steam client…", "Запуск клиента Steam…", "Запуск клієнта Steam…"), hint,
                    listOf(tr("Start without Steam", "Запустить без Steam", "Запустити без Steam") to { steamSkipped = true }))
                SteamHost.waitReady(applicationContext, 60_000, { steamSkipped }) { stage ->
                    val s = (SystemClock.elapsedRealtime() - t0) / 1000
                    runOnUiThread { front?.takeIf { it.storeSigningIn && !it.isDestroyed }?.loadingView?.signInDetail(tr("$stage · $s s", "$stage · $s с", "$stage · $s с")) }
                }
            }
            if (steamSkipped) {
                startNote("Steam: skipped on the start screen after ${(SystemClock.elapsedRealtime() - t0) / 1000} s " +
                    "(host state ${SteamHost.status(this)["state"] ?: "none"}), the game starts offline")
                return true
            }
            if (failed == null) {
                val lib = SteamRuntime.libDir(this)?.absolutePath
                if (lib != null) {
                    setSteamEnv(lib, app)
                    val held = SteamHost.holdForGame(this) {
                        MachlatorJni.nativeLogLine("Steam host process is gone while the game runs: Valve's client in the game ends the game on this")
                    }
                    startNote(if (held) "Steam host held at the game's own priority"
                        else "Steam host could not be held at the game's priority: the system may end it when memory runs short")
                    startNote("Steam: signed in in ${(SystemClock.elapsedRealtime() - t0) / 1000} s, the game starts with Steam")
                    return true
                }
            }
            val why = failed ?: tr("The Steam client is not downloaded.", "Клиент Steam не скачан.", "Клієнт Steam не завантажено.")
            val st = SteamHost.status(this)
            startNote("Steam: not signed in after ${(SystemClock.elapsedRealtime() - t0) / 1000} s: host " +
                "${if (SteamHost.alive(this)) "running" else "not running"}, state ${st["state"] ?: "none"}" +
                "${st["detail"]?.let { " ($it)" } ?: ""}; shown to the player: $why")
            // "Try again" only where it can help: not for a missing client or a missing sign-in (the launcher's job).
            val choices = buildList {
                if (cannot == null) add(tr("Try again", "Повторить", "Повторити") to StoreAnswer.RETRY)
                add(tr("Start without Steam", "Запустить без Steam", "Запустити без Steam") to StoreAnswer.WITHOUT)
                add(tr("Close", "Закрыть", "Закрити") to StoreAnswer.CLOSE)
            }
            when (askOnStartScreen(tr("Could not sign in to Steam", "Не удалось войти в Steam", "Не вдалося увійти в Steam"), why, offlineHint, choices)) {
                StoreAnswer.RETRY -> {
                    // A host that failed may still be on its way out: it goes first, the next start is a fresh one.
                    SteamHost.stop(this)
                    val until = SystemClock.elapsedRealtime() + 5000
                    while (SteamHost.alive(this) && SystemClock.elapsedRealtime() < until) Thread.sleep(200)
                }
                StoreAnswer.WITHOUT -> return true
                StoreAnswer.CLOSE -> return false
            }
        }
    }

    /** What the runtime needs to give the game Valve's client; set before the runtime starts. */
    private fun setSteamEnv(lib: String, appId: Int) {
        val app = appId.toString()
        runCatching {
            android.system.Os.setenv("MACHLATOR_STEAM_LIBDIR", lib, true)
            android.system.Os.setenv("SteamAppId", app, true)
            android.system.Os.setenv("SteamGameId", app, true)
            android.system.Os.setenv("Steam3Master", SteamHost.MASTER, true)
            android.system.Os.setenv("SteamClientService", SteamHost.SERVICE, true)
            android.system.Os.setenv("STEAM_SSL_CERT_FILE", File(SteamRuntime.root(this), "home/cacert.pem").path, true)
            // The add-ons the launcher installed with this game: Valve's client on the phone installed nothing and
            // says "not installed" for each (steam_bridge.cpp; The Long Dark offered to download WINTERMUTE).
            val addOns = SteamStore.installedAddOnIds(this, appId)
            android.system.Os.setenv("MACHLATOR_STEAM_DLC", addOns.joinToString(","), true)
            startNote("Steam: add-ons of app $appId the launcher installed: ${addOns.joinToString().ifEmpty { "none" }}")
        }.onFailure { android.util.Log.w("MLR_STEAM", "steam env: $it") }
    }

    private var lastBackMs = 0L

    /**
     * Debug: asks the runtime for an on-demand frame probe (metal_runtime_frame_probe.inl): it watches
     * <log folder>/machlator_probe, probes the next frame, writes "PROBE ..." lines to the log and the sampled texels to
     * machlator_probe_f<frame>_<label>.txt next to it, then deletes the command file. The log folder is the folder of
     * this run's log file.
     */
    private fun requestFrameProbe(label: String): Boolean {
        val logPath = intent.getStringExtra(EXTRA_LOG_PATH) ?: ""
        val dir = File(logPath).parentFile ?: return false
        // 0.2.27: asked of the runtime directly. The command file is watched only with the Debug tab's diagnostics on,
        // so up to 0.2.26 the button did nothing in a run without them.
        try {
            return MachlatorJni.nativeRequestFrameProbe(label, dir.absolutePath)
        } catch (_: UnsatisfiedLinkError) {
        }
        return runCatching { File(dir, "machlator_probe").writeText(label + "\n"); true }.getOrDefault(false)
    }

    private var quitting = false


    /**
     * Ends the game process. The runtime first writes the pipeline cache (if it gained entries) and the tail of the
     * log; before 0.1.96 the process was killed at once and both were lost. Since 0.3.8 the game is asked to end first,
     * as by Cmd+Q on a Mac, so that it can save: it has [QUIT_GAME_MS] for that (a game that ends by itself returns from
     * nativeRunGame, which closes this screen). A timer ends the process anyway if the native side does not come back.
     */
    private fun quitGame() {
        if (quitting) return
        quitting = true
        // For the launcher: a start asked for in the next seconds waits for this process instead of being refused.
        GameClosing.mark(this)
        showClosing()
        perfHandler.postDelayed({ Process.killProcess(Process.myPid()) }, QUIT_GAME_MS + 6000L)
        Thread({
            try {
                if (launched && !gameReturned && !psoWarmupOnly) {
                    MachlatorJni.nativeRequestQuit()
                    val until = SystemClock.elapsedRealtime() + QUIT_GAME_MS
                    while (!gameReturned && SystemClock.elapsedRealtime() < until && MachlatorJni.nativeQuitState() != 2) Thread.sleep(50)
                    // Told that it ends, the game returns from its main() on its own when its loop was AppKit's.
                    val grace = SystemClock.elapsedRealtime() + 1000L
                    while (!gameReturned && MachlatorJni.nativeQuitState() == 2 && SystemClock.elapsedRealtime() < grace) Thread.sleep(50)
                }
                if (launched && !gameReturned) MachlatorJni.nativeShutdown()
            } catch (_: Throwable) {
            }
            GameKeepAliveService.stop(this)
            runOnUiThread {
                finish()
                Process.killProcess(Process.myPid())
            }
        }, "MachlatorQuit").start()
    }

    /**
     * The way out has begun: the closing picture over everything (LoadingView.closing), and nothing under it left to
     * touch. Up to 0.3.49 the game went on being shown for up to twelve seconds with the panel open: "Exit" could be
     * pressed again, settings changed and the controls used while the runtime was already shutting down (user,
     * 2026-12-13). The panel and the editor close (the editor saves its layout), whatever the controls held is released,
     * the keyboard goes; keys and controller buttons are swallowed from here on (dispatchKeyEvent).
     */
    private fun showClosing() {
        blCall("closing") { it.closing() }
        if (::editor.isInitialized && editor.isShown) finishLayoutEditor()
        if (::settingsPanel.isInitialized && settingsPanel.isShown) settingsPanel.hide()
        if (::textInput.isInitialized) runCatching { textInput.hide() }
        // Releasing what was held tells the game so: only while its runtime is still there.
        val alive = launched && !gameReturned
        if (::controlsView.isInitialized) {
            if (alive) controlsView.reset()
            controlsView.visibility = View.INVISIBLE
        }
        if (alive) physicalPad.reset()
        if (::keyMouse.isInitialized) keyMouse.update()
        if (::gyroAim.isInitialized) gyroAim.stop()
        hud.held = true
        if (!::loadingView.isInitialized) return
        loadingView.translationZ = 2000f
        loadingView.bringToFront()
        loadingView.closing(
            if (psoWarmupOnly) tr("Saving what was compiled…", "Сохраняю скомпилированное…", "Зберігаю скомпільоване…")
            else tr("Saving the shader cache and the log…", "Сохраняю кэш шейдеров и лог…", "Зберігаю кеш шейдерів і лог…"),
            if (psoWarmupOnly) "" else tr("The game gets a few seconds to save and end by itself.",
                "Игре даётся несколько секунд, чтобы сохраниться и завершиться самой.",
                "Грі дається кілька секунд, щоб зберегтися й завершитися самій."))
    }

    /**
     * Back closes the settings panel when it is open; otherwise it exits the game, and only when pressed twice within
     * 2 s (a stray edge swipe must not kill it).
     */
    private fun handleBack() {
        if (quitting) return
        if (::editor.isInitialized && editor.isShown) {
            finishLayoutEditor()
            return
        }
        if (::settingsPanel.isInitialized && settingsPanel.isShown) {
            settingsPanel.hide()
            return
        }
        val now = SystemClock.elapsedRealtime()
        if (now - lastBackMs < 2000L) {
            quitGame()
            return
        }
        lastBackMs = now
        Toast.makeText(this, tr("Press Back again to quit the game", "Нажмите «Назад» ещё раз, чтобы выйти из игры",
            "Натисніть «Назад» ще раз, щоб вийти з гри"), Toast.LENGTH_SHORT).show()
    }

    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        handleBack()
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent?): Boolean {
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            handleBack()
            return true
        }
        return super.onKeyDown(keyCode, event)
    }
}
