package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.Settings
import android.text.Editable
import android.text.TextWatcher
import android.view.Gravity
import android.view.View
import android.view.WindowInsets
import android.widget.Button
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.Switch
import android.widget.TextView
import android.widget.Toast
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * Launcher. Five tabs:
 *   GAME     — start, picture (render size, widescreen, FPS limit), shader cache;
 *   GRAPHICS — Vulkan driver, GPU Turbo, frame generation (LSFG), a note on the in-game graphics presets;
 *   SYSTEM   — file access, game folder (its logs/ subfolder holds the logs) and the game file check, in-game HUD /
 *              on-screen controller, about;
 *   DEBUG    — everything that exists for diagnosing a run (time-limited run, debug logs, Turnip / ir3 flags), behind
 *              one switch: off = the game starts as if none of it was set;
 *   LOGS     — the last log.
 * The interface is English by default; the EN / RU switch in the top bar changes it (L10n) and rebuilds the activity.
 */
class MainActivity : Activity() {
    companion object {
        private const val REQ_MANAGE_STORAGE = 1001
        private const val REQ_EXPORT_LOG = 1003
        private const val REQ_EXPORT_LAYOUT = 1004
        private const val REQ_IMPORT_LAYOUT = 1005
        private const val REQ_PICK_FSR4 = 1006
        // "_v2": the tab order changed in 0.1.98 (an old index would open another page).
        private const val KEY_UI_TAB = "ui_tab_v2"
        /** The executable "Start" opens in a bundle with several (absolute path); absent = ask. */
        private const val KEY_LAUNCH_TARGET = "launch_target"
        private const val KEY_STEAM_MODE = "steam_mode"
        /** The player set "Start with Steam" themselves; until then it follows the default (on for a Steam install). */
        private const val KEY_STEAM_MODE_CHOSEN = "steam_mode_chosen"
        private const val KEY_DEBUG_CLEANUP_1208 = "debug_cleanup_20261208"  // once: every debugging switch off

        /** GameLibrary id of the game this screen is for; without it the game opened last. */
        const val EXTRA_GAME_ID = "game_id"
        /** Set by the library's Play button after its confirmation: the page starts the game once it is built. */
        const val EXTRA_AUTOSTART = "autostart"

        private val TABS: List<Pair<Icon, String>>
            get() = listOf(Icon.PLAY to tr("Game", "Игра", "Гра"), Icon.DISPLAY to tr("Graphics", "Графика", "Графіка"),
                Icon.CHIP to tr("System", "Система", "Система"), Icon.BUG to tr("Debug", "Отладка", "Налагодження"), Icon.LOG to tr("Logs", "Логи", "Логи"))
        private const val TAB_PLAY = 0
        private const val TAB_GFX = 1
        private const val TAB_SYSTEM = 2
        private const val TAB_DEBUG = 3
        private const val TAB_LOGS = 4

        /** RAM the kernel manages, MiB (/proc/meminfo MemTotal: a little under the advertised size), 0 = unreadable. */
        private val DEVICE_RAM_MB: Int by lazy {
            try {
                File("/proc/meminfo").useLines { lines ->
                    lines.first { it.startsWith("MemTotal:") }.split(Regex("\\s+"))[1].toLong() / 1024
                }.toInt()
            } catch (_: Exception) {
                0
            }
        }

        /**
         * "Memory the game sees" choices, MiB (0 = the device's real RAM). Only sizes below the phone's own RAM: an
         * 8 GB phone (~7.4 GiB managed) is not offered "8 GB", which would be more than it has.
         */
        private val GAME_RAM_OPTIONS_MB: List<Int>
            get() = listOf(0) + listOf(8192, 6144, 4096).filter { DEVICE_RAM_MB == 0 || it < DEVICE_RAM_MB }
        private val GAME_RAM_LABELS: List<String>
            get() = GAME_RAM_OPTIONS_MB.map { if (it == 0) tr("Auto", "Авто", "Авто") else tr("${it / 1024} GB", "${it / 1024} ГБ", "${it / 1024} ГБ") }
    }

    private lateinit var ui: UiKit
    /** The game this screen is for (set first thing in onCreate; the activity finishes when there is none). */
    private lateinit var game: GameEntry
    private fun gameExe(): File = File(game.exePath)

    /** True if the game bundles the Steam API: detected by [MacBundles.inspect], known from the store, or found on disk. */
    private fun hasSteamApi(): Boolean {
        if (!::game.isInitialized) return false
        if (game.store == "Steam" || game.installedBy == "steam") return true
        val contents = File(game.appDir, "Contents")
        if (File(contents, "MacOS/steam_appid.txt").exists()) return true
        if (File(contents, "Game/steam_appid.txt").exists()) return true
        fun hasSteamLib(dir: File) = dir.listFiles()?.any {
            val n = it.name.lowercase(Locale.ROOT)
            n == "steam_api.bundle" || n == "libsteam_api.dylib"
        } == true
        for (d in listOf("PlugIns", "Frameworks", "MacOS")) if (hasSteamLib(File(contents, d))) return true
        val game = File(contents, "Game")
        if (game.isDirectory) for (inner in game.listFiles().orEmpty()) {
            if (!inner.name.endsWith(".app")) continue
            val ic = File(inner, "Contents")
            for (d in listOf("PlugIns", "Frameworks", "MacOS")) if (hasSteamLib(File(ic, d))) return true
        }
        return false
    }

    /** The Discord SDK library the game bundles next to its executable or in its Frameworks, null when none. */
    private fun discordSdkLibrary(): String? {
        val contents = File(game.appDir, "Contents")
        for (dir in listOf(File(contents, "MacOS"), File(contents, "Frameworks"))) {
            dir.listFiles()?.firstOrNull { f ->
                val n = f.name.lowercase(Locale.ROOT)
                n.contains("discord") && n.endsWith(".dylib")
            }?.let { return it.name }
        }
        return null
    }

    // Persistent state (SharedPreferences: only the launcher writes these)
    private var renderHeight = GameActivity.DEFAULT_RENDER_HEIGHT
    private var alarmSec = 0
    private var driverId = DriverStore.SYSTEM_ID
    private val tuFlags = mutableSetOf<String>()
    private var tuAutotune = ""
    private var ir3Debug = ""
    private var debugMode = false
    private var debugLog = false
    private var shaderDebug = false
    private var gpuBreadcrumbs = false
    private var splitDraws = MachlatorJni.SPLIT_DRAWS_AUTO  // Debug: split large indexed draws (Auto / Off / On)
    private var perfDiag = false
    private var abFlags = 0  // MachlatorJni.AB_*: old code paths for A/B runs (debug mode only)
    /** Memory the game is told the machine has, MiB; 0 = the device's real RAM. */
    private var gameRamMb = 0
    private var discordStub = true
    private var steamDrmFree = false
    /** Mac App Store game: the en0 address of the Mac it was downloaded on (RunnerConfig::mac_address); "" = none. */
    private var macAddress = ""
    /** True if the bundle is known to check a Mac App Store receipt (observed exit(173) even without _MASReceipt). */
    private var appStoreCheck = false
    private var appStoreBox: LinearLayout? = null
    /** "Steam" (Valve's client through the Steam host) or "Offline" (the runtime's offline libsteam_api), per game. */
    private var steamMode = false

    // Values the in-game panel changes too (a file both processes read; reloaded on every resume).
    private var live = LiveSettings()
    private var widescreen: Boolean
        get() = live.widescreen
        set(v) { live.widescreen = v }

    // Views
    /**
     * The pages by tab, each built when it is first opened (user, 2026-12-10: opening a game's screen was slow). Up to
     * 0.3.10 all five were built before the screen's first frame, though it shows one; only the start page is needed
     * to show the screen and to start the game.
     */
    private val pages = arrayOfNulls<View>(5)
    private lateinit var pageHost: FrameLayout
    private var pageWidth = 0
    private var wideLayout = false
    /** A page is being put together: what its controls report while they are made is not a change to save or show. */
    private var buildingPage = false

    private fun page(index: Int): View {
        pages[index]?.let { return it }
        buildingPage = true
        val content = try {
            when (index) {
                TAB_PLAY -> buildPlayPage()
                TAB_GFX -> buildGraphicsPage()
                TAB_SYSTEM -> buildSystemPage()
                TAB_DEBUG -> buildDebugPage()
                else -> buildLogsPage()
            }
        } finally {
            buildingPage = false
        }
        if (wideLayout) {
            if (index == TAB_PLAY || index == TAB_GFX || index == TAB_SYSTEM) (content as? LinearLayout)?.let { ui.twoColumns(it, 0, pageWidth) }
            if (index == TAB_DEBUG && ::debugBody.isInitialized) ui.twoColumns(debugBody, 0, pageWidth)
        }
        val scroll = ScrollView(this).apply {
            isFillViewport = true
            isVerticalScrollBarEnabled = false
            addView(content)
            visibility = View.GONE
        }
        pages[index] = scroll
        pageHost.addView(scroll, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        return scroll
    }
    private var markTab: (Int) -> Unit = {}
    private lateinit var playStatusBox: LinearLayout
    private lateinit var saves: SavesUi
    private lateinit var resolutionBtn: Button
    private lateinit var tuAutotuneBtn: Button
    private lateinit var ir3DebugBtn: Button
    private lateinit var driversBox: LinearLayout
    private lateinit var tuDebugValue: TextView
    private lateinit var tuDebugExtra: EditText
    private lateinit var turboSelect: (Int) -> Unit
    private lateinit var lsfgStatusText: TextView
    private lateinit var debugBody: LinearLayout
    private lateinit var permStatusText: TextView
    private lateinit var permButton: Button
    /**
     * What the game's files say about MetalFX (MetalFxProbe); null until known. [mfxRan]: the game has run its upscaler
     * (user, 2026-12-14: the choice of its implementation and FSR 3.1 frame generation only then, not for a game that
     * merely carries an engine's MetalFX code). [mfxSync] repaints the blocks that depend on these when the search ends
     * or a run of the game changed the answer.
     */
    private var mfx: MetalFxProbe.Support? = null
    private var mfxRan = false
    private val mfxSync = ArrayList<() -> Unit>()
    private var mfxProbeStarted = false

    private fun mfxCacheFile(): File = File(dataDir(), "metalfx.txt")

    /** The cached answer at once, then a search on a worker thread (seconds for a large game, once per file change). */
    private fun startMfxProbe() {
        if (mfx == null) mfx = MetalFxProbe.cached(mfxCacheFile())
        mfxRan = MetalFxProbe.hasRun(dataDir())
        if (mfxProbeStarted || !::game.isInitialized) return
        mfxProbeStarted = true
        val app = File(game.appDir)
        val cache = mfxCacheFile()
        Thread({
            val s = runCatching { MetalFxProbe.forGame(app, cache) }.getOrNull()
            runOnUiThread {
                if (s == null || isFinishing || isDestroyed) return@runOnUiThread
                mfx = s
                mfxSync.forEach { it() }
            }
        }, "mlr-metalfx-probe").start()
    }

    private val mfxFrameGen: Boolean get() = mfx?.frameInterpolation == true

    private lateinit var startButton: Button
    // Above the start button: why the game cannot start (red), tap = details.
    private lateinit var startBlockBox: LinearLayout
    private lateinit var logMetaText: TextView
    private lateinit var logPreviewText: TextView
    // Setters of the controls that mirror LiveSettings (the game may have changed the values meanwhile).
    private val liveSync = ArrayList<() -> Unit>()

    private var selectedLogFile: File? = null

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()
    private fun prefs() = LogStorage.gamePrefs(this)
    private fun dataDir(): File = GameLibrary.dataDir(this, game.id)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        L10n.load(this)
        // Opened by a game that quit and asked for another app of its own ([Relaunch]): that app's page, started at once.
        val relaunchExe = intent.getStringExtra(Relaunch.EXTRA_EXE)
        if (relaunchExe != null) {
            intent.removeExtra(Relaunch.EXTRA_EXE)
            val target = if (savedInstanceState == null) GameLibrary.forProgram(this, relaunchExe, intent.getStringExtra(Relaunch.EXTRA_FROM)) else null
            if (target != null) {
                intent.putExtra(EXTRA_GAME_ID, target.id)
                intent.putExtra(EXTRA_AUTOSTART, true)
                relaunchArgs = intent.getStringArrayExtra(Relaunch.EXTRA_ARGS) ?: emptyArray()
                relaunchDataDir = intent.getStringExtra(Relaunch.EXTRA_DATA_DIR)?.takeIf { it.isNotEmpty() }
                relaunchLogDir = intent.getStringExtra(Relaunch.EXTRA_LOG_DIR)?.takeIf { it.isNotEmpty() && File(it).isDirectory }
                StoreLog.i("MLR_STORE", "relaunch: ${target.name} (${target.appDir}) with ${relaunchArgs?.size} arguments, data ${relaunchDataDir ?: "its own"}")
            } else if (savedInstanceState == null) {
                Toast.makeText(this, tr("The game asked to start $relaunchExe, which is not a game Machlator can open.",
                    "Игра попросила запустить $relaunchExe, но Machlator не может открыть это как игру.",
                    "Гра попросила запустити $relaunchExe, але Machlator не може відкрити це як гру."), Toast.LENGTH_LONG).show()
            }
        }
        val entry = GameLibrary.select(this, intent.getStringExtra(EXTRA_GAME_ID) ?: GameLibrary.lastGameId(this))
        if (entry == null) {
            // No such game (removed meanwhile, or the screen was opened without one): back to the library.
            startActivity(Intent(this, LibraryActivity::class.java))
            finish()
            return
        }
        game = entry
        GameLibrary.clearUpdated(this, entry.id)
        ui = UiKit(this, oncePerPress = true)
        ui.fullScreen(window)
        ui.fadeBetweenScreens(this)
        loadPrefs()

        // Portrait: the game's header, the pages, a bar of pages at the bottom. Landscape (height is scarce): a rail at
        // the left with "back" and the pages, a one-line header, and each page's cards in two columns.
        val wide = ui.landscape
        val root = LinearLayout(this).apply {
            orientation = if (wide) LinearLayout.HORIZONTAL else LinearLayout.VERTICAL
            setBackgroundColor(Ui.BG)
        }
        val main = if (wide) LinearLayout(this).apply { orientation = LinearLayout.VERTICAL } else root
        main.addView(buildTopBar(wide))

        pageHost = FrameLayout(this)
        pageWidth = resources.displayMetrics.widthPixels - ui.railWidth - dp(32) - dp(40)  // rail, padding, cut-out allowance
        wideLayout = wide
        // The start page now; the others when their tab is first opened (page).
        page(TAB_PLAY)
        // What the game's files say about MetalFX: the start page's summary reads it, the graphics page shows it.
        startMfxProbe()
        main.addView(pageHost, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))
        val nav = buildNavBar(wide)
        if (wide) {
            root.addView(nav, LinearLayout.LayoutParams(ui.railWidth, LinearLayout.LayoutParams.MATCH_PARENT))
            root.addView(main, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.MATCH_PARENT, 1f))
        } else {
            root.addView(nav)
        }
        // targetSdk 35 draws edge-to-edge: keep the header below the status bar and the tabs above the
        // gesture bar (the nav background still extends under it).
        root.setOnApplyWindowInsetsListener { v, insets ->
            // The status bar is hidden and the screen runs under the camera cut-out (the player's wish): only the
            // navigation bar is kept clear.
            val bars = insets.getInsets(WindowInsets.Type.navigationBars())
            v.setPadding(bars.left, 0, bars.right, 0)
            if (wide) pageHost.setPadding(0, 0, 0, bars.bottom) else nav.setPadding(dp(4), 0, dp(4), bars.bottom)
            insets
        }
        // Over the page: the picture of a start (LoadingView, the one the game screen opens with). It is shown the
        // moment a start goes to the game screen and stays until that screen has drawn, so the way into the game is
        // one still picture instead of this page, then an empty screen, then the loading screen.
        launchSplash = LoadingView(this, game.name, GameLibrary.iconFile(this, game.id)).apply {
            starting()
            visibility = View.GONE
        }
        setContentView(FrameLayout(this).apply {
            addView(root)
            addView(launchSplash, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        })
        // A game opened from the library always starts on its main page (the player's wish, 0.1.58); only a screen the system
        // rebuilt (rotation, the process brought back) returns to the page it showed.
        selectTab((savedInstanceState?.getInt(KEY_UI_TAB, TAB_PLAY) ?: TAB_PLAY).coerceIn(0, TABS.size - 1))
        // Only on the first creation: a rebuilt screen (rotation) must not start the game a second time.
        if (savedInstanceState == null && intent.getBooleanExtra(EXTRA_AUTOSTART, false)) {
            intent.removeExtra(EXTRA_AUTOSTART)
            // "Play" in the library (user, 2026-12-10): the game starts without this page showing first; the page
            // goes away once the game screen is up, so the way back leads to the library. It shows only when the start
            // stops here (missing files, a choice to make): the player then needs it.
            autostart = true
            // The start's picture from the first frame (the library showed the same one when "Play" was pressed; up to
            // 0.2.92 this was an empty screen until the game's own appeared). It goes away, and the page shows, only when
            // the start stops here.
            launchSplash.visibility = View.VISIBLE
            root.post { startWhenNoGameRuns(0) }
            root.postDelayed({ if (!isFinishing && !isDestroyed && !startingGame && relaunchArgs == null) launchSplash.visibility = View.GONE }, 1500L)
        }
    }

    private lateinit var launchSplash: LoadingView

    /** Set when another app of the game asked for this one ([Relaunch]): its arguments, for the next start only. */
    private var relaunchArgs: Array<String>? = null
    /** With [relaunchArgs]: the data folder of the app that asked (one HOME, as on a Mac); null = this game's own. */
    private var relaunchDataDir: String? = null
    /**
     * With [relaunchArgs]: the logs folder of the app that asked, where this start's log goes too. A program a game
     * unpacks into its own data and starts (Path of Exile's updater: a copy in tmp, then the client it installs into
     * Application Support) has its .app in the app's private storage, so its logs folder was out of the player's reach
     * (0.4.6: no log of those starts could be sent).
     */
    private var relaunchLogDir: String? = null

    /**
     * The autostart. After a [Relaunch] the process of the game that asked is still ending: the start waits for it
     * (up to 30 s; a game saving as it quits takes a few), else "a game is already running" would stop it.
     */
    private fun startWhenNoGameRuns(tries: Int) {
        if (isFinishing || isDestroyed) return
        if (relaunchArgs != null && tries < 100 && GameRemoval.gameRunning(this)) {
            launchSplash.postDelayed({ startWhenNoGameRuns(tries + 1) }, 300L)
            return
        }
        launchGame()
        if (!startingGame) {
            launchSplash.visibility = View.GONE
            relaunchArgs = null
            relaunchDataDir = null
            relaunchLogDir = null
        }
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        outState.putInt(KEY_UI_TAB, currentTab)
    }

    override fun onResume() {
        super.onResume()
        if (!::game.isInitialized) return
        // Back on this screen: "Start" works again, and the picture of the start that led away goes.
        val returnedFromGame = startingGame
        if (startingGame) {
            startingGame = false
            finishWhenCovered = false  // the game screen never covered this page: it stays
            if (::launchSplash.isInitialized) launchSplash.visibility = View.GONE
        }
        // Another screen of this process may have selected another game meanwhile.
        GameLibrary.select(this, game.id)
        // The in-game panel may have changed these while the launcher was in the background.
        live = LiveSettings.load(this)
        live.debugMode = debugMode
        liveSync.forEach { it() }
        // The game may have run its MetalFX upscaler for the first time meanwhile.
        val ran = MetalFxProbe.hasRun(dataDir())
        if (ran != mfxRan) {
            mfxRan = ran
            mfxSync.forEach { it() }
        }
        // A game that starts with Steam: the host signs in while the player looks at this screen, so "Start" does not
        // wait for the whole sign-in (user, 2026-12-08: the wait was too long). Nothing when it already runs.
        if (steamMode && canUseSteamMode() && SteamRuntime.installedVersion(this) != null && SteamHost.signedIn(this) &&
            !SteamHost.alive(this)) {
            runCatching { SteamHost.start(this, steamAppId(), null) }
        }
        refreshStatus()
        refreshDrivers()
        refreshLsfg()
        loadLatestOrSelectedLog(forceLatest = true)
    }

    override fun onPause() {
        super.onPause()
        if (!::game.isInitialized) return
        savePrefs()
    }

    // ---------------------------------------------------------------- prefs

    private fun loadPrefs() {
        val p = prefs()
        live = LiveSettings.load(this)
        renderHeight = GameActivity.resolutionForHeight(
            p.getInt(LogStorage.KEY_RENDER_HEIGHT, GameActivity.DEFAULT_RENDER_HEIGHT),
        ).third
        alarmSec = when (p.getInt(LogStorage.KEY_ALARM_SEC, 0)) { 30 -> 30; 15 -> 15; else -> 0 }
        driverId = p.getString(LogStorage.KEY_VK_DRIVER, DriverStore.SYSTEM_ID) ?: DriverStore.SYSTEM_ID
        tuFlags.clear()
        tuFlags += TuDebugFlags.parse(p.getString(LogStorage.KEY_TU_DEBUG, "") ?: "")
        tuAutotune = (p.getString(LogStorage.KEY_TU_AUTOTUNE, "") ?: "")
            .let { v -> if (TuDebugFlags.AUTOTUNE_ALGOS.any { it.name == v }) v else "" }
        ir3Debug = (p.getString(LogStorage.KEY_IR3_DEBUG, "") ?: "")
            .let { v -> if (TuDebugFlags.IR3_DEBUG_OPTIONS.any { it.name == v }) v else "" }
        debugLog = p.getBoolean(LogStorage.KEY_DEBUG_LOG, false)
        shaderDebug = p.getBoolean(LogStorage.KEY_SHADER_DEBUG, false)
        perfDiag = p.getBoolean(LogStorage.KEY_PERF_DIAG, false)
        gpuBreadcrumbs = p.getBoolean(LogStorage.KEY_GPU_BREADCRUMBS, false)
        splitDraws = p.getInt(LogStorage.KEY_SPLIT_DRAWS, MachlatorJni.SPLIT_DRAWS_AUTO)
            .let { if (it == MachlatorJni.SPLIT_DRAWS_OFF || it == MachlatorJni.SPLIT_DRAWS_ON) it else MachlatorJni.SPLIT_DRAWS_AUTO }
        abFlags = p.getInt(LogStorage.KEY_AB_FLAGS, 0).let { f ->
            // A CPU count above this phone's cores (settings carried over from another phone) falls back to "System".
            val count = (f and MachlatorJni.EXP_CPU_COUNT_MASK) ushr MachlatorJni.EXP_CPU_COUNT_SHIFT
            val g = if (count > LiveSettings.CPU_COUNT) f and MachlatorJni.EXP_CPU_COUNT_MASK.inv() else f
            // Switches retired in the 2026-12-08 clean-up are dropped, so a saved one cannot stay on unseen.
            g and MachlatorJni.DEBUG_FLAGS_KNOWN
        }
        gameRamMb = p.getInt(LogStorage.KEY_GAME_RAM_MB, 0).let { if (it in GAME_RAM_OPTIONS_MB) it else 0 }
        discordStub = p.getBoolean(LogStorage.KEY_DISCORD_STUB, true)
        steamDrmFree = p.getBoolean(LogStorage.KEY_STEAM_DRM_FREE, false)
        macAddress = p.getString(LogStorage.KEY_MAC_ADDRESS, "") ?: ""
        if (macAddress.isEmpty()) {
            val savedGlobal = getSharedPreferences(LogStorage.PREFS_NAME, MODE_PRIVATE)
                .getString(LogStorage.KEY_LAST_MAC_ADDRESS, "") ?: ""
            if (isMacAddress(savedGlobal)) macAddress = savedGlobal
        }
        appStoreCheck = p.getBoolean(LogStorage.KEY_APP_STORE_CHECK, false)
        // On by default for a Steam store install, or a copied Steam bundle when the Steam client is ready.
        steamMode = if (p.getBoolean(KEY_STEAM_MODE_CHOSEN, false)) p.getBoolean(KEY_STEAM_MODE, false)
            else isSteamInstall() || (canUseSteamMode() && SteamRuntime.installedVersion(this) != null && SteamHost.signedIn(this))
        // First start of a build with the debug switch: an installation that already has saved settings keeps
        // behaving exactly as before (its diagnostics, flags and run limit stay applied); a fresh one starts clean.
        debugMode = if (p.contains(LogStorage.KEY_DEBUG_MODE)) p.getBoolean(LogStorage.KEY_DEBUG_MODE, false)
        else p.contains(LogStorage.KEY_PERF_DIAG) || p.contains(LogStorage.KEY_TU_DEBUG)
        // 2026-12-08 clean-up (the user's request: no debugging left on): once, every debugging switch is turned off.
        // The Turnip flags and the run limit are kept as values; they apply only while debug mode is on again.
        if (!p.getBoolean(KEY_DEBUG_CLEANUP_1208, false)) {
            debugMode = false
            perfDiag = false
            debugLog = false
            shaderDebug = false
            gpuBreadcrumbs = false
            abFlags = abFlags and MachlatorJni.EXP_CPU_COUNT_MASK
            p.edit()
                .putBoolean(LogStorage.KEY_DEBUG_MODE, false)
                .putBoolean(LogStorage.KEY_PERF_DIAG, false)
                .putBoolean(LogStorage.KEY_DEBUG_LOG, false)
                .putBoolean(LogStorage.KEY_SHADER_DEBUG, false)
                .putBoolean(LogStorage.KEY_GPU_BREADCRUMBS, false)
                .putInt(LogStorage.KEY_AB_FLAGS, abFlags)
                .putBoolean(KEY_DEBUG_CLEANUP_1208, true)
                .apply()
        }
        live.debugMode = debugMode
    }

    private fun savePrefs() {
        if (buildingPage) return
        prefs().edit()
            .remove(LogStorage.KEY_LOG_DIR)
            .putInt(LogStorage.KEY_ALARM_SEC, alarmSec)
            .putBoolean(LogStorage.KEY_DEBUG_MODE, debugMode)
            .putBoolean(LogStorage.KEY_DEBUG_LOG, debugLog)
            .putBoolean(LogStorage.KEY_SHADER_DEBUG, shaderDebug)
            .putInt(LogStorage.KEY_RENDER_HEIGHT, renderHeight)
            .putString(LogStorage.KEY_VK_DRIVER, driverId)
            .putBoolean(LogStorage.KEY_PERF_DIAG, perfDiag)
            .putBoolean(LogStorage.KEY_GPU_BREADCRUMBS, gpuBreadcrumbs)
            .putInt(LogStorage.KEY_SPLIT_DRAWS, splitDraws)
            .putInt(LogStorage.KEY_AB_FLAGS, abFlags)
            .putInt(LogStorage.KEY_GAME_RAM_MB, gameRamMb)
            .putBoolean(LogStorage.KEY_DISCORD_STUB, discordStub)
            .putBoolean(LogStorage.KEY_STEAM_DRM_FREE, steamDrmFree)
            .putString(LogStorage.KEY_MAC_ADDRESS, macAddress)
            .putBoolean(LogStorage.KEY_APP_STORE_CHECK, appStoreCheck)
            .putBoolean(KEY_STEAM_MODE, steamMode)
            .putString(LogStorage.KEY_TU_DEBUG, TuDebugFlags.ALL.map { it.name }.filter { it in tuFlags }.joinToString(","))
            .putString(LogStorage.KEY_TU_DEBUG_EXTRA, tuDebugExtraText().trim())
            .putString(LogStorage.KEY_TU_AUTOTUNE, tuAutotune)
            .putString(LogStorage.KEY_IR3_DEBUG, ir3Debug)
            .apply()
        val trimmedMac = macAddress.trim()
        if (isMacAddress(trimmedMac)) {
            getSharedPreferences(LogStorage.PREFS_NAME, MODE_PRIVATE).edit()
                .putString(LogStorage.KEY_LAST_MAC_ADDRESS, trimmedMac)
                .apply()
        }
        live.save(this)
    }

    /** The extra TU_DEBUG flags: the debug page's field once that page exists, the stored text until then. */
    private fun tuDebugExtraText(): String =
        if (::tuDebugExtra.isInitialized) tuDebugExtra.text.toString()
        else prefs().getString(LogStorage.KEY_TU_DEBUG_EXTRA, "") ?: ""

    private fun tuDebugString(): String = TuDebugFlags.join(tuFlags, tuDebugExtraText())

    /** The game's folder: the library entry's (another folder = add the game again in the library). */
    private fun gameRootPath(): String = game.dataRoot.trim()

    /** The TU_DEBUG flags as check boxes in a window of their own. A tick counts at once; the button only closes. */
    private fun chooseTuDebugDialog() {
        val list = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        TuDebugFlags.GROUPS.forEachIndexed { i, group ->
            list.addView(ui.label(group.title, Ui.ACCENT, top = if (i == 0) 0 else 14))
            for (flag in group.flags) {
                list.addView(ui.check(flag.name, flag.hint, flag.name in tuFlags) { on ->
                    if (on) tuFlags += flag.name else tuFlags -= flag.name
                    refreshTuDebug()
                    savePrefs()
                }, ui.full(View(this), 0))
            }
        }
        val box = ui.panel()
        box.addView(ui.header("", "TU_DEBUG"))
        // The list gives way to the header and the button when the window is as tall as the screen.
        box.addView(ScrollView(this).apply { addView(list) },
            LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))
        val dialog = ui.dialog(this, box)
        box.addView(ui.primary(tr("Done", "Готово", "Готово")) { dialog.dismiss() }, ui.full(View(this), 12))
        dialog.show()
    }

    private fun autotuneButtonLabel(): String = "TU_AUTOTUNE_ALGO: ${TuDebugFlags.autotuneLabel(tuAutotune)}"

    private fun chooseAutotuneDialog() {
        val algos = TuDebugFlags.AUTOTUNE_ALGOS
        val items = algos.map { (if (it.name.isEmpty()) "default" else it.name) + " — " + it.hint }.toTypedArray()
        AlertDialog.Builder(this)
            .setTitle("TU_AUTOTUNE_ALGO")
            .setSingleChoiceItems(items, algos.indexOfFirst { it.name == tuAutotune }) { dlg, which ->
                tuAutotune = algos[which].name
                tuAutotuneBtn.text = autotuneButtonLabel()
                savePrefs()
                refreshStatus()
                dlg.dismiss()
            }
            .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
            .show()
    }

    private fun ir3DebugButtonLabel(): String = "IR3_SHADER_DEBUG: ${TuDebugFlags.ir3DebugLabel(ir3Debug)}"

    private fun chooseIr3DebugDialog() {
        val opts = TuDebugFlags.IR3_DEBUG_OPTIONS
        val items = opts.map { (if (it.name.isEmpty()) tr("not set", "не задано", "не задано") else it.name) + " — " + it.hint }.toTypedArray()
        AlertDialog.Builder(this)
            .setTitle("IR3_SHADER_DEBUG")
            .setSingleChoiceItems(items, opts.indexOfFirst { it.name == ir3Debug }) { dlg, which ->
                ir3Debug = opts[which].name
                ir3DebugBtn.text = ir3DebugButtonLabel()
                savePrefs()
                refreshStatus()
                dlg.dismiss()
            }
            .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
            .show()
    }

    // ---------------------------------------------------------------- chrome

    /** Back to the library, the game's icon, its name and what it is. */
    private fun buildTopBar(compact: Boolean): View = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        if (compact) {
            // Landscape: one line (icon, name, what it is); "back" is on the rail.
            setPadding(dp(16), dp(8), dp(20), dp(4))
            val bmp = GameIcons.get(this@MainActivity, game.id)
            if (bmp != null) {
                addView(android.widget.ImageView(this@MainActivity).apply { setImageBitmap(bmp) }, LinearLayout.LayoutParams(dp(26), dp(26)))
            }
            addView(TextView(this@MainActivity).apply {
                text = game.name
                setTextColor(Ui.TEXT)
                textSize = 16f
                typeface = Ui.BOLD
                maxLines = 1
                ellipsize = android.text.TextUtils.TruncateAt.END
                setPadding(dp(10), 0, 0, 0)
            })
            addView(TextView(this@MainActivity).apply {
                text = GameLibrary.about(game)
                setTextColor(Ui.MUTED)
                textSize = 12.5f
                maxLines = 1
                ellipsize = android.text.TextUtils.TruncateAt.END
                setPadding(dp(12), 0, 0, 0)
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            return@apply
        }
        setPadding(dp(12), dp(10), dp(20), dp(10))
        addView(ui.iconButton(Icon.BACK, Ui.TEXT, filled = false) { backToLibrary() }.apply {
            contentDescription = tr("Library", "Библиотека", "Бібліотека")
        })
        val bmp = GameIcons.get(this@MainActivity, game.id)
        if (bmp != null) {
            addView(android.widget.ImageView(this@MainActivity).apply { setImageBitmap(bmp) },
                LinearLayout.LayoutParams(dp(40), dp(40)).apply { leftMargin = dp(4) })
        }
        addView(LinearLayout(this@MainActivity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(12), 0, 0, 0)
            addView(TextView(this@MainActivity).apply {
                text = game.name
                setTextColor(Ui.TEXT)
                textSize = 18f
                typeface = Ui.BOLD
                maxLines = 1
                ellipsize = android.text.TextUtils.TruncateAt.END
            })
            addView(TextView(this@MainActivity).apply {
                text = GameLibrary.about(game)
                setTextColor(Ui.MUTED)
                textSize = 12.5f
                maxLines = 1
                ellipsize = android.text.TextUtils.TruncateAt.END
            })
        }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
    }

    /** A game installed from the Steam store (Store tab). */
    private fun isSteamInstall(): Boolean = ::game.isInitialized && game.installedBy == "steam" && steamAppId() > 0

    /** Any Steam game whose Steam App ID is known (Store install or copied bundle with steam_appid.txt). */
    private fun canUseSteamMode(): Boolean = ::game.isInitialized && hasSteamApi() && steamAppId() > 0

    /**
     * "Start with Steam": one switch in the Start panel of the Game tab (user, 2026-12-08: the System tab's Steam
     * panel took too much room). On: the game's Steam library talks to Valve's Steam client (the store's Steam settings
     * download it); off: the game runs offline. The value is the same preference as before (KEY_STEAM_MODE).
     */
    private fun steamToggle(): View? {
        if (!canUseSteamMode()) return null
        fun desc() = if (SteamRuntime.installedVersion(this) != null) {
            tr("On: the game works through the Steam client (achievements, friends, multiplayer). Off: it starts offline.",
                "Вкл.: игра работает через клиент Steam (достижения, друзья, сетевая игра). Выкл.: запускается офлайн.",
                "Увімк.: гра працює через клієнт Steam (досягнення, друзі, мережева гра). Вимк.: запускається офлайн.")
        } else {
            tr("The Steam client is not downloaded yet (Store tab, Steam settings): until then the game starts offline.",
                "Клиент Steam ещё не скачан (вкладка «Магазин», настройки Steam) — до этого игра запускается офлайн.",
                "Клієнт Steam ще не завантажено (вкладка «Магазини», налаштування Steam) — до цього гра запускається офлайн.")
        }
        val (row, _) = ui.toggle(tr("Start with Steam", "Запускать со Steam", "Запускати зі Steam"), desc(), steamMode) {
            steamMode = it
            prefs().edit().putBoolean(KEY_STEAM_MODE_CHOSEN, true).apply()
            savePrefs()
        }
        // Up to 0.2.35 the text was read once, when the screen was built: a client downloaded afterwards (the store's
        // Steam settings) still showed as "not downloaded" on this screen. Read again on every return to the screen.
        val descView = ((row.getChildAt(0) as? LinearLayout)?.getChildAt(1) as? TextView)
        if (descView != null) liveSync += { descView.text = desc() }
        return row
    }

    private fun backToLibrary(tab: Int = LibraryActivity.TAB_GAMES) {
        startActivity(Intent(this, LibraryActivity::class.java)
            .addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP or Intent.FLAG_ACTIVITY_SINGLE_TOP)
            .putExtra(LibraryActivity.EXTRA_TAB, tab))
        finish()
    }

    private fun buildNavBar(rail: Boolean): View {
        val back = if (rail) ui.iconButton(Icon.BACK, Ui.TEXT, filled = false) { backToLibrary() }.apply {
            contentDescription = tr("Library", "Библиотека", "Бібліотека")
        } else null
        val (bar, mark) = ui.bottomNav(TABS, vertical = rail, top = back) { selectTab(it) }
        markTab = mark
        return bar
    }

    private var currentTab = TAB_PLAY

    /** A page has been shown: from then on a change of tab brings its page in with a short animation (UiKit.showPage). */
    private var tabShown = false

    private fun selectTab(index: Int) {
        val changed = index != currentTab
        currentTab = index
        val fresh = pages[index] == null
        val shown = page(index)
        ui.showPage(pages.asList(), shown, animate = tabShown && changed)
        tabShown = true
        markTab(index)
        if (fresh && index != TAB_PLAY) {
            // A page made just now: filled the way onResume fills the pages that exist.
            refreshStatus()
            refreshDrivers()
            refreshLsfg()
        }
        if (index == TAB_LOGS) loadLatestOrSelectedLog(forceLatest = false)
    }

    private fun pageColumn(): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(16), dp(8), dp(16), dp(24))
    }

    // ---------------------------------------------------------------- page: play

    private fun buildPlayPage(): View {
        val col = pageColumn()

        val hero = ui.panel(Ui.ACCENT)
        hero.addView(ui.header("01", tr("Start", "Запуск", "Запуск"), "macOS · arm64"))
        playStatusBox = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, dp(8), 0, dp(4))
        }
        hero.addView(playStatusBox)
        startBlockBox = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = RoundDrawable(Ui.DANGER_SOFT, 0, 0f, dp(16).toFloat())
            setPadding(dp(14), dp(12), dp(14), dp(12))
            visibility = View.GONE
        }
        hero.addView(startBlockBox, ui.full(View(this), 10))
        steamToggle()?.let { hero.addView(it) }
        startButton = ui.primary(tr("Start", "Запустить", "Запустити")) { launchGame() }
        hero.addView(startButton, ui.full(View(this), 12))
        // A game installed from Steam: its add-ons and language pack are chosen in the Steam tab's window, which this
        // opens (user, 2026-12-10: an installed game had no way to its add-ons).
        if (isSteamInstall()) hero.addView(ui.ghost(tr("Add-ons and language (Steam)", "Дополнения и язык (Steam)", "Доповнення і мова (Steam)"), Ui.MUTED) {
            startActivity(Intent(this, LibraryActivity::class.java)
                .addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP or Intent.FLAG_ACTIVITY_SINGLE_TOP)
                .putExtra(LibraryActivity.EXTRA_TAB, LibraryActivity.TAB_STORE)
                .putExtra(LibraryActivity.EXTRA_STEAM_PARTS, steamAppId()))
            finish()
        }, ui.full(View(this), 8))
        // A bundle with more than one thing to start (the game and its own launcher, say): which one "Start" opens.
        // The bundle is looked through off the UI thread (folders listed, a header read per file; slower still for a
        // game on a USB drive): up to 0.3.49 that happened here, before the page's first frame. The choice appears
        // when the answer is there, and only for a bundle that has one to make.
        val targetsBox = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        hero.addView(targetsBox)
        val app = File(game.appDir)
        val mainExe = gameExe()
        Thread({
            val targets = runCatching { MacBundles.launchTargets(app, mainExe) }.getOrDefault(emptyList())
            runOnUiThread {
                if (isFinishing || isDestroyed) return@runOnUiThread
                launchTargets = targets
                if (targets.size < 2) return@runOnUiThread
                targetsBox.addView(ui.label(tr("What to start", "Что запускать", "Що запускати")))
                val saved = prefs().getString(KEY_LAUNCH_TARGET, null)
                val options = listOf(tr("Ask every time", "Спрашивать каждый раз", "Питати щоразу")) + targets.map { targetLabel(it) }
                targetsBox.addView(ui.select(options, (targets.indexOfFirst { it.file.absolutePath == saved } + 1).coerceAtLeast(0)) { i ->
                    prefs().edit().apply { if (i == 0) remove(KEY_LAUNCH_TARGET) else putString(KEY_LAUNCH_TARGET, targets[i - 1].file.absolutePath) }.apply()
                }.first)
            }
        }, "mlr-launch-targets").start()
        col.addView(hero, ui.panelLp())

        val pic = ui.panel(Ui.ACCENT2)
        pic.addView(ui.header("02", tr("Picture", "Картинка", "Картинка"), "RENDER"))
        pic.addView(ui.label(tr("Render resolution", "Разрешение рендера", "Роздільність рендера"), top = 0))
        resolutionBtn = ui.ghost(resolutionLabel(), Ui.ACCENT) { chooseResolutionDialog() }
        pic.addView(resolutionBtn, ui.full(View(this), 0))
        // The screen's shape the game gets (user, 2026-12-09; up to 0.2.44 a 16:9 / widescreen switch).
        pic.addView(ui.label(tr("Aspect ratio", "Соотношение сторон", "Співвідношення сторін")))
        val (aspectSeg, setAspect) = ui.segmented(LiveSettings.ASPECT_LABELS, live.aspectMode) { i ->
            live.aspectMode = i
            resolutionBtn.text = resolutionLabel()
            savePrefs()
            refreshStatus()
        }
        pic.addView(aspectSeg)
        pic.addView(ui.body(tr("The height stays the chosen render height, the width follows the ratio. Screen: the own " +
            "proportions of this phone or tablet, the picture fills it without bars (a real view, not a stretch). Wider means more pixels " +
            "and more GPU load. A game that does not support a ratio shows bars or stretches it. Also switchable in the game.",
            "Высота остаётся выбранной высотой рендера, ширина следует соотношению. «Экран» — пропорции самого телефона или планшета, " +
            "картинка на весь экран без полос (настоящий обзор, не растяжение). Шире — больше пикселей и нагрузка на " +
            "GPU. Игра, которая не поддерживает соотношение, покажет полосы или растянет. Переключается и в игре.",
            "Висота залишається вибраною висотою рендера, ширина йде за співвідношенням. «Екран» — пропорції самого " +
            "телефона чи планшета, картинка на весь екран без смуг (справжній огляд, не розтягування). Ширше — більше пікселів і " +
            "навантаження на GPU. Гра, яка не підтримує співвідношення, покаже смуги або розтягне. Перемикається і в грі."),
            Ui.DIM, 11f))
        liveSync += {
            setAspect(live.aspectMode)
            resolutionBtn.text = resolutionLabel()
        }
        val (fpsBox, fpsBar) = ui.slider(tr("FPS limit", "Лимит FPS", "Ліміт FPS"), LiveSettings.FPS_SLIDER_OFF, LiveSettings.FPS_LIMIT_MAX,
            LiveSettings.fpsToSlider(live.fpsLimit), { LiveSettings.fpsSliderText(it) },
            onChange = { live.fpsLimit = LiveSettings.fpsFromSlider(it) },
            onDone = { live.save(this); refreshStatus() },
            step = LiveSettings.FPS_STEP,
        )
        pic.addView(fpsBox)
        pic.addView(ui.body(tr("An even game frame pace. With frame generation (Graphics tab), set the limit slightly below what " +
            "the game holds steadily.",
            "Ровный темп кадров игры. С генерацией кадров (вкладка «Графика») ставьте лимит чуть ниже " +
            "того, что игра держит стабильно.",
            "Рівний темп кадрів гри. З генерацією кадрів (вкладка «Графіка») ставте ліміт трохи нижче того, що гра тримає " +
            "стабільно."), Ui.DIM, 11f))
        liveSync += {
            syncBar(fpsBar, ui.sliderProgress(LiveSettings.fpsToSlider(live.fpsLimit), LiveSettings.FPS_SLIDER_OFF,
                LiveSettings.FPS_LIMIT_MAX, LiveSettings.FPS_STEP))
        }
        pic.addView(ui.label(tr("Screen rate for the game", "Частота экрана для игры", "Частота екрана для гри")))
        val (rateSeg, setRate) = ui.segmented(LiveSettings.SCREEN_RATE_LABELS, live.screenRate) { i ->
            live.screenRate = i
            live.save(this)
        }
        pic.addView(rateSeg)
        pic.addView(ui.body(tr("What the game takes for its screen's refresh rate. With vertical sync on it draws no more frames " +
            "than this, and a late frame waits less at a high rate. 60 Hz: cooler, longer on battery. With frame generation on " +
            "the game always gets 60 Hz. Applies at the next start of the game.",
            "Какую частоту экрана видит игра. С вертикальной синхронизацией она не рисует больше кадров, чем эта частота, а " +
            "опоздавший кадр при высокой частоте ждёт меньше. 60 Гц: меньше нагрев и расход батареи. С генерацией кадров игра " +
            "всегда получает 60 Гц. Действует со следующего запуска игры.",
            "Яку частоту екрана бачить гра. З вертикальною синхронізацією вона не малює більше кадрів, ніж ця частота, а " +
            "запізнілий кадр за високої частоти чекає менше. 60 Гц: менше нагрів і витрата батареї. З генерацією кадрів гра " +
            "завжди отримує 60 Гц. Діє з наступного запуску гри."), Ui.DIM, 11f))
        liveSync += { setRate(live.screenRate) }
        val (thermalRow, thermalSw) = ui.toggle(tr("Thermal guard", "Тепловая защита", "Тепловий захист"),
            tr("When the phone is about to overheat, the game is held to 30 fps until it cools down a little.",
                "Когда телефон близок к перегреву, игра держится на 30 fps, пока он немного не остынет.",
                "Коли телефон близький до перегріву, гра тримається на 30 fps, доки він трохи не охолоне."),
            live.thermalGuard) { on ->
            live.thermalGuard = on
            live.save(this)
        }
        pic.addView(thermalRow)
        liveSync += { if (thermalSw.isChecked != live.thermalGuard) thermalSw.isChecked = live.thermalGuard }
        col.addView(pic, ui.panelLp())

        val pso = ui.panel(Ui.ACCENT)
        pso.addView(ui.header("03", tr("Shaders", "Шейдеры", "Шейдери"), "PSO"))
        // What the game drew before is recorded and compiled again after an update or a change of driver; this is when.
        pso.addView(ui.label(tr("What to compile before the game starts", "Что собирать до запуска игры", "Що збирати до запуску гри"), top = 0))
        val startText = ui.body(LiveSettings.startupBuildText(live.startupBuild), Ui.DIM, 11f)
        val (startSeg, setStartSeg) = ui.segmented(LiveSettings.START_LABELS, live.startupBuild) {
            live.startupBuild = it
            live.save(this)
            startText.text = LiveSettings.startupBuildText(it)
        }
        pso.addView(startSeg)
        pso.addView(startText)
        liveSync += {
            setStartSeg(live.startupBuild)
            startText.text = LiveSettings.startupBuildText(live.startupBuild)
        }
        // How hard the compiles may heat the phone (compile_gov in the runtime): all cores while cool, then fewer
        // threads with rests between jobs as the CPU warms up; the modes differ in where that starts.
        pso.addView(ui.label(tr("Compiling speed and heat", "Скорость сборки и нагрев", "Швидкість збирання і нагрів")))
        val (compileSeg, setCompileSeg) = ui.segmented(LiveSettings.COMPILE_LABELS, live.compileMode) {
            live.compileMode = it
            live.save(this)
        }
        pso.addView(compileSeg)
        pso.addView(ui.body(tr("Fast: all cores up to ~85 °C. Balanced: slows down from ~70 °C. Quiet: two threads, " +
            "keeps the phone cool, takes longer.",
            "Быстро: все ядра примерно до 85 °C. Сбалансированно: замедляется с ~70 °C. Тихо: два потока, телефон " +
            "остаётся прохладным, но дольше.",
            "Швидко: усі ядра приблизно до 85 °C. Збалансовано: сповільнюється з ~70 °C. Тихо: два потоки, телефон " +
            "залишається прохолодним, але довше."), Ui.DIM, 11f))
        liveSync += { setCompileSeg(live.compileMode) }
        pso.addView(ui.row(
            ui.ghost(tr("Compile now", "Скомпилировать сейчас", "Скомпілювати зараз")) { launchGame(psoWarmupOnly = true) },
            ui.ghost(tr("Clear cache", "Очистить кэш", "Очистити кеш"), Ui.DANGER) { clearCacheDialog() },
        ))
        col.addView(pso, ui.panelLp())
        // The game's saves live in the app's private folder: export / import / restore them here.
        saves = SavesUi(this, ui, game)
        col.addView(saves.build("04"), ui.panelLp())
        return col
    }

    /** Long side / short side of this device's screen. */
    private fun screenAspect(): Double {
        val b = windowManager.currentWindowMetrics.bounds
        return maxOf(b.width(), b.height()).toDouble() / minOf(b.width(), b.height()).coerceAtLeast(1)
    }

    private fun resolutionLabel(): String {
        val (name, w, h) = GameActivity.resolutionForHeight(renderHeight)
        val mode = live.aspectMode
        val ww = GameActivity.renderWidth(mode, h, w, screenAspect())
        if (ww == w) return "$name · $w×$h"
        return "$name · ${ww}×$h (${LiveSettings.ASPECT_LABELS[mode]})"
    }

    private fun chooseResolutionDialog() {
        val items = GameActivity.RESOLUTIONS.map { (name, w, h) -> "$name — $w×$h" }.toTypedArray()
        val current = GameActivity.RESOLUTIONS.indexOfFirst { it.third == renderHeight }
        AlertDialog.Builder(this)
            .setTitle(tr("Render resolution", "Разрешение рендера", "Роздільність рендера"))
            .setSingleChoiceItems(items, current) { dlg, which ->
                renderHeight = GameActivity.RESOLUTIONS[which].third
                resolutionBtn.text = resolutionLabel()
                savePrefs()
                refreshStatus()
                dlg.dismiss()
            }
            .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
            .show()
    }

    // ---------------------------------------------------------------- page: graphics

    private fun buildGraphicsPage(): View {
        val col = pageColumn()

        val drv = ui.panel(Ui.ACCENT2)
        drv.addView(ui.header("01", tr("Vulkan driver", "Драйвер Vulkan", "Драйвер Vulkan"), "ADRENOTOOLS"))
        driversBox = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        drv.addView(driversBox)
        drv.addView(ui.ghost(tr("Install or remove drivers: Components", "Установить или удалить драйверы — «Компоненты»",
            "Встановити або видалити драйвери — «Компоненти»")) {
            backToLibrary(LibraryActivity.TAB_COMPONENTS)
        }, ui.full(View(this), 12))
        drv.addView(ui.body(
            tr("The driver this game runs on. If it fails to load, the game starts on the system driver and the " +
                "log says why.",
                "Драйвер, на котором запускается эта игра. Если он не загрузится, игра запустится на системном — " +
                "причина будет в логе.",
                "Драйвер, на якому запускається ця гра. Якщо він не завантажиться, гра запуститься на системному — причина " +
                "буде в лозі."),
            Ui.DIM, 12f,
        ))
        col.addView(drv, ui.panelLp())

        val turbo = ui.panel(Ui.DANGER)
        turbo.addView(ui.header("02", "GPU Turbo", "KGSL"))
        val adreno = File("/dev/kgsl-3d0").exists()
        val (turboSeg, sel) = ui.segmented(LiveSettings.TURBO_LABELS, live.gpuTurbo, Ui.DANGER) { i ->
            // Not an Adreno phone: there is no KGSL device to ask (the runtime's request would only log a failure).
            live.gpuTurbo = if (adreno) i else LiveSettings.TURBO_OFF
            if (!adreno) turboSelect(LiveSettings.TURBO_OFF)
            savePrefs()
            refreshStatus()
        }
        turboSelect = sel
        liveSync += { turboSelect(live.gpuTurbo) }
        turbo.addView(turboSeg, ui.full(turboSeg, 8))
        turbo.addView(ui.body(
            tr("Adreno only (KGSL). Max clock: while the game shows frames the GPU is held at the highest clock that " +
                "heat and the battery still allow; the memory clock keeps adapting and the request ends by itself " +
                "when the game stops. Awake: the GPU never powers down and its frequency control is switched off (the " +
                "GPU Turbo of earlier versions). Both add heat, so a hot phone throttles sooner; compare with Off. " +
                "Also switchable in the game.",
                "Только Adreno (KGSL). «Макс. частота»: пока игра показывает кадры, GPU держит самую высокую частоту, " +
                "какую ещё позволяют нагрев и батарея; частота памяти подстраивается как обычно, запрос снимается " +
                "сам, когда игра останавливается. «Не спать»: GPU не выключается, управление его частотой отключено " +
                "(GPU Turbo прежних версий). Оба режима греют сильнее, и горячий телефон раньше сбросит частоты; " +
                "сравнивайте с «Выкл». Переключается и в игре.",
                "Лише Adreno (KGSL). «Макс. частота»: поки гра показує кадри, GPU тримає найвищу частоту, яку ще " +
                "дозволяють нагрів і батарея; частота пам'яті підлаштовується як зазвичай, запит знімається сам, коли гра " +
                "зупиняється. «Не спати»: GPU не вимикається, керування його частотою вимкнено (GPU Turbo попередніх " +
                "версій). Обидва режими гріють сильніше, і гарячий телефон раніше скине частоти; порівнюйте з «Вимк». " +
                "Перемикається і в грі."),
            Ui.DIM, 11f,
        ))
        if (!adreno) {
            turbo.addView(ui.body(tr("Not available: this phone's GPU is not an Adreno.",
                "Недоступно: GPU этого телефона — не Adreno.",
                "Недоступно: GPU цього телефона — не Adreno."), Ui.DIM, 11f))
        }
        col.addView(turbo, ui.panelLp())

        col.addView(buildFrameGenPanel(), ui.panelLp())

        // The engine's graphics switches moved into the game itself (gear -> "Game graphics": presets per group,
        // applied while the game runs). The user.ini editor and the Potato preset of earlier builds are gone; a
        // user.ini they left behind is still applied at every start, so it is shown here until it is removed.
        val gfx = ui.panel(Ui.ACCENT2)
        gfx.addView(ui.header("04", tr("Game graphics", "Графика игры", "Графіка гри"), tr("IN GAME", "В ИГРЕ", "У ГРІ")))
        // The presets are made of Cyberpunk 2077's engine variables (GameGraphics): only that game has them in its
        // panel. Up to 0.2.90 every game's page promised them.
        if (game.profileId == OverlayModel.PROFILE_CP2077) gfx.addView(ui.body(
            tr("Shadows, fog, reflections, lighting, anti-aliasing and effects are switched right in the game: " +
                "gear → Game graphics. Each group has presets from Off to Ultra; they change on the fly and the " +
                "choice is remembered.",
                "Тени, туман, отражения, освещение, сглаживание и эффекты переключаются прямо в игре: шестерёнка → " +
                "«Графика игры». У каждой группы пресеты от «Выкл» до «Ультра», меняются на лету, выбор запоминается.",
                "Тіні, туман, відбиття, освітлення, згладжування й ефекти перемикаються просто в грі: шестерня → «Графіка " +
                "гри». У кожної групи пресети від «Вимк» до «Ультра», змінюються на льоту, вибір запам'ятовується."),
            Ui.MUTED, 11.5f,
        ))
        // Unreal Engine 5 games: Nanite off (user, 2026-12-15), taken at the next start through the game's saved Engine.ini.
        if (game.engine == "UE5" || game.engine.startsWith("UE 5")) {
            val (naniteRow, naniteSw) = ui.toggle(LiveSettings.NANITE_OFF_TITLE, LiveSettings.NANITE_OFF_TEXT, live.naniteOff) {
                live.naniteOff = it
                live.save(this)
            }
            gfx.addView(naniteRow)
            liveSync += { if (naniteSw.isChecked != live.naniteOff) naniteSw.isChecked = live.naniteOff }
        }
        // The game's MetalFX upscaler: which implementation runs it (0.1.237); also in the in-game panel. Only for a game
        // that has run one (user, 2026-12-14): elsewhere the choice changes nothing and stays hidden.
        startMfxProbe()
        val mfxBox = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        gfx.addView(mfxBox)
        val mfxAbsent = ui.body("", Ui.DIM, 11f)
        gfx.addView(mfxAbsent)
        fun paintMfxBox() {
            val named = mfx?.upscalerNamed
            mfxBox.visibility = if (mfxRan) View.VISIBLE else View.GONE
            mfxAbsent.visibility = if (named != null && !mfxRan) View.VISIBLE else View.GONE
            mfxAbsent.text = if (named == true)
                tr("The game's files have a MetalFX upscaler, but the game has not been seen using it. The choice between " +
                    "FSR 3.1 and SGSR 2 comes here once the game runs MetalFX: turn it on in the game's graphics settings " +
                    "if it has it.",
                    "В файлах игры есть апскейлер MetalFX, но игра пока не замечена за его использованием. Выбор между " +
                        "FSR 3.1 и SGSR 2 появится здесь, когда игра запустит MetalFX: включите его в её настройках " +
                        "графики, если он там есть.",
                    "У файлах гри є апскейлер MetalFX, але гра поки не помічена за його використанням. Вибір між FSR 3.1 і " +
                        "SGSR 2 з'явиться тут, коли гра запустить MetalFX: увімкніть його в її налаштуваннях графіки, " +
                        "якщо він там є.")
            else tr("The game has no MetalFX upscaler: the choice of its implementation is not needed.",
                "У игры нет апскейлера MetalFX: выбор его реализации не нужен.",
                "У гри немає апскейлера MetalFX: вибір його реалізації не потрібен.")
        }
        mfxSync += { paintMfxBox() }
        paintMfxBox()
        mfxBox.addView(ui.label(tr("MetalFX upscaler (game)", "Апскейлер MetalFX (игры)", "Апскейлер MetalFX (гри)"), top = 8))
        // FSR 4 and its speed test are in the Debug tab (0.2.26); here FSR 4 shows as the FSR 3.1 it builds on, with a note.
        val mfxChoices = MtlfxUpscaler.choices(debugMode = false)
        fun mfxIndex() = mfxChoices.indexOf(MtlfxUpscaler.inUse(live.mtlfxUpscaler, debugMode = false)).coerceAtLeast(0)
        val (mfxSeg, setMfx) = ui.segmented(mfxChoices.map { MtlfxUpscaler.label(it) }, mfxIndex(), Ui.ACCENT2) { i ->
            live.mtlfxUpscaler = mfxChoices[i]
            live.save(this)
            liveSync.forEach { it() }
        }
        val fsr4Note = ui.body(tr("FSR 4 is on (Debug tab): FSR 3.1 plus the network.",
            "Включён FSR 4 (вкладка «Отладка»): FSR 3.1 плюс сеть.",
            "Увімкнено FSR 4 (вкладка «Налагодження»): FSR 3.1 плюс мережа."), Ui.MUTED, 11f)
        fun paintMfx() {
            setMfx(mfxIndex())
            fsr4Note.visibility = if (live.upscalerInUse() == MtlfxUpscaler.FSR4) View.VISIBLE else View.GONE
        }
        liveSync += { paintMfx() }
        mfxBox.addView(mfxSeg, ui.full(mfxSeg, 8))
        mfxBox.addView(fsr4Note)
        paintMfx()
        mfxBox.addView(ui.body(
            tr("When MetalFX is the upscaler chosen in the game's graphics menu. FSR 3.1: AMD FidelityFX Super Resolution " +
                "3.1, the higher quality and the heavier one, with sharpening. SGSR 2: Snapdragon Game Super Resolution 2 " +
                "(Qualcomm), built for phone GPUs, lighter, no sharpening. Also switchable in the game.",
                "Когда в графическом меню игры выбран апскейлер MetalFX. FSR 3.1 — AMD FidelityFX Super Resolution 3.1: " +
                "качественнее и тяжелее, с резкостью. SGSR 2 — Snapdragon Game Super Resolution 2 (Qualcomm): сделан для " +
                "GPU телефонов, легче, без резкости. Переключается и в игре.",
                "Коли в графічному меню гри вибрано апскейлер MetalFX. FSR 3.1 — AMD FidelityFX Super Resolution 3.1: " +
                "якісніший і важчий, із різкістю. SGSR 2 — Snapdragon Game Super Resolution 2 (Qualcomm): зроблений для " +
                "GPU телефонів, легший, без різкості. Перемикається і в грі."),
            Ui.DIM, 11f,
        ))
        val oldIni = File(dataDir(), "config_overrides/user.ini")
        if (oldIni.exists()) {
            val note = ui.body(tr("A user.ini from an old version was found: it is applied at every start and may conflict with the " +
                "presets.",
                "Найден user.ini от старой версии: он применяется при каждом запуске и может " +
                "спорить с пресетами.",
                "Знайдено user.ini від старої версії: він застосовується під час кожного запуску і може конфліктувати з " +
                "пресетами."), Ui.DANGER, 11.5f)
            gfx.addView(note)
            var del: View? = null
            del = ui.ghost(tr("Delete the old user.ini", "Удалить старый user.ini", "Видалити старий user.ini"), Ui.DANGER) {
                oldIni.delete()
                note.text = tr("The old user.ini was deleted.", "Старый user.ini удалён.", "Старий user.ini видалено.")
                note.setTextColor(Ui.MUTED)
                del?.visibility = View.GONE
            }
            gfx.addView(del, ui.full(View(this), 8))
        }
        addGpuFaultNote(gfx)
        col.addView(gfx, ui.panelLp())

        // Low latency and ADPF: launcher settings since 0.1.198 (the markers machlator_no_low_latency / machlator_adpf
        // are gone), also in the in-game panel, applied while the game runs.
        val pace = ui.panel(Ui.ACCENT)
        pace.addView(ui.header("05", tr("Latency and power", "Задержка и энергия", "Затримка й енергія"), "LATENCY / ADPF"))
        val (latRow, latSw) = ui.toggle(
            tr("Low latency", "Низкая задержка (Low latency)", "Низька затримка (Low latency)"),
            tr("Without frame generation, the next frame starts only when the GPU is ready to take it: faster " +
                "response, but ~6 fps less when GPU-bound. Also switchable in the game.",
                "Без генерации кадров следующий кадр начинается, только когда GPU готов его взять: отклик быстрее, но " +
                "при упоре в GPU ~6 fps меньше. Переключается и в игре.",
                "Без генерації кадрів наступний кадр починається, лише коли GPU готовий його взяти: відгук швидший, але " +
                "при впиранні в GPU ~6 fps менше. Перемикається і в грі."),
            live.lowLatency,
        ) { live.lowLatency = it; live.save(this) }
        liveSync += { if (latSw.isChecked != live.lowLatency) latSw.isChecked = live.lowLatency }
        pace.addView(latRow)
        pace.addView(ui.label(tr("ADPF (Android performance hints)", "ADPF (подсказки нагрузки Android)", "ADPF (підказки навантаження Android)"), top = 6))
        val (adpfSeg, setAdpf) = ui.segmented(LiveSettings.ADPF_LABELS, live.adpf, Ui.ACCENT2) { i ->
            live.adpf = i
            live.save(this)
        }
        liveSync += { setAdpf(live.adpf) }
        pace.addView(adpfSeg, ui.full(adpfSeg, 8))
        pace.addView(ui.body(
            tr("Android learns how much of the frame time the CPU needs and can lower core clocks while the CPU " +
                "keeps up with the GPU: less heat. Eco also asks Android to save power (Android 15+). On by " +
                "default. Also switchable in the game.",
                "Android узнаёт, сколько времени кадра нужно CPU, и может снижать частоты ядер, пока CPU успевает за " +
                "GPU: меньше нагрев. «Эконом» — ещё и просьба беречь энергию (Android 15+). По умолчанию включено. " +
                "Переключается и в игре.",
                "Android дізнається, скільки часу кадру потрібно CPU, і може знижувати частоти ядер, поки CPU встигає за " +
                "GPU: менше нагрів. «Економ» — ще й прохання берегти енергію (Android 15+). За замовчуванням увімкнено. " +
                "Перемикається і в грі."),
            Ui.DIM, 11f,
        ))
        col.addView(pace, ui.panelLp())
        return col
    }

    /**
     * shader_cache/v<N>/gpu_faults.txt: one "<tag> e<epoch> d=<driver> <context>" line per GPU fault the runtime blamed
     * on a shader. With two lines for one driver (runtime kGpuFaultStrikes) the shader runs there as an empty stub
     * and the picture is incomplete: in 0.1.176-0.1.189 the volumetric fog (cs:9e8b) was such a stub on Turnip for
     * hours unnoticed. The list is shown here with a reset. Lines of an older retry epoch still show until the next
     * game start drops them.
     */
    private fun addGpuFaultNote(panel: LinearLayout) {
        val files = shaderCacheDir().listFiles { f -> f.isDirectory && f.name.matches(Regex("v\\d+")) }
            ?.map { File(it, "gpu_faults.txt") }?.filter { it.isFile } ?: emptyList()
        val counts = LinkedHashMap<String, Int>()
        for (f in files) {
            val lines = try { f.readLines() } catch (_: Exception) { emptyList() }
            for (line in lines) {
                val parts = line.trim().split(' ')
                val tag = parts.firstOrNull() ?: continue
                if (tag.length != 15 || tag[2] != ':') continue
                val drv = parts.firstOrNull { it.startsWith("d=") }?.substring(2) ?: tr("driver not recorded", "драйвер не записан",
                    "драйвер не записано")
                val key = "$tag ($drv)"
                counts[key] = (counts[key] ?: 0) + 1
            }
        }
        if (counts.isEmpty()) return
        val stubs = counts.count { it.value >= 2 }
        val list = counts.entries.joinToString("\n") { (k, n) ->
            tr("  $k: $n faults — ", "  $k: сбоев $n — ", "  $k: збоїв $n — ") +
                if (n >= 2) tr("disabled (stub)", "отключён (заглушка)", "вимкнено (заглушка)") else tr("works, under suspicion", "работает, под подозрением",
                    "працює, під підозрою")
        }
        val note = ui.body(
            (if (stubs > 0) tr("Shaders disabled after GPU faults: the in-game picture is incomplete (for example, cs:9e8b is " +
                "the volumetric fog). ",
                "Шейдеры, отключённые после сбоев GPU: картинка в игре неполная (например, cs:9e8b — " +
                "объёмный туман). ",
                "Шейдери, вимкнені після збоїв GPU: картинка в грі неповна (наприклад, cs:9e8b — об'ємний туман). ") else tr("Shaders suspected in GPU faults. ", "Шейдеры, на которые падало подозрение при сбоях GPU. ",
                    "Шейдери, на які падала підозра під час збоїв GPU. ")) +
                tr("A reset brings them back; if a shader really crashes the GPU, it is disabled again after two " +
                    "faults.\n$list",
                    "Сброс вернёт их; если шейдер действительно роняет GPU, после двух сбоев он отключится снова.\n$list",
                    "Скидання поверне їх; якщо шейдер справді валить GPU, після двох збоїв він вимкнеться знову.\n$list"),
            if (stubs > 0) Ui.DANGER else Ui.MUTED, 11.5f,
        )
        panel.addView(note)
        var del: View? = null
        del = ui.ghost(tr("Reset the GPU fault list", "Сбросить список сбоев GPU", "Скинути список збоїв GPU"), Ui.DANGER) {
            val ok = files.all { !it.exists() || it.delete() }
            note.text = if (ok) tr("GPU fault list reset: all shaders run for real from the next start.",
                "Список сбоев GPU сброшен: все шейдеры работают по-настоящему со следующего запуска.",
                "Список збоїв GPU скинуто: усі шейдери працюють по-справжньому з наступного запуску.")
            else tr("Could not delete the GPU fault list (is the game running?).",
                "Не удалось удалить список сбоев GPU (игра запущена?).",
                "Не вдалося видалити список збоїв GPU (гру запущено?).")
            note.setTextColor(Ui.MUTED)
            if (ok) del?.visibility = View.GONE
        }
        panel.addView(del, ui.full(View(this), 8))
    }

    // ---- frame generation (LSFG) ----

    private fun lsfgDll(): File = Components.lsfgDll(this)

    private fun buildFrameGenPanel(): View {
        val fg = ui.panel(Ui.ACCENT)
        fg.addView(ui.header("03", tr("Frame generation", "Генерация кадров", "Генерація кадрів"), "LSFG / FSR 3.1"))
        fg.addView(ui.body(
            tr("Frames inserted between the game's frames, by one of two engines. LSFG (Lossless Scaling 3.1): its " +
                "shaders come from your own Lossless.dll (in the folder of the Lossless Scaling program installed " +
                "through Steam), which is not part of the app. FSR 3.1 (AMD): built in, needs no file, but works only " +
                "while the game upscales with MetalFX (that is where its motion vectors come from).",
                "Вставные кадры между кадрами игры, одним из двух движков. LSFG (Lossless Scaling 3.1): шейдеры берутся " +
                "из вашего файла Lossless.dll (папка установленной в Steam программы Lossless Scaling), в приложение " +
                "он не входит. FSR 3.1 (AMD): встроен, файл не нужен, но работает только пока игра масштабирует " +
                "картинку через MetalFX (оттуда берутся векторы движения).",
                "Вставні кадри між кадрами гри, одним із двох рушіїв. LSFG (Lossless Scaling 3.1): шейдери беруться з " +
                "вашого файлу Lossless.dll (папка встановленої в Steam програми Lossless Scaling), до застосунку він не " +
                "входить. FSR 3.1 (AMD): вбудований, файл не потрібен, але працює лише поки гра масштабує картинку через " +
                "MetalFX (звідти беруться вектори руху)."),
            Ui.MUTED, 11.5f,
        ))
        // The engine choice only for a game that has run its MetalFX upscaler (FSR 3.1 needs its motion vectors); any other
        // game gets LSFG and no choice (user, 2026-12-09 and 2026-12-14). LSFG's own settings show only while it is on.
        startMfxProbe()
        val engineBox = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        fg.addView(engineBox)
        engineBox.addView(ui.label(tr("Engine", "Движок", "Рушій")))
        lateinit var paintFg: () -> Unit
        val (engine, setEngine) = ui.segmented(LiveSettings.FG_ENGINE_LABELS, live.fgEngine.coerceIn(0, 1)) { i ->
            live.fgEngine = i
            savePrefs()
            refreshStatus()
            paintFg()
        }
        engineBox.addView(engine)
        lsfgStatusText = TextView(this).apply {
            textSize = 13f
            typeface = Ui.MEDIUM
            setPadding(0, dp(10), 0, 0)
        }
        fg.addView(lsfgStatusText)
        fg.addView(ui.ghost(tr("Lossless.dll is installed in Components", "Lossless.dll устанавливается в «Компонентах»",
            "Lossless.dll встановлюється в «Компонентах»")) {
            backToLibrary(LibraryActivity.TAB_COMPONENTS)
        }, ui.full(View(this), 10))
        fg.addView(ui.label(tr("Frame multiplier", "Множитель кадров", "Множник кадрів")))
        val (mult, setMult) = ui.segmented(LiveSettings.FRAME_GEN_LABELS,
            LiveSettings.FRAME_GEN_VALUES.indexOf(live.frameGen).coerceAtLeast(0)) { i ->
            live.frameGen = LiveSettings.FRAME_GEN_VALUES[i]
            savePrefs()
            refreshStatus()
            paintFg()
        }
        fg.addView(mult)
        val lsfgBox = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        fg.addView(lsfgBox)
        lsfgBox.addView(ui.label(tr("Motion field resolution (Flow Scale)", "Разрешение поля движения (Flow Scale)",
            "Роздільність поля руху (Flow Scale)")))
        val (flow, setFlow) = ui.segmented(LiveSettings.FG_FLOW_VALUES.map { "$it %" },
            LiveSettings.FG_FLOW_VALUES.indexOf(live.fgFlow).coerceAtLeast(0)) { i ->
            live.fgFlow = LiveSettings.FG_FLOW_VALUES[i]
            savePrefs()
        }
        lsfgBox.addView(flow)
        lsfgBox.addView(ui.label(tr("Mode", "Режим", "Режим")))
        val (perf, setPerf) = ui.segmented(listOf(tr("Performance", "Производительность", "Продуктивність"), tr("Quality", "Качество", "Якість")), if (live.fgPerformance) 0 else 1) { i ->
            live.fgPerformance = i == 0
            savePrefs()
        }
        lsfgBox.addView(perf)
        paintFg = {
            engineBox.visibility = if (mfxRan) View.VISIBLE else View.GONE
            val lsfg = LiveSettings.effectiveFgEngine(live.fgEngine, mfxRan) == LiveSettings.FG_ENGINE_LSFG
            lsfgBox.visibility = if (lsfg && live.frameGen != 0) View.VISIBLE else View.GONE
        }
        mfxSync += { paintFg() }
        liveSync += {
            setEngine(live.fgEngine.coerceIn(0, 1))
            setMult(LiveSettings.FRAME_GEN_VALUES.indexOf(live.frameGen).coerceAtLeast(0))
            setFlow(LiveSettings.FG_FLOW_VALUES.indexOf(live.fgFlow).coerceAtLeast(0))
            setPerf(if (live.fgPerformance) 0 else 1)
            paintFg()
        }
        paintFg()
        fg.addView(ui.body(tr("Smoother picture, but the response comes one game frame later, and generation takes GPU time. " +
            "The first LSFG start with a new DLL translates the shaders (a few seconds, in the background). Mode: " +
            "LSFG's performance / quality network. FSR 3.1 makes one frame per game frame (×3 works as ×2), has no " +
            "flow scale or mode, makes no frames while the game is faster than half the screen's refresh rate, and " +
            "the game's interface may shimmer over a moving background (it sees the frame with the interface). All " +
            "of this can also be switched in the game.",
            "Плавнее картинка, но отклик позже на кадр игры и генерация занимает время GPU. Первый запуск " +
            "LSFG с новым DLL транслирует шейдеры (несколько секунд, в фоне). Режим: сеть LSFG производительность / " +
            "качество. FSR 3.1 делает один кадр на кадр игры (×3 работает как ×2), у него нет Flow Scale и режима, он " +
            "не вставляет кадры, пока игра идёт быстрее половины частоты экрана, а интерфейс игры может дрожать на " +
            "движущемся фоне (он видит кадр вместе с интерфейсом). Всё это переключается и в игре.",
            "Плавніша картинка, але відгук пізніше на кадр гри, і генерація забирає час GPU. Перший запуск LSFG з новим " +
            "DLL транслює шейдери (кілька секунд, у фоні). Режим: мережа LSFG продуктивність / якість. FSR 3.1 робить один " +
            "кадр на кадр гри (×3 працює як ×2), у нього немає Flow Scale і режиму, він не вставляє кадри, поки гра йде " +
            "швидше за половину частоти екрана, а інтерфейс гри може тремтіти на рухомому тлі (він бачить кадр разом з " +
            "інтерфейсом). Усе це перемикається і в грі."),
            Ui.DIM, 11f))

        // Only for a game whose files name MTLFXFrameInterpolator (user, 2026-12-09).
        val gameFgBox = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        fg.addView(gameFgBox)
        // The game's own frame generation (its "MetalFX" setting): which generator makes the frame (0.1.201).
        gameFgBox.addView(ui.label(tr("Game frame generation (MetalFX): generator", "Генерация кадров игры (MetalFX): генератор",
            "Генерація кадрів гри (MetalFX): генератор"), top = 10))
        val (gfgSeg, setGfg) = ui.segmented(LiveSettings.GAME_FG_LABELS, LiveSettings.gameFgIndex(live.gameFgEngine),
            Ui.ACCENT2) { i ->
            live.gameFgEngine = LiveSettings.GAME_FG_CHOICES[i]
            live.save(this)
        }
        gameFgBox.addView(gfgSeg, ui.full(gfgSeg, 8))
        liveSync += { setGfg(LiveSettings.gameFgIndex(live.gameFgEngine)) }
        gameFgBox.addView(ui.body(tr("Works when Graphics → Frame Generation → MetalFX is chosen in the game. The frame is built " +
            "without the interface, between two real ones, and shown before the new one (as MetalFX does); the " +
            "game draws the interface over it itself. MetalFX: as the game intends, from the game's motion " +
            "vectors (with the MetalFX upscaler) and depth, from the camera without them. Camera: from camera " +
            "motion only (moving objects stand still). LSFG: on the frame without the interface (needs " +
            "Lossless.dll); the multiplier above can stay off. FSR 3.1: AMD's frame generation on the frame without " +
            "the interface, from the game's vectors and depth plus optical flow (with the MetalFX upscaler; " +
            "otherwise as MetalFX). Also switchable in the game.",
            "Работает, когда в игре выбрано Графика → Генерация кадров → MetalFX. Кадр строится без " +
            "интерфейса — между двумя настоящими, показывается перед новым (как в MetalFX); интерфейс игра рисует " +
            "поверх сама. MetalFX: как задумано в игре — по векторам движения игры (при апскейлере MetalFX) и " +
            "глубине, без них по камере. «Камера»: только по движению камеры (движущиеся объекты стоят). LSFG: на " +
            "кадре без интерфейса (нужен Lossless.dll); множитель выше можно оставить выключенным. FSR 3.1: генерация " +
            "кадров AMD на кадре без интерфейса, по векторам и глубине игры плюс оптический поток (при апскейлере " +
            "MetalFX; иначе как MetalFX). Переключается и в игре.",
            "Працює, коли в грі вибрано Графіка → Генерація кадрів → MetalFX. Кадр будується без інтерфейсу — між двома " +
            "справжніми, показується перед новим (як у MetalFX); інтерфейс гра малює поверх сама. MetalFX: як задумано в " +
            "грі — за векторами руху гри (з апскейлером MetalFX) і глибиною, без них за камерою. «Камера»: лише за рухом " +
            "камери (рухомі об'єкти стоять). LSFG: на кадрі без інтерфейсу (потрібен Lossless.dll); множник вище можна " +
            "залишити вимкненим. FSR 3.1: генерація кадрів AMD на кадрі без інтерфейсу, за векторами й глибиною гри плюс " +
            "оптичний потік (з апскейлером MetalFX; інакше як MetalFX). Перемикається і в грі."), Ui.DIM, 11f))

        gameFgBox.visibility = if (mfxFrameGen) View.VISIBLE else View.GONE
        mfxSync += { gameFgBox.visibility = if (mfxFrameGen) View.VISIBLE else View.GONE }
        // Only Cyberpunk 2077 (its profile) has this menu.
        if (::game.isInitialized && game.profileId == OverlayModel.PROFILE_CP2077) {
            // The game's FSR 3 frame generation: always in the game's Frame Generation menu since 0.1.243 (0.1.238-0.1.242
            // behind a launcher test switch). It needs AMD FSR 3 in Resolution Scaling (the game's own upscaler, which
            // gives the generator its sizes; always listed and the first-run default since 0.1.241).
            fg.addView(ui.label(tr("Game frame generation (FSR 3)", "Генерация кадров игры (FSR 3)", "Генерація кадрів гри (FSR 3)"), top = 10))
            fg.addView(ui.body(tr("In the game: Graphics → Resolution Scaling = AMD FSR 3, then Frame Generation = FSR 3. " +
                "With MetalFX or FSR 2 scaling the generator has no frame size and its extra frames are copies. The game " +
                "paces the two frames itself. While any frame generation runs, the screen is asked for its fastest " +
                "refresh rate if the system allows it.",
                "В игре: Графика → Масштабирование = AMD FSR 3, затем Генерация кадров = FSR 3. С MetalFX или FSR 2 " +
                "у генератора нет размера кадра, и добавленные кадры будут копиями. Кадры по времени расставляет сама " +
                "игра. Пока работает любая генерация кадров, у экрана запрашивается максимальная частота, если система " +
                "её разрешает.",
                "У грі: Графіка → Масштабування = AMD FSR 3, потім Генерація кадрів = FSR 3. З MetalFX або FSR 2 у " +
                "генератора немає розміру кадру, і додані кадри будуть копіями. Кадри в часі розставляє сама гра. Поки " +
                "працює будь-яка генерація кадрів, в екрана запитується максимальна частота, якщо система її дозволяє."), Ui.DIM, 11f))
        }
        return fg
    }

    private fun refreshLsfg() {
        if (!::lsfgStatusText.isInitialized) return
        val f = lsfgDll()
        if (f.exists()) {
            lsfgStatusText.text = tr("Lossless.dll: installed, ", "Lossless.dll: установлен, ", "Lossless.dll: встановлено, ") + sizeText(f.length())
            lsfgStatusText.setTextColor(Ui.OK)
        } else {
            lsfgStatusText.text = tr("Lossless.dll not chosen: frame generation (LSFG) is unavailable",
                "Lossless.dll не выбран — генерация кадров (LSFG) недоступна",
                "Lossless.dll не вибрано — генерація кадрів (LSFG) недоступна")
            lsfgStatusText.setTextColor(Ui.WARN)
        }
    }

    // ---- drivers ----

    private fun refreshDrivers() {
        val drivers = DriverStore.list(this)
        if (driverId.isNotEmpty() && drivers.none { it.id == driverId }) {
            driverId = DriverStore.SYSTEM_ID
            savePrefs()
        }
        if (!::driversBox.isInitialized) return  // the graphics page is not made yet: its list is filled when it is
        driversBox.removeAllViews()
        driversBox.addView(driverRow(null))
        drivers.forEach { driversBox.addView(driverRow(it)) }
        refreshStatus()
    }

    private fun driverRow(d: DriverStore.Driver?): View {
        val id = d?.id ?: DriverStore.SYSTEM_ID
        val on = id == driverId
        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = RoundDrawable(if (on) Ui.ACCENT_SOFT else Ui.SURFACE_HI, if (on) Ui.ACCENT else 0,
                if (on) dp(1).toFloat() else 0f, dp(16).toFloat())
            setPadding(dp(14), dp(12), dp(14), dp(12))
            setOnClickListener { chooseDriver(d) }
        }
        val texts = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        texts.addView(TextView(this).apply {
            text = d?.name ?: tr("System driver", "Системный драйвер", "Системний драйвер")
            setTextColor(Ui.TEXT)
            textSize = 15f
            typeface = Ui.MEDIUM
        })
        val meta = if (d == null) {
            tr("Built into the phone", "Встроен в телефон", "Вбудований у телефон")
        } else {
            listOf(d.vendor, d.driverVersion, sizeText(d.sizeBytes)).filter { it.isNotBlank() }.joinToString(" · ")
        }
        texts.addView(TextView(this).apply {
            text = meta
            setTextColor(Ui.MUTED)
            textSize = 12.5f
            setPadding(0, dp(2), 0, 0)
        })
        if (d != null && d.minApi > Build.VERSION.SDK_INT) {
            texts.addView(TextView(this).apply {
                text = tr("Needs Android API ${d.minApi}+", "Требует Android API ${d.minApi}+", "Потребує Android API ${d.minApi}+")
                setTextColor(Ui.WARN)
                textSize = 12.5f
            })
        }
        row.addView(texts, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        if (on) {
            row.addView(android.widget.ImageView(this).apply { setImageDrawable(IconDrawable(Icon.CHECK, Ui.ACCENT)) },
                LinearLayout.LayoutParams(dp(22), dp(22)))
        }
        return LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, dp(4), 0, dp(4))
            addView(row)
        }
    }

    private fun chooseDriver(d: DriverStore.Driver?) {
        driverId = d?.id ?: DriverStore.SYSTEM_ID
        savePrefs()
        refreshDrivers()
        if (d != null && d.minApi > Build.VERSION.SDK_INT) {
            Toast.makeText(this, tr("The driver needs API ${d.minApi}+, this device has ${Build.VERSION.SDK_INT}",
                "Драйвер рассчитан на API ${d.minApi}+, у вас ${Build.VERSION.SDK_INT}",
                "Драйвер розрахований на API ${d.minApi}+, у вас ${Build.VERSION.SDK_INT}"), Toast.LENGTH_LONG).show()
        }
    }

    // ---------------------------------------------------------------- page: system

    private fun buildSystemPage(): View {
        val col = pageColumn()
        val p = prefs()

        val access = ui.panel(Ui.DANGER)
        access.addView(ui.header("01", tr("File access", "Доступ к файлам", "Доступ до файлів"), "STORAGE"))
        permStatusText = ui.body("", Ui.TEXT, 12.5f)
        access.addView(permStatusText)
        permButton = ui.ghost(tr("Grant all-files access", "Выдать доступ ко всем файлам", "Надати доступ до всіх файлів"), Ui.DANGER) { requestAllFilesAccess() }
        access.addView(permButton, ui.full(View(this), 10))
        // Shown only while access is missing (the launcher's Settings page has the switch too).
        if (!Environment.isExternalStorageManager()) col.addView(access, ui.panelLp())

        // A game from a PC: where it comes from and the phone's cache of it (the same setting as in "Games from a PC").
        if (this.game.isNet) {
            val net = ui.panel(Ui.ACCENT)
            net.addView(ui.header("02", tr("Game from a PC", "Игра с ПК", "Гра з ПК"), "NETWORK"))
            val host = NetHosts.find(this, this.game.netHost)
            net.addView(ui.stat(tr("PC", "ПК", "ПК"), host?.let { "${it.name} (${it.addr})" } ?: this.game.netHost, Ui.TEXT))
            net.addView(ui.stat(tr("Cache folder", "Папка кэша", "Папка кешу"), GameLibrary.netCacheDir(this, this.game.id).absolutePath, Ui.TEXT))
            net.addView(NetHosts.cacheSizeBlock(this, ui))
            col.addView(net, ui.panelLp())
        }

        val ingame = ui.panel(Ui.ACCENT2)
        ingame.addView(ui.header("03", tr("In game", "В игре", "У грі"), "HUD / PAD"))
        ingame.addView(ui.label(tr("HUD over the game", "HUD поверх игры", "HUD поверх гри"), top = 0))
        val (hud, setHud) = ui.segmented(LiveSettings.HUD_LABELS, live.hudMode) { i ->
            live.hudMode = i
            live.save(this)
        }
        ingame.addView(hud)
        ingame.addView(ui.body(tr("Compact (default): frames per second and the frame time. Detailed: also CPU / GPU / RAM load, temperatures and the shader compiler. Its place, opacity and size: in the game, gear → HUD.",
                "Компактный (по умолчанию) — кадры в секунду и время кадра. Подробный — ещё нагрузка CPU / GPU / ОЗУ, температуры и компилятор шейдеров. Положение, прозрачность и размер — в игре: шестерёнка → HUD.",
                "Компактний (за замовчуванням) — кадри за секунду і час кадру. Докладний — ще навантаження CPU / GPU / " +
                "ОЗП, температури й компілятор шейдерів. Розташування, прозорість і розмір — у грі: шестерня → HUD."),
            Ui.DIM, 11f))
        ingame.addView(ui.divider())
        val (padRow, padSw) = ui.toggle(tr("Touch controls", "Сенсорное управление", "Сенсорне керування"),
            tr("On-screen controls. A USB / Bluetooth controller is picked up automatically and hides the " +
                "on-screen one.",
                "Экранное управление. Контроллер по USB / Bluetooth подхватывается сам и скрывает экранное.",
                "Екранне керування. Контролер через USB / Bluetooth підхоплюється сам і ховає екранне."),
            live.padEnabled) { live.padEnabled = it; live.save(this) }
        ingame.addView(padRow)
        // Also in the game, on the panel's Profile page; here for a start that it would keep from getting that far.
        if (this.game.profileId == OverlayModel.PROFILE_POE) {
            val (ownRow, ownSw) = ui.toggle(LiveSettings.OWN_GAMEPAD_TITLE, LiveSettings.OWN_GAMEPAD_TEXT, live.ownGamepad) {
                live.ownGamepad = it
                live.save(this)
            }
            ingame.addView(ownRow)
            liveSync += { if (ownSw.isChecked != live.ownGamepad) ownSw.isChecked = live.ownGamepad }
        }
        // The list is read from disk each time: the game process (editor, in-game panel) changes it too.
        var controlProfiles = ControlStore.load(this)
        lateinit var padBlock: ControlProfilesBlock
        padBlock = ControlProfilesBlock(this, ui, { controlProfiles }, onChanged = {}, onEdit = null,
            // A layout as a JSON file, through the system's file picker (the clipboard works in the game as well).
            onExportFile = { name, text ->
                layoutExportText = text
                startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = "application/json"
                    putExtra(Intent.EXTRA_TITLE, name)
                }, REQ_EXPORT_LAYOUT)
            },
            onImportFile = {
                onLayoutFile = { text ->
                    // The list as it is on disk now: the game may have changed it since this screen was built.
                    controlProfiles = ControlStore.load(this)
                    padBlock.importText(text)
                }
                startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = "*/*"
                }, REQ_IMPORT_LAYOUT)
            })
        ingame.addView(padBlock.root)
        val (sens, sensBar) = ui.slider(tr("Look sensitivity (swipe, mouse stick)", "Чувствительность обзора (свайп, стик мыши)",
            "Чутливість огляду (свайп, стік миші)"),
            LiveSettings.LOOK_SENS_MIN, LiveSettings.LOOK_SENS_MAX, live.lookSens, { "$it %" },
            onChange = { live.lookSens = it },
            onDone = { live.save(this) },
            step = 10,
        )
        ingame.addView(sens)
        ingame.addView(ui.label(tr("Cursor in keyboard-and-mouse layouts", "Курсор в раскладках «клавиатура и мышь»",
            "Курсор у розкладках «клавіатура і миша»"), top = 4))
        val (pointerSpeed, pointerSpeedBar) = ui.slider(tr("Pointer speed", "Скорость стрелки", "Швидкість стрілки"),
            LiveSettings.LOOK_SENS_MIN, LiveSettings.LOOK_SENS_MAX, live.pointerSpeed, { "$it %" },
            onChange = { live.pointerSpeed = it },
            onDone = { live.save(this) },
            step = 10,
        )
        pointerSpeed.visibility = if (live.pointerMouse) View.VISIBLE else View.GONE
        val (pointer, setPointer) = ui.segmented(LiveSettings.POINTER_LABELS, if (live.pointerMouse) 1 else 0) { i ->
            live.pointerMouse = i == 1
            live.save(this)
            pointerSpeed.visibility = if (live.pointerMouse) View.VISIBLE else View.GONE
        }
        ingame.addView(pointer)
        ingame.addView(pointerSpeed)
        ingame.addView(ui.body(tr("Touch: the cursor is under the finger. Mouse: the finger steers a pointer on the screen, as on a " +
            "laptop's trackpad; handy in strategy games.",
            "Тач: курсор под пальцем. Мышь: палец ведёт стрелку по экрану, как на тачпаде ноутбука; удобно в стратегиях.",
            "Тач: курсор під пальцем. Миша: палець веде стрілку екраном, як на тачпаді ноутбука; зручно в стратегіях."),
            Ui.DIM, 11f))
        ingame.addView(ui.label(tr("Auto-hide when not touched", "Автоскрытие без касаний", "Автоприховування без дотиків"), top = 4))
        val (hide, setHide) = ui.segmented(LiveSettings.AUTO_HIDE_LABELS,
            LiveSettings.AUTO_HIDE_SECONDS.indexOf(live.padAutoHideSec).coerceAtLeast(0)) { i ->
            live.padAutoHideSec = LiveSettings.AUTO_HIDE_SECONDS[i]
            live.save(this)
        }
        ingame.addView(hide)
        val (opacity, opacityBar) = ui.slider(tr("Opacity", "Непрозрачность", "Непрозорість"), 20, 100, live.padOpacity, { "$it %" },
            onChange = { live.padOpacity = it },
            onDone = { live.save(this) },
            step = 5,
        )
        ingame.addView(opacity)
        ingame.addView(ui.body(tr("Hidden buttons keep working: the first touch both presses them and brings them back. The gear at " +
            "the top of the screen opens the settings right in the game: the layout editor, the size of the controls, " +
            "vibration and gyroscope aiming are there.",
            "Скрытые кнопки продолжают работать: первое касание и нажимает, и возвращает их на экран. " +
            "Шестерёнка у верхнего края экрана открывает настройки прямо в игре: там редактор раскладки, размер элементов, " +
            "вибрация и прицеливание гироскопом.",
            "Сховані кнопки працюють далі: перший дотик і натискає, і повертає їх на екран. Шестерня біля верхнього краю " +
            "екрана відкриває налаштування просто в грі: там редактор розкладки, розмір елементів, вібрація і прицілювання " +
            "гіроскопом."), Ui.DIM, 11f))
        liveSync += {
            setHud(live.hudMode)
            if (padSw.isChecked != live.padEnabled) padSw.isChecked = live.padEnabled
            controlProfiles = ControlStore.load(this)
            padBlock.refresh()
            syncBar(sensBar, ui.sliderProgress(live.lookSens, LiveSettings.LOOK_SENS_MIN, LiveSettings.LOOK_SENS_MAX, 10))
            setPointer(if (live.pointerMouse) 1 else 0)
            pointerSpeed.visibility = if (live.pointerMouse) View.VISIBLE else View.GONE
            syncBar(pointerSpeedBar, ui.sliderProgress(live.pointerSpeed, LiveSettings.LOOK_SENS_MIN, LiveSettings.LOOK_SENS_MAX, 10))
            setHide(LiveSettings.AUTO_HIDE_SECONDS.indexOf(live.padAutoHideSec).coerceAtLeast(0))
            syncBar(opacityBar, ui.sliderProgress(live.padOpacity, 20, 100, 5))
        }
        col.addView(ingame, ui.panelLp())

        val ram = ui.panel(Ui.DANGER)
        ram.addView(ui.header("04", tr("Memory for the game", "Память для игры", "Пам'ять для гри"), "RAM"))
        val (ramSeg, _) = ui.segmented(GAME_RAM_LABELS, GAME_RAM_OPTIONS_MB.indexOf(gameRamMb).coerceAtLeast(0)) { i ->
            gameRamMb = GAME_RAM_OPTIONS_MB[i]
            savePrefs()
            refreshStatus()
        }
        ram.addView(ramSeg)
        ram.addView(ui.body(
            tr("How much memory the game may use. Below 10 GB the game turns on its low-memory mode (shorter " +
                "resource cache, less vegetation, fewer people and cars). On top of that the texture detail is " +
                "capped: 8 GB at most Medium, 6 GB at most Low, 4 GB one step below Low (each step needs about 4 " +
                "times less memory for large textures; the in-game menu keeps showing your choice), and the ray " +
                "tracing BLAS cache gets 700 / 525 / 350 MiB. Render targets, geometry and the game's CPU memory " +
                "do not depend on it. Auto: the phone's own RAM (below 10 GB the limits of the nearest value " +
                "apply). Applies when the game starts.",
                "Сколько памяти может занимать игра. Меньше 10 ГБ — игра включает свой режим нехватки памяти " +
                "(короче кэш ресурсов, реже растительность, толпа и машины). Сверх этого ограничивается " +
                "детализация текстур: 8 ГБ — не выше «Среднего», 6 ГБ — не выше «Низкого», 4 ГБ — ещё на ступень " +
                "ниже «Низкого» (каждая ступень — примерно в 4 раза меньше памяти на крупные текстуры; меню игры " +
                "по-прежнему показывает ваш выбор), а кэш BLAS трассировки лучей получает 700 / 525 / 350 МиБ. " +
                "Рендер-таргеты, геометрия и память игры на CPU от настройки не зависят. «Авто» — память телефона " +
                "(меньше 10 ГБ — ограничения ближайшего значения). Применяется при запуске игры.",
                "Скільки пам'яті може займати гра. Менше 10 ГБ — гра вмикає свій режим нестачі пам'яті (коротший кеш " +
                "ресурсів, рідша рослинність, натовп і машини). Понад це обмежується деталізація текстур: 8 ГБ — не вище " +
                "«Середнього», 6 ГБ — не вище «Низького», 4 ГБ — ще на сходинку нижче «Низького» (кожна сходинка — " +
                "приблизно в 4 рази менше пам'яті на великі текстури; меню гри й далі показує ваш вибір), а кеш BLAS " +
                "трасування променів отримує 700 / 525 / 350 МіБ. Рендер-таргети, геометрія і пам'ять гри на CPU від " +
                "налаштування не залежать. «Авто» — пам'ять телефона (менше 10 ГБ — обмеження найближчого значення). " +
                "Застосовується під час запуску гри."),
            Ui.DIM, 11f,
        ))
        // The budgets behind this setting are Cyberpunk 2077's (its profile patches the texture detail and the ray
        // tracing cache); another game would only be told a smaller machine.
        if (this.game.profileId == MachlatorJni.PROFILE_CP2077) col.addView(ram, ui.panelLp()) else gameRamMb = 0

        val cpu = ui.panel(Ui.ACCENT)
        cpu.addView(ui.header("05", tr("CPU cores", "Ядра CPU", "Ядра CPU"), "AFFINITY"))
        val cpuStatus = ui.body("", Ui.TEXT, 12f)
        fun cpuText() { cpuStatus.text = tr("Cores available to the game: ${live.cpuSummary()}", "Игре доступны ядра: ${live.cpuSummary()}",
            "Грі доступні ядра: ${live.cpuSummary()}") }
        cpuText()
        cpu.addView(cpuStatus)
        val (grid, repaintCores) = ui.chips(LiveSettings.coreLabels(), 4, isOn = { live.coreEnabled(it) }) { i ->
            if (live.toggleCore(i)) { live.save(this); cpuText() }
            else Toast.makeText(this, tr("At least one core must stay on", "Должно остаться хотя бы одно ядро", "Має залишитися хоча б одне ядро"), Toast.LENGTH_SHORT).show()
        }
        cpu.addView(grid, ui.full(View(this), 8))
        cpu.addView(ui.ghost(tr("All cores", "Все ядра", "Усі ядра"), Ui.ACCENT2) {
            live.cpuMask = 0L
            live.save(this)
            cpuText()
            repaintCores()
        }, ui.full(View(this), 8))
        cpu.addView(ui.body(tr("All by default. The game does not use disabled cores (none of its threads). The clock shown is " +
            "the core's maximum. Also changeable in the game.",
            "По умолчанию — все. Отключённые ядра игра не использует (все её потоки). Частота — " +
            "максимум ядра. Меняется и в игре.",
            "За замовчуванням — усі. Вимкнені ядра гра не використовує (усі її потоки). Частота — максимум ядра. " +
            "Змінюється і в грі."), Ui.DIM, 11f))
        liveSync += { cpuText(); repaintCores() }
        col.addView(cpu, ui.panelLp())

        // HDR10 output (off by default): with it on the game may switch the window to HDR10. On a Motorola edge 70 max
        // that window showed Cyberpunk 2077 dark grey without colours; off, the game's HDR frame is tone-mapped to SDR.
        val hdr = ui.panel(Ui.ACCENT)
        hdr.addView(ui.header("", "HDR", "HDR10"))
        val (hdrRow, hdrSw) = ui.toggle(tr("HDR output (test)", "Вывод HDR (проверка)", "Виведення HDR (перевірка)"),
            tr("The game may turn the screen to HDR10 if the phone supports it. On some phones the picture turns dark " +
                "grey without colours; then turn this off. Off: the game's HDR picture is converted to normal (SDR).",
                "Игра может включить на экране HDR10, если телефон его поддерживает. На некоторых телефонах картинка " +
                    "становится тёмно-серой без цветов — тогда выключите. Выключено: HDR-картинка игры переводится в обычную (SDR).",
                "Гра може ввімкнути на екрані HDR10, якщо телефон його підтримує. На деяких телефонах картинка стає " +
                    "темно-сірою без кольорів — тоді вимкніть. Вимкнено: HDR-картинка гри переводиться у звичайну (SDR)."),
            live.hdrOutput) { live.hdrOutput = it; live.save(this) }
        hdr.addView(hdrRow)
        liveSync += { if (hdrSw.isChecked != live.hdrOutput) hdrSw.isChecked = live.hdrOutput }
        col.addView(hdr, ui.panelLp())

        // A game from the Mac App Store checks its receipt at start (Apple's scheme: the receipt is signed for the
        // network address of the Mac it was downloaded on) and quits at once when it does not match (exit 173).
        appStoreBox = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        col.addView(appStoreBox, ui.panelLp())
        refreshAppStoreBox()

        // A game that bundles the Steam API: "Steam DRM-free" bypasses the ownership check by pretending SteamAPI_Init
        // succeeded. Shown for any game with steam_api.bundle / libsteam_api.dylib / steam_appid.txt, not only Steam installs.
        if (hasSteamApi()) {
            val steam = ui.panel(Ui.ACCENT)
            steam.addView(ui.header("", "Steam", "DRM-FREE"))
            val (row, _) = ui.toggle(tr("Steam DRM-free", "Steam без DRM", "Steam без DRM"),
                tr("On: the game believes Steam is running and starts offline without the Steam client. " +
                    "Achievements and multiplayer are not available. Off: the game's own check decides (some games refuse to start).",
                    "Вкл.: игра считает, что Steam запущен, и стартует офлайн без клиента Steam. " +
                    "Достижения и мультиплеер недоступны. Выкл.: решает проверка самой игры (некоторые отказываются запускаться).",
                    "Увімк.: гра вважає, що Steam запущено, і стартує офлайн без клієнта Steam. " +
                    "Досягнення і мультиплеєр недоступні. Вимк.: вирішує перевірка самої гри (деякі відмовляються запускатися)."),
                steamDrmFree) { steamDrmFree = it; savePrefs() }
            steam.addView(row)
            col.addView(steam, ui.panelLp())
        }

        // Only for a game that ships the Discord SDK next to its executable (Palworld: libdiscord_partner_sdk.dylib).
        val discordLib = discordSdkLibrary()
        if (discordLib != null) {
            val discord = ui.panel(Ui.ACCENT)
            discord.addView(ui.header("", "Discord", "SDK"))
            val (row, _) = ui.toggle(tr("Disable Discord SDK", "Отключить Discord SDK", "Вимкнути Discord SDK"),
                tr("The game's $discordLib is replaced by an offline stub: no Discord connection, no Discord threads " +
                    "(the real library aborted Palworld). Off: the game's own library runs.",
                    "$discordLib игры заменяется офлайн-заглушкой: без подключения к Discord и без его потоков " +
                    "(настоящая библиотека роняла Palworld). Выключено — работает библиотека игры.",
                    "$discordLib гри замінюється офлайн-заглушкою: без підключення до Discord і без його потоків (справжня " +
                    "бібліотека валила Palworld). Вимкнено — працює бібліотека гри."),
                discordStub) { discordStub = it; savePrefs() }
            discord.addView(row)
            col.addView(discord, ui.panelLp())
        }

        val about = ui.panel(Ui.DIM)
        about.addView(ui.header("06", tr("About", "О программе", "Про програму"), "BUILD"))
        about.addView(ui.stat(tr("Version", "Версия", "Версія"), appVersion(), Ui.TEXT))
        about.addView(ui.stat(tr("Package", "Пакет", "Пакет"), packageName, Ui.TEXT))
        about.addView(ui.stat(tr("Device", "Устройство", "Пристрій"), "${Build.MANUFACTURER} ${Build.MODEL}", Ui.TEXT))
        about.addView(ui.stat("Android", "${Build.VERSION.RELEASE} (SDK ${Build.VERSION.SDK_INT})", Ui.TEXT))
        about.addView(ui.stat("SoC", SocNames.display(), Ui.TEXT))
        about.addView(ui.stat("CPU", LiveSettings.coreClassesText(), Ui.TEXT))
        if (DEVICE_RAM_MB > 0) {
            about.addView(ui.stat("RAM", String.format(Locale.US, tr("%.1f GB", "%.1f ГБ", "%.1f ГБ"), DEVICE_RAM_MB / 1024.0), Ui.TEXT))
        }
        col.addView(about, ui.panelLp())
        return col
    }

    private fun syncBar(bar: SeekBar, progress: Int) {
        if (bar.progress != progress) bar.progress = progress
    }

    // ---------------------------------------------------------------- page: debug

    private fun buildDebugPage(): View {
        val col = pageColumn()

        val master = ui.panel(Ui.DANGER)
        master.addView(ui.header("01", tr("Debug mode", "Режим отладки", "Режим налагодження"), "DEBUG"))
        master.addView(ui.toggle(
            tr("Apply debug settings", "Применять отладочные параметры", "Застосовувати налагоджувальні параметри"),
            tr("Off: the game starts clean, with no time limit, no TU_DEBUG / TU_AUTOTUNE / IR3 flags, no debug " +
                "logs, shader debugging or performance diagnostics. The values below stay saved.",
                "Выкл — игра запускается чисто: без лимита времени, без флагов TU_DEBUG / TU_AUTOTUNE / IR3, без " +
                "debug-логов, отладки шейдеров и диагностики производительности. Сами значения ниже сохраняются.",
                "Вимк — гра запускається чисто: без ліміту часу, без прапорців TU_DEBUG / TU_AUTOTUNE / IR3, без " +
                "debug-логів, налагодження шейдерів і діагностики продуктивності. Самі значення нижче зберігаються."),
            debugMode,
        ) { on ->
            debugMode = on
            live.debugMode = on  // FSR 4 applies only in debug mode
            debugBody.visibility = if (on) View.VISIBLE else View.GONE
            savePrefs()
            refreshStatus()
            liveSync.forEach { it() }
        }.first)
        col.addView(master, ui.panelLp())

        debugBody = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = if (debugMode) View.VISIBLE else View.GONE
        }
        col.addView(debugBody)

        val run = ui.panel(Ui.ACCENT)
        run.addView(ui.header("02", tr("Diagnostic run", "Диагностический прогон", "Діагностичний прогін"), "SIGALRM"))
        val limits = listOf(0, 15, 30)
        val (seg, _) = ui.segmented(listOf(tr("No limit", "Без лимита", "Без ліміту"), tr("15 s", "15 с", "15 с"), tr("30 s", "30 с", "30 с")), limits.indexOf(alarmSec).coerceAtLeast(0)) { i ->
            alarmSec = limits[i]
            savePrefs()
            refreshStatus()
        }
        run.addView(seg)
        run.addView(ui.body(tr("15 / 30 sec: the game quits by itself on the timer and writes a report to the log.",
            "15 / 30 сек — игра сама завершается по таймеру и пишет отчёт в лог.",
            "15 / 30 сек — гра сама завершується за таймером і пише звіт у лог."), Ui.DIM, 11f))
        debugBody.addView(run, ui.panelLp())

        val diag = ui.panel(Ui.ACCENT2)
        diag.addView(ui.header("03", tr("Logs and diagnostics", "Логи и диагностика", "Логи й діагностика"), "DIAG"))
        diag.addView(ui.toggle(tr("Performance diagnostics", "Диагностика производительности", "Діагностика продуктивності"),
            tr("Frame GPU profile (GPU top), driver shader statistics and ir3 dumps in the log. Needed to " +
                "analyse logs; it has some overhead.",
                "GPU-профиль кадра (GPU top), статистика шейдеров драйвера и дампы ir3 в логе. Нужна для анализа " +
                "логов; у неё есть накладные расходы.",
                "GPU-профіль кадру (GPU top), статистика шейдерів драйвера і дампи ir3 в лозі. Потрібна для аналізу логів; " +
                "має накладні витрати."), perfDiag) {
            perfDiag = it; savePrefs(); refreshStatus()
        }.first)
        diag.addView(ui.toggle(tr("Verbose debug logs", "Подробные Debug-логи", "Докладні Debug-логи"), tr("MLR_LOGD: many more lines in the log", "MLR_LOGD: заметно больше строк в логе",
            "MLR_LOGD: помітно більше рядків у лозі"), debugLog) {
            debugLog = it; savePrefs(); refreshStatus()
        }.first)
        diag.addView(ui.toggle(tr("Shader debugging", "Отладка шейдеров", "Налагодження шейдерів"),
            tr("AIR dump of all stubs and a purple screen-output test", "Дамп AIR всех заглушек и фиолетовый тест вывода на экран",
                "Дамп AIR усіх заглушок і фіолетовий тест виводу на екран"), shaderDebug) {
            shaderDebug = it; savePrefs(); refreshStatus()
        }.first)
        diag.addView(ui.toggle(tr("GPU breadcrumbs", "GPU breadcrumbs", "GPU breadcrumbs"),
            tr("For GPU crashes (DEVICE_LOST): marks every pass, dispatch and draw on the GPU, so the log names the one " +
                "that crashed and its buffers. Slower. Only this switch turns them on: starting again after a crash " +
                "does not.",
                "Для падений GPU (DEVICE_LOST): метка после каждого прохода, dispatch и draw, и лог называет тот, на " +
                "котором GPU упал, и его буферы. Медленнее. Включает их только этот переключатель: повторный запуск " +
                "после падения их не включает.",
                "Для падінь GPU (DEVICE_LOST): мітка після кожного проходу, dispatch і draw, і лог називає той, на якому " +
                "GPU впав, і його буфери. Повільніше. Вмикає їх лише цей перемикач: повторний запуск після падіння їх не " +
                "вмикає."),
            gpuBreadcrumbs) {
            gpuBreadcrumbs = it; savePrefs(); refreshStatus()
        }.first)
        val (waitRow, waitSw) = ui.toggle(tr("Wait for shader compiles", "Ждать сборки шейдеров", "Чекати збирання шейдерів"),
            tr("Normally what the game draws for the first time is compiled in the background and appears a moment later. On: the " +
                "frame stands still until it is compiled. To compare, or if something stays missing. Also switchable in the game.",
                "Обычно то, что игра рисует впервые, собирается в фоне и появляется чуть позже. Вкл — кадр стоит, пока оно не " +
                    "соберётся. Для сравнения, или если что-то так и не появилось. Переключается и в игре.",
                "Зазвичай те, що гра малює вперше, збирається у фоні й з'являється трохи пізніше. Увімк — кадр стоїть, доки воно " +
                    "не збереться. Для порівняння, або якщо щось так і не з'явилося. Перемикається і в грі."),
            live.waitForShaders) {
            live.waitForShaders = it; live.save(this); refreshStatus()
        }
        diag.addView(waitRow)
        liveSync += { if (waitSw.isChecked != live.waitForShaders) waitSw.isChecked = live.waitForShaders }
        diag.addView(ui.label(tr("Split large indexed draws", "Разбивать большие indexed draw", "Розбивати великі indexed draw")))
        val splitModes = listOf(MachlatorJni.SPLIT_DRAWS_AUTO, MachlatorJni.SPLIT_DRAWS_OFF, MachlatorJni.SPLIT_DRAWS_ON)
        val (splitSeg, _) = ui.segmented(listOf(tr("Auto", "Авто", "Авто"), tr("Off", "Выкл", "Вимк"), tr("On", "Вкл", "Увімк")),
            splitModes.indexOf(splitDraws).coerceAtLeast(0)) { i ->
            splitDraws = splitModes[i]; savePrefs(); refreshStatus()
        }
        diag.addView(splitSeg)
        diag.addView(ui.body(tr("For DEVICE_LOST on Adreno 830 (Snapdragon 8 Elite): an indexed draw of more than 6144 " +
            "indices goes to the GPU in pieces with a wait between them. Auto turns it on for Turnip on Adreno 830 only; " +
            "On turns it on with any driver, Qualcomm's included. Slightly slower.",
            "Для DEVICE_LOST на Adreno 830 (Snapdragon 8 Elite): indexed draw больше 6144 индексов уходит на GPU " +
            "частями с ожиданием между ними. «Авто» включает это только для Turnip на Adreno 830; «Вкл» — на любом " +
            "драйвере, в том числе Qualcomm. Немного медленнее.",
            "Для DEVICE_LOST на Adreno 830 (Snapdragon 8 Elite): indexed draw понад 6144 індекси йде на GPU частинами з " +
            "очікуванням між ними. «Авто» вмикає це лише для Turnip на Adreno 830; «Увімк» — на будь-якому драйвері, " +
            "зокрема Qualcomm. Трохи повільніше."), Ui.DIM, 11f))
        debugBody.addView(diag, ui.panelLp())

        val tu = ui.panel(Ui.ACCENT)
        tu.addView(ui.header("04", "Turnip / ir3", "MESA"))
        tu.addView(ui.body(tr("Environment variables of the Mesa Turnip driver. Proprietary Qualcomm drivers ignore them; old " +
            "Turnip builds skip flags they do not know.",
            "Переменные окружения драйвера Mesa Turnip. Проприетарные драйверы Qualcomm их игнорируют; " +
            "старые сборки Turnip незнакомые флаги пропускают.",
            "Змінні оточення драйвера Mesa Turnip. Пропрієтарні драйвери Qualcomm їх ігнорують; старі збірки Turnip " +
            "незнайомі прапорці пропускають."), Ui.MUTED, 11.5f))
        tuDebugValue = TextView(this).apply {
            setTextColor(Ui.ACCENT2)
            textSize = 13f
            typeface = Ui.MEDIUM
        }
        val tuField = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = dp(48)
            background = RoundDrawable(Ui.BG_DEEP, Ui.LINE, dp(1).toFloat(), dp(12).toFloat())
            setPadding(dp(12), dp(10), dp(12), dp(10))
            addView(tuDebugValue, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(TextView(this@MainActivity).apply {
                text = "▾"
                setTextColor(Ui.MUTED)
                textSize = 15f
                setPadding(dp(10), 0, 0, 0)
            })
            ui.tappable(this, 12f)
            ui.once(this) { chooseTuDebugDialog() }
        }
        tu.addView(tuField, ui.full(View(this), 10))
        tu.addView(ui.body(tr("Tap the field to choose the flags.", "Нажмите на поле, чтобы выбрать флаги.",
            "Натисніть на поле, щоб вибрати прапорці."), Ui.DIM, 11f))
        tu.addView(ui.label(tr("Extra TU_DEBUG flags (comma-separated)", "Дополнительные флаги TU_DEBUG (через запятую)",
            "Додаткові прапорці TU_DEBUG (через кому)"), top = 14))
        tuDebugExtra = ui.input(prefs().getString(LogStorage.KEY_TU_DEBUG_EXTRA, "") ?: "")
        tuDebugExtra.hint = tr("e.g. flag1,flag2", "напр. flag1,flag2", "напр. flag1,flag2")
        tuDebugExtra.addTextChangedListener(object : TextWatcher {
            override fun beforeTextChanged(s: CharSequence?, a: Int, b: Int, c: Int) {}
            override fun onTextChanged(s: CharSequence?, a: Int, b: Int, c: Int) {}
            override fun afterTextChanged(s: Editable?) { refreshTuDebug() }
        })
        tu.addView(tuDebugExtra)
        tu.addView(ui.ghost(tr("Reset", "Сбросить", "Скинути"), Ui.DANGER) {
            tuFlags.clear()
            tuDebugExtra.setText("")
            refreshTuDebug()
            savePrefs()
        }, ui.full(View(this), 8))
        tu.addView(ui.label(tr("TU_AUTOTUNE_ALGO: sysmem / GMEM per render pass", "TU_AUTOTUNE_ALGO — sysmem / GMEM по рендер-пассам",
            "TU_AUTOTUNE_ALGO — sysmem / GMEM за рендер-пасами"), Ui.ACCENT, 11f, top = 14))
        tuAutotuneBtn = ui.ghost(autotuneButtonLabel(), Ui.ACCENT) { chooseAutotuneDialog() }
        tu.addView(tuAutotuneBtn, ui.full(View(this), 0))
        tu.addView(ui.body(tr("profiled times every pass on the GPU in both modes and keeps the faster one. The sysmem / gmem " +
            "flags of TU_DEBUG override this choice.",
            "profiled меряет время GPU каждого пасса в обоих режимах и оставляет быстрый. Флаги " +
            "sysmem / gmem в TU_DEBUG перекрывают этот выбор.",
            "profiled вимірює час GPU кожного пасу в обох режимах і залишає швидший. Прапорці sysmem / gmem у TU_DEBUG " +
            "перекривають цей вибір."), Ui.DIM, 11f))
        tu.addView(ui.label(tr("IR3_SHADER_DEBUG: the ir3 shader compiler", "IR3_SHADER_DEBUG — компилятор шейдеров ir3",
            "IR3_SHADER_DEBUG — компілятор шейдерів ir3"), Ui.ACCENT, 11f, top = 14))
        ir3DebugBtn = ui.ghost(ir3DebugButtonLabel(), Ui.ACCENT) { chooseIr3DebugDialog() }
        tu.addView(ir3DebugBtn, ui.full(View(this), 0))
        tu.addView(ui.body(tr("With a value set, a separate pipeline cache file is used: the first start compiles the shaders " +
            "again.",
            "Со значением используется свой файл кэша пайплайнов: первый запуск компилирует шейдеры " +
            "заново.",
            "Зі значенням використовується свій файл кешу пайплайнів: перший запуск компілює шейдери заново."), Ui.DIM, 11f))
        refreshTuDebug()
        debugBody.addView(tu, ui.panelLp())

        // GPU diagnostics and experiments (2026-12-08 clean-up: the old-code-path A/B switches, the thread policy
        // experiments, robustImageAccess off, the object life cycle test and the texture garbage hunt switches were
        // retired; marker files next to the game folder became the switches below).
        val gpu = ui.panel(Ui.ACCENT2)
        gpu.addView(ui.header("05", tr("GPU diagnostics", "Диагностика GPU", "Діагностика GPU"), "GPU"))
        gpu.addView(ui.body(tr("For hunting picture errors and GPU crashes. Each one makes frames slower. Leave them " +
            "off for normal play. Applied at the next game start.",
            "Для поиска ошибок картинки и падений GPU. Каждый замедляет кадры. Для обычной игры оставьте " +
            "выключенными. Применяются при следующем запуске игры.",
            "Для пошуку помилок картинки й падінь GPU. Кожен сповільнює кадри. Для звичайної гри залиште вимкненими. " +
            "Застосовуються під час наступного запуску гри."), Ui.MUTED, 11.5f))
        fun flagToggle(panel: LinearLayout, bit: Int, title: String, text: String) {
            panel.addView(ui.toggle(title, text, abFlags and bit != 0) { on ->
                abFlags = if (on) abFlags or bit else abFlags and bit.inv()
                savePrefs(); refreshStatus()
            }.first)
        }
        flagToggle(gpu, MachlatorJni.EXP_SYNC_FULL_BLIT, tr("Full barrier after every copy", "Полный барьер после каждого копирования",
            "Повний бар'єр після кожного копіювання"),
            tr("A full GPU barrier at every blit / copy and at every render pass start. If an artifact goes away, " +
                "the cause is missing synchronization.",
                "Полный барьер GPU на каждом blit / копировании и в начале каждого прохода рендера. Если артефакт " +
                "пропал — причина в недостающей синхронизации.",
                "Повний бар'єр GPU на кожному blit / копіюванні і на початку кожного проходу рендера. Якщо артефакт зник — " +
                "причина в бракуючій синхронізації."))
        flagToggle(gpu, MachlatorJni.EXP_BARRIERS_ALL, tr("Full barriers everywhere", "Полные барьеры везде", "Повні бар'єри всюди"),
            tr("A full GPU barrier at every render pass start and end, every compute dispatch and every copy. Much " +
                "slower.",
                "Полный барьер GPU в начале и конце каждого прохода, на каждом compute-диспатче и копировании. " +
                "Сильно медленнее.",
                "Повний бар'єр GPU на початку і в кінці кожного проходу, на кожному compute-диспатчі й копіюванні. Значно " +
                "повільніше."))
        flagToggle(gpu, MachlatorJni.EXP_ZERO_NEW_TEXTURES, tr("Zero new textures", "Обнулять новые текстуры", "Обнуляти нові текстури"),
            tr("Every new color texture is cleared to zero when created. If garbage turns black, the game reads a " +
                "texture before anything was written to it.",
                "Каждая новая цветная текстура очищается нулями при создании. Если мусор стал чёрным — игра читает " +
                "текстуру до того, как в неё что-то записали.",
                "Кожна нова кольорова текстура очищається нулями під час створення. Якщо сміття стало чорним — гра читає " +
                "текстуру до того, як у неї щось записали."))
        flagToggle(gpu, MachlatorJni.EXP_DRAW_BOUNDS, tr("Draw bounds check", "Проверка границ отрисовок", "Перевірка меж відмальовувань"),
            tr("Before every draw the CPU checks that vertex, index and indirect reads stay inside their buffers and " +
                "writes DRAW BOUNDS lines to the log. Lower fps.",
                "Перед каждой отрисовкой CPU проверяет, что чтение вершин, индексов и аргументов не выходит за " +
                "буферы, и пишет строки DRAW BOUNDS в лог. Fps ниже.",
                "Перед кожним відмальовуванням CPU перевіряє, що читання вершин, індексів і аргументів не виходить за " +
                "буфери, і пише рядки DRAW BOUNDS у лог. Fps нижче."))
        flagToggle(gpu, MachlatorJni.EXP_ROBUST_BUFFER, tr("robustBufferAccess", "robustBufferAccess", "robustBufferAccess"),
            tr("Out-of-range vertex and buffer reads return zeros instead of crashing the GPU. Slightly slower.",
                "Чтение вершин и буферов за их пределами возвращает нули, а не роняет GPU. Чуть медленнее.",
                "Читання вершин і буферів за їхніми межами повертає нулі, а не валить GPU. Трохи повільніше."))
        flagToggle(gpu, MachlatorJni.EXP_NO_UBO_CBUFFERS, tr("Constant buffers without UBOs", "Константные буферы без UBO",
            "Константні буфери без UBO"),
            tr("System Adreno driver only: shaders read constant buffers by address instead of uniform buffers. " +
                "A/B check when the picture is broken on the system driver but right on Turnip.",
                "Только системный драйвер Adreno: шейдеры читают константные буферы по адресу, а не через uniform-буферы. " +
                "Проверка, когда на системном драйвере картинка сломана, а на Turnip правильная.",
                "Лише системний драйвер Adreno: шейдери читають константні буфери за адресою, а не через uniform-буфери. " +
                "Перевірка, коли на системному драйвері картинка зламана, а на Turnip правильна."))
        debugBody.addView(gpu, ui.panelLp())

        val ab = ui.panel(Ui.ACCENT)
        ab.addView(ui.header("06", tr("Experiments", "Опыты", "Досліди"), "EXP"))
        flagToggle(ab, MachlatorJni.EXP_RELAXED_MATH, tr("16-bit maths in shaders", "16-битные вычисления в шейдерах",
            "16-бітні обчислення в шейдерах"),
            tr("Pixel shaders count colours in 16 bits instead of 32, which the GPU does up to twice as fast. May help " +
                "a game held back by the GPU; may also spoil the picture: banding, flicker, wrong brightness. Compare one " +
                "place with this ON and OFF. The first start after switching compiles the shaders again.",
                "Пиксельные шейдеры считают цвета в 16 битах вместо 32: GPU умеет это до двух раз быстрее. Может помочь " +
                "игре, которой не хватает GPU, но может и испортить картинку: полосы, мерцание, неверная яркость. " +
                "Сравните одно место с ВКЛ и ВЫКЛ. Первый запуск после переключения заново собирает шейдеры.",
                "Піксельні шейдери рахують кольори в 16 бітах замість 32: GPU вміє це до двох разів швидше. Може " +
                "допомогти грі, якій бракує GPU, але може й зіпсувати картинку: смуги, мерехтіння, хибна яскравість. " +
                "Порівняйте одне місце з УВІМК і ВИМК. Перший запуск після перемикання заново збирає шейдери."))
        flagToggle(ab, MachlatorJni.EXP_CPU_PROFILE, tr("CPU function profiler", "Замер функций процессора",
            "Замір функцій процесора"),
            tr("Writes to the log every 10 s which functions of the game, the driver and Machlator take the CPU's time, " +
                "thread by thread. Play one place for about a minute and send the log. Costs a few percent of the CPU.",
                "Каждые 10 секунд пишет в лог, какие функции игры, драйвера и Machlator занимают процессор, по потокам. " +
                "Поиграйте в одном месте около минуты и пришлите лог. Отнимает несколько процентов процессора.",
                "Кожні 10 секунд пише в лог, які функції гри, драйвера і Machlator займають процесор, по потоках. " +
                "Пограйте в одному місці близько хвилини і надішліть лог. Забирає кілька відсотків процесора."))
        flagToggle(ab, MachlatorJni.EXP_APPLE_DRAW_ORDER, tr("Old draw order in Unity games (as before 0.3.75)",
            "Старый порядок рисования в играх на Unity (как до 0.3.75)",
            "Старий порядок малювання в іграх на Unity (як до 0.3.75)"),
            tr("Leave OFF for normal play: near objects are then drawn first, and the GPU skips what they hide. ON: the " +
                "order Unity uses on an Apple GPU, which sorts nothing; only for comparing.",
                "Для обычной игры оставьте ВЫКЛЮЧЕННЫМ: сначала рисуется близкое, и GPU не тратит силы на то, что за ним " +
                "спрятано. ВКЛЮЧЕНО — порядок, который Unity берёт для GPU Apple, без сортировки; только для сравнения.",
                "Для звичайної гри залиште ВИМКНЕНИМ: спершу малюється близьке, і GPU не витрачає сили на те, що за ним " +
                "сховане. УВІМКНЕНО — порядок, який Unity бере для GPU Apple, без сортування; лише для порівняння."))
        flagToggle(ab, MachlatorJni.EXP_GAME_MOLTENVK, tr("Vulkan games through their MoltenVK",
            "Игры на Vulkan через их MoltenVK", "Ігри на Vulkan через їхній MoltenVK"),
            tr("Leave OFF for normal play: a Mac game written for Vulkan (with MoltenVK in it) then draws straight with the " +
                "phone's Vulkan driver. ON: its calls go through MoltenVK to Metal and back to Vulkan, as on a Mac; only " +
                "for comparing.",
                "Для обычной игры оставьте ВЫКЛЮЧЕННЫМ: игра для Mac, написанная под Vulkan (с MoltenVK внутри), тогда " +
                "рисует прямо через Vulkan-драйвер телефона. ВКЛЮЧЕНО — её вызовы идут через MoltenVK в Metal и обратно в " +
                "Vulkan, как на Mac; только для сравнения.",
                "Для звичайної гри залиште ВИМКНЕНИМ: гра для Mac, написана під Vulkan (з MoltenVK всередині), тоді " +
                "малює прямо через Vulkan-драйвер телефона. УВІМКНЕНО — її виклики йдуть через MoltenVK у Metal і назад у " +
                "Vulkan, як на Mac; лише для порівняння."))
        flagToggle(ab, MachlatorJni.EXP_RT_GPU_FAMILY, tr("Report a ray tracing GPU (Apple M3)", "Сообщать GPU с трассировкой лучей (Apple M3)",
            "Повідомляти GPU з трасуванням променів (Apple M3)"),
            tr("MTLDevice answers yes for GPU families Apple8 / Apple9 while ray query is on, so games that check " +
                "for them (Control) offer ray tracing. Was the marker file machlator_rt_family.",
                "MTLDevice отвечает «да» на семейства GPU Apple8 / Apple9, когда включён ray query: игры, которые их " +
                "проверяют (Control), предлагают трассировку лучей. Раньше — файл-маркер machlator_rt_family.",
                "MTLDevice відповідає «так» на сімейства GPU Apple8 / Apple9, коли увімкнено ray query: ігри, які їх " +
                "перевіряють (Control), пропонують трасування променів. Раніше — файл-маркер machlator_rt_family."))
        flagToggle(ab, MachlatorJni.EXP_FREE_DISPLAY_LINK, tr("Old frame timer (as before 0.3.69)",
            "Старый таймер кадров (как до 0.3.69)", "Старий таймер кадрів (як до 0.3.69)"),
            tr("Leave OFF for normal play: frame ticks then follow the screen's refreshes. ON brings back the old " +
                "timer that runs on its own (games paced by the Mac's display link: Unity, Unreal); only for comparing.",
                "Для обычной игры оставьте ВЫКЛЮЧЕННЫМ: такты кадров тогда идут по обновлениям экрана. ВКЛЮЧЕНО — " +
                "прежний отдельный таймер (игры, которые рисуют по тактам дисплея Mac: Unity, Unreal); только для " +
                "сравнения.",
                "Для звичайної гри залиште ВИМКНЕНИМ: такти кадрів тоді йдуть за оновленнями екрана. УВІМКНЕНО — " +
                "попередній окремий таймер (ігри, які малюють за тактами дисплея Mac: Unity, Unreal); лише для " +
                "порівняння."))
        flagToggle(ab, MachlatorJni.EXP_OLD_THREAD_PLACEMENT, tr("Old thread placement (as before 0.3.72)",
            "Старое размещение потоков (как до 0.3.72)", "Старе розміщення потоків (як до 0.3.72)"),
            tr("Leave OFF for normal play: the game's main and render threads then get the fastest cores and a higher " +
                "clock, its background work the others. ON brings back the old way; only for comparing.",
                "Для обычной игры оставьте ВЫКЛЮЧЕННЫМ: главный поток и поток рисования получают самые быстрые ядра и " +
                "частоту повыше, фоновая работа — остальные. ВКЛЮЧЕНО — как раньше; только для сравнения.",
                "Для звичайної гри залиште ВИМКНЕНИМ: головний потік і потік малювання отримують найшвидші ядра і вищу " +
                "частоту, фонова робота — решту. УВІМКНЕНО — як раніше; лише для порівняння."))
        flagToggle(ab, MachlatorJni.EXP_OLD_WAKES, tr("Old wake-up of worker threads (as before 0.3.72)",
            "Старое пробуждение рабочих потоков (как до 0.3.72)", "Старе пробудження робочих потоків (як до 0.3.72)"),
            tr("Leave OFF for normal play: worker threads then wake one another and do not fall asleep for a very short " +
                "wait, so the game's main thread spends less time on them. ON: the main thread wakes each of them itself; " +
                "only for comparing.",
                "Для обычной игры оставьте ВЫКЛЮЧЕННЫМ: рабочие потоки будят друг друга и не засыпают ради совсем " +
                "короткого ожидания, и главный поток игры тратит на них меньше времени. ВКЛЮЧЕНО — главный поток будит " +
                "каждого сам; только для сравнения.",
                "Для звичайної гри залиште ВИМКНЕНИМ: робочі потоки будять один одного і не засинають заради зовсім " +
                "короткого очікування, і головний потік гри витрачає на них менше часу. УВІМКНЕНО — головний потік будить " +
                "кожного сам; лише для порівняння."))
        flagToggle(ab, MachlatorJni.EXP_UNCACHED_BUFFERS, tr("Game buffers in uncached memory (test)",
            "Буферы игры в некэшируемой памяти (тест)", "Буфери гри в некешованій пам'яті (тест)"),
            tr("A test for games whose frame rate is held back by geometry (Unity): the GPU then reads meshes past the CPU's " +
                "caches. Compare the frame rate of one place with this ON and OFF and send both logs. A game that reads its " +
                "buffers back on the CPU may get slower.",
                "Тест для игр, где кадры ограничивает геометрия (Unity): GPU тогда читает модели мимо кэшей процессора. " +
                "Сравните частоту кадров в одном месте с ВКЛ и ВЫКЛ и пришлите оба лога. Игра, которая сама читает свои " +
                "буферы процессором, может стать медленнее.",
                "Тест для ігор, де кадри обмежує геометрія (Unity): GPU тоді читає моделі повз кеші процесора. Порівняйте " +
                "частоту кадрів в одному місці з УВІМК і ВИМК і надішліть обидва логи. Гра, яка сама читає свої буфери " +
                "процесором, може стати повільнішою."))
        flagToggle(ab, MachlatorJni.EXP_RAM_8GB, tr("Simulate an 8 GB phone", "Эмуляция телефона 8 ГБ", "Емуляція телефона 8 ГБ"),
            tr("At start the game process takes the RAM above an 8 GB phone's as GPU memory and keeps it; the game " +
                "gets the 8 GB budgets. For memory tests on a phone with more RAM.",
                "При запуске процесс игры занимает ОЗУ сверх телефона на 8 ГБ памятью GPU и держит её; игра получает " +
                "бюджеты 8 ГБ. Для проверки памяти на телефоне, где ОЗУ больше.",
                "Під час запуску процес гри займає ОЗП понад телефон на 8 ГБ пам'яттю GPU і тримає її; гра отримує бюджети " +
                "8 ГБ. Для перевірки пам'яті на телефоні, де ОЗП більше."))
        ab.addView(ui.label(tr("CPU count told to the game", "Число ядер для игры", "Кількість ядер для гри"), top = 10))
        // "System" = the cores the game may use (all, or the "CPU cores" choice); then this phone's own count and the
        // two below it (the field holds up to 15).
        val cpuTop = LiveSettings.CPU_COUNT.coerceAtMost(15)
        val cpuValues = listOf(0) + (0..2).map { cpuTop - it }.filter { it >= 1 }
        val cpuNow = (abFlags and MachlatorJni.EXP_CPU_COUNT_MASK) ushr MachlatorJni.EXP_CPU_COUNT_SHIFT
        val (cpuSeg, _) = ui.segmented(listOf(tr("System", "Система", "Система")) + cpuValues.drop(1).map { it.toString() },
            cpuValues.indexOf(cpuNow).coerceAtLeast(0), Ui.ACCENT2) { i ->
            abFlags = (abFlags and MachlatorJni.EXP_CPU_COUNT_MASK.inv()) or
                (cpuValues[i] shl MachlatorJni.EXP_CPU_COUNT_SHIFT)
            savePrefs(); refreshStatus()
        }
        ab.addView(cpuSeg, ui.full(cpuSeg, 6))
        debugBody.addView(ab, ui.panelLp())
        debugBody.addView(buildFsr4Panel(), ui.panelLp())
        return col
    }

    /**
     * Debug: FSR 4 (FSR 3.1 plus the port's INT8 network), its speed test and its network package. Moved here from the
     * Graphics page, the in-game panel and Components in 0.2.26; with debug mode on they work as before, with it off a
     * saved FSR 4 runs as FSR 3.1 and the speed test stays off (LiveSettings.upscalerInUse / fsr4BenchmarkInUse).
     */
    private fun buildFsr4Panel(): View {
        val p = ui.panel(Ui.ACCENT2)
        p.addView(ui.header("07", "FSR 4", "MLR_FSR4"))
        var syncing = false
        lateinit var useSw: Switch
        val (useRow, useSwitch) = ui.toggle(
            tr("FSR 4 as the MetalFX upscaler", "FSR 4 как апскейлер MetalFX", "FSR 4 як апскейлер MetalFX"),
            tr("FSR 3.1 upscales, then the port's INT8 network refines the picture on the GPU. Needs a package (below) " +
                "or the speed test; falls back to FSR 3.1 when the network cannot run. Off: FSR 3.1.",
                "FSR 3.1 увеличивает кадр, затем сеть INT8 порта дорабатывает картинку на GPU. Нужен пакет (ниже) или " +
                "тест скорости; если сеть не может работать, остаётся FSR 3.1. Выкл — FSR 3.1.",
                "FSR 3.1 збільшує кадр, потім мережа INT8 порту доопрацьовує картинку на GPU. Потрібен пакет (нижче) або " +
                "тест швидкості; якщо мережа не може працювати, залишається FSR 3.1. Вимк — FSR 3.1."),
            live.mtlfxUpscaler == MtlfxUpscaler.FSR4,
        ) { on ->
            if (syncing) return@toggle
            if (on && !Components.fsr4Available(this, live)) {
                Toast.makeText(this, LiveSettings.FSR4_NEEDS_PACKAGE, Toast.LENGTH_LONG).show()
                syncing = true; useSw.isChecked = false; syncing = false
                return@toggle
            }
            live.mtlfxUpscaler = if (on) MtlfxUpscaler.FSR4 else MtlfxUpscaler.FSR3
            live.save(this)
            liveSync.forEach { it() }
            refreshStatus()
        }
        useSw = useSwitch
        p.addView(useRow)
        val (benchRow, benchSw) = ui.toggle(
            tr("FSR 4 speed test", "Тест скорости FSR 4", "Тест швидкості FSR 4"),
            tr("The network runs on random weights and leaves the picture as it is: its GPU time (log MLR_FSR4, Full " +
                "HUD) without a package. Works with FSR 4 chosen.",
                "Сеть работает на случайных весах и не меняет картинку: её время на GPU (лог MLR_FSR4, полный HUD) " +
                    "без пакета. Работает при выбранном FSR 4.",
                "Мережа працює на випадкових вагах і не змінює картинку: її час на GPU (лог MLR_FSR4, повний HUD) без " +
                "пакета. Працює з вибраним FSR 4."),
            live.fsr4Benchmark,
        ) { on ->
            if (syncing) return@toggle
            live.fsr4Benchmark = on
            live.save(this)
            refreshStatus()
        }
        p.addView(benchRow)
        liveSync += {
            syncing = true
            val fsr4 = live.mtlfxUpscaler == MtlfxUpscaler.FSR4
            if (useSw.isChecked != fsr4) useSw.isChecked = fsr4
            if (benchSw.isChecked != live.fsr4Benchmark) benchSw.isChecked = live.fsr4Benchmark
            syncing = false
        }

        // The network package: shared by all games (files/fsr4), installed and removed here.
        val pkgBox = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        fun paintPackage() {
            pkgBox.removeAllViews()
            val pkg = Components.fsr4Package(this)
            val name = if (pkg.isFile) Components.fsr4Name(pkg).ifEmpty { "fsr4.mlrnn" } else ""
            pkgBox.addView(ui.label(tr("Network package (all games)", "Пакет сети (для всех игр)", "Пакет мережі (для всіх ігор)"), top = 10))
            pkgBox.addView(ui.body(
                if (pkg.isFile) tr("Installed · $name · ", "Установлен · $name · ", "Встановлено · $name · ") + sizeText(pkg.length())
                else tr("Not installed: FSR 4 needs the speed test", "Не установлен — FSR 4 работает только с тестом скорости",
                    "Не встановлено — FSR 4 працює лише з тестом швидкості"),
                if (pkg.isFile) Ui.TEXT else Ui.MUTED, 12.5f))
            pkgBox.addView(ui.ghost(tr("Choose a .mlrnn file", "Выбрать файл .mlrnn", "Вибрати файл .mlrnn")) {
                startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = "*/*"
                }, REQ_PICK_FSR4)
            }, ui.full(View(this), 8))
            // Two taps, like every other deletion: the package is the player's own file.
            if (pkg.isFile) pkgBox.addView(ui.confirmButton(tr("Delete the package", "Удалить пакет", "Видалити пакет"),
                tr("Tap again to delete", "Ещё раз — удалить", "Ще раз — видалити")) {
                Components.deleteFsr4Package(this)
                paintPackage()
            }, ui.full(View(this), 6))
        }
        fsr4PackageChanged = { paintPackage() }
        paintPackage()
        p.addView(pkgBox)
        p.addView(ui.body(tr("The weights come from a .mlrnn package; none ship with the app. Without a package the " +
            "speed test runs the network on random weights and leaves the picture as it is. Also switchable in the " +
            "game while debug mode is on.",
            "Веса берутся из пакета .mlrnn, в приложение они не входят. Без пакета тест скорости гоняет сеть на " +
            "случайных весах, картинку не меняя. В игре тоже переключается, пока включён режим отладки.",
            "Ваги беруться з пакета .mlrnn, до застосунку вони не входять. Без пакета тест швидкості ганяє мережу на " +
            "випадкових вагах, не змінюючи картинку. У грі теж перемикається, поки увімкнено режим налагодження."), Ui.DIM, 11f))
        return p
    }

    /** Repaints the FSR 4 package line after a package was installed. */
    private var fsr4PackageChanged: () -> Unit = {}

    private fun refreshTuDebug() {
        if (!::tuDebugExtra.isInitialized) return
        val v = tuDebugString()
        tuDebugValue.text = if (v.isEmpty()) tr("TU_DEBUG not set", "TU_DEBUG не задан", "TU_DEBUG не задано") else "TU_DEBUG=$v"
    }

    /** What the debug tab adds to the next launch ("" = nothing: the switch is off or nothing is set). */
    private fun debugSummary(driver: DriverStore.Driver?): String {
        if (!debugMode) return ""
        val parts = ArrayList<String>()
        if (alarmSec != 0) parts += tr("limit $alarmSec s", "лимит $alarmSec с", "ліміт $alarmSec с")
        val tu = tuDebugString()
        if (tu.isNotEmpty()) parts += "TU_DEBUG=$tu"
        if (driver != null && driver.isMesa && tuAutotune.isNotEmpty()) parts += "autotune=$tuAutotune"
        if (driver != null && driver.isMesa && ir3Debug.isNotEmpty()) parts += "ir3=$ir3Debug"
        if (perfDiag) parts += tr("diagnostics", "диагностика", "діагностика")
        if (debugLog) parts += tr("debug log", "debug-лог", "debug-лог")
        if (shaderDebug) parts += tr("shader debugging", "отладка шейдеров", "налагодження шейдерів")
        if (gpuBreadcrumbs) parts += "GPU breadcrumbs"
        if (live.waitForShaders) parts += tr("waits for shaders", "ждёт шейдеры", "чекає шейдери")
        if (splitDraws == MachlatorJni.SPLIT_DRAWS_ON) parts += tr("draw split on", "разбиение draw вкл", "розбиття draw увімк")
        if (splitDraws == MachlatorJni.SPLIT_DRAWS_OFF) parts += tr("draw split off", "разбиение draw выкл", "розбиття draw вимк")
        if (abFlags != 0) parts += "A/B 0x" + Integer.toHexString(abFlags)
        if (live.mtlfxUpscaler == MtlfxUpscaler.FSR4) parts += "FSR 4"
        if (live.fsr4Benchmark) parts += tr("FSR 4 speed test", "тест скорости FSR 4", "тест швидкості FSR 4")
        return parts.joinToString(" · ")
    }

    // ---------------------------------------------------------------- page: logs

    private fun buildLogsPage(): View {
        val col = pageColumn()
        val panel = ui.panel(Ui.ACCENT2)
        panel.addView(ui.header("01", tr("Run log", "Журнал запуска", "Журнал запуску"), "LOG"))
        logMetaText = TextView(this).apply {
            setTextColor(Ui.MUTED)
            textSize = 12f
            typeface = Ui.REGULAR
            setPadding(0, 0, 0, dp(6))
        }
        panel.addView(logMetaText)
        panel.addView(ui.row(
            ui.ghost(tr("Share", "Поделиться", "Поділитися"), Ui.ACCENT) { shareCurrentLog() },
            ui.ghost(tr("To Downloads", "В Загрузки", "У Завантаження")) { exportCurrentLog() },
        ))
        panel.addView(ui.row(
            ui.ghost(tr("All logs", "Все логи", "Усі логи")) { chooseLogDialog() },
            ui.ghost(tr("Copy", "Копировать", "Копіювати")) { copyTailToClipboard() },
            ui.ghost(tr("Refresh", "Обновить", "Оновити")) { loadLatestOrSelectedLog(forceLatest = true) },
            gap = 6,
        ))
        // This game's logs and shader dumps (LogCleanup); every game's: the launcher's settings.
        panel.addView(ui.ghost(tr("Delete this game's logs", "Удалить логи этой игры", "Видалити логи цієї гри"), Ui.MUTED) {
            val running = runCatching {
                (getSystemService(ACTIVITY_SERVICE) as android.app.ActivityManager).runningAppProcesses.orEmpty()
                    .any { it.processName.endsWith(":game") }
            }.getOrDefault(false)
            LogCleanup.confirmAndDelete(this, game, running) {
                selectedLogFile = null
                loadLatestOrSelectedLog(forceLatest = true)
            }
        }, ui.full(View(this), 6))
        logPreviewText = TextView(this).apply {
            setTextColor(Ui.MUTED)
            textSize = 9.5f
            typeface = Ui.MONO
            background = RoundDrawable(Ui.BG_DEEP, Ui.LINE, dp(1).toFloat(), dp(16).toFloat())
            setPadding(dp(12), dp(12), dp(12), dp(12))
            setTextIsSelectable(true)
        }
        panel.addView(logPreviewText, ui.full(View(this), 10))
        col.addView(panel, ui.panelLp())
        return col
    }

    // ---------------------------------------------------------------- status

    private fun refreshStatus() {
        // Not while a page is being made (its controls report as they are set up), nor before the start page exists.
        if (buildingPage || !::playStatusBox.isInitialized || !::startButton.isInitialized || !::startBlockBox.isInitialized) return
        val hasAllFiles = Environment.isExternalStorageManager()
        // The settings page, once it exists.
        if (::permStatusText.isInitialized && ::permButton.isInitialized) {
            permStatusText.text = if (hasAllFiles) tr("All-files access: granted", "Доступ ко всем файлам: выдан", "Доступ до всіх файлів: надано") else
                tr("All-files access is not granted: it is needed to read the game and write logs.",
                    "Доступ ко всем файлам не выдан — он нужен для чтения игры и записи логов.",
                    "Доступ до всіх файлів не надано — він потрібен для читання гри й запису логів.")
            permStatusText.setTextColor(if (hasAllFiles) Ui.OK else Ui.DANGER)
            permButton.visibility = if (hasAllFiles) View.GONE else View.VISIBLE
        }

        val rootPath = gameRootPath()
        // Above the start button: why the game cannot start; the button stays tappable and says the same.
        val blocker = startBlocker(rootPath)
        startBlockBox.removeAllViews()
        startBlockBox.visibility = if (blocker != null) View.VISIBLE else View.GONE
        startButton.alpha = if (blocker != null) 0.4f else 1f
        if (blocker != null) {
            startBlockBox.addView(ui.body(tr("Cannot start: ", "Запуск невозможен: ", "Запуск неможливий: ") + blocker.title, Ui.DANGER, 14f).apply {
                typeface = Ui.BOLD
                setPadding(0, 0, 0, 0)
            })
            startBlockBox.addView(ui.body(blocker.detail, Ui.TEXT, 13f))
            if (blocker.hint.isNotEmpty()) startBlockBox.addView(ui.body(blocker.hint, Ui.MUTED, 12.5f))
            startBlockBox.setOnClickListener { blocker.action() }
        }

        // The start panel: what the next launch will use.
        val driver = DriverStore.find(this, driverId)
        playStatusBox.removeAllViews()
        playStatusBox.addView(
            if (game.profileId.isNotEmpty()) ui.stat(tr("Game profile", "Профиль игры", "Профіль гри"), tr("Yes", "Есть", "Є"), Ui.OK)
            else ui.stat(tr("Game profile", "Профиль игры", "Профіль гри"), tr("None: experimental", "Нет: экспериментально", "Немає: експериментально"), Ui.WARN))
        playStatusBox.addView(ui.stat(tr("Render", "Рендер", "Рендер"), resolutionLabel(), Ui.TEXT))
        playStatusBox.addView(ui.stat(tr("Driver", "Драйвер", "Драйвер"), driver?.name ?: tr("System", "Системный", "Системний"), if (driver != null) Ui.ACCENT2 else Ui.TEXT))
        if (live.frameGen != 0) {
            if (LiveSettings.effectiveFgEngine(live.fgEngine, mfxRan) == LiveSettings.FG_ENGINE_FSR) {
                // Built in; one generated frame per game frame whatever the multiplier.
                playStatusBox.addView(ui.stat(tr("Frame generation", "Генерация кадров", "Генерація кадрів"), "FSR 3.1 x2", Ui.ACCENT2))
            } else {
                // LSFG needs the player's Lossless.dll.
                val ok = lsfgDll().exists()
                playStatusBox.addView(ui.stat(tr("Frame generation", "Генерация кадров", "Генерація кадрів"),
                    if (ok) "LSFG x${live.frameGen}" else tr("no Lossless.dll", "нет Lossless.dll", "немає Lossless.dll"),
                    if (ok) Ui.ACCENT2 else Ui.WARN))
            }
        }
        if (live.fpsLimit != 0) playStatusBox.addView(ui.stat(tr("FPS limit", "Лимит FPS", "Ліміт FPS"), "${live.fpsLimit}", Ui.ACCENT2))
        if (gameRamMb != 0) playStatusBox.addView(ui.stat(tr("Memory for the game", "Память для игры", "Пам'ять для гри"), tr("${gameRamMb / 1024} GB", "${gameRamMb / 1024} ГБ",
            "${gameRamMb / 1024} ГБ"), Ui.WARN))
        if (live.cpuMask != 0L) playStatusBox.addView(ui.stat(tr("CPU cores", "Ядра CPU", "Ядра CPU"), live.cpuSummary(), Ui.WARN))
        if (live.gpuTurbo != LiveSettings.TURBO_OFF) {
            playStatusBox.addView(ui.stat("GPU Turbo", LiveSettings.turboLabel(live.gpuTurbo), Ui.WARN))
        }
        val dbg = debugSummary(driver)
        if (dbg.isNotEmpty()) {
            playStatusBox.addView(ui.body(tr("Debug: $dbg", "Отладка: $dbg", "Налагодження: $dbg"), Ui.WARN, 10.5f).apply { typeface = Ui.REGULAR })
        }
    }

    // ---------------------------------------------------------------- game file check

    /**
     * Why a start is impossible: [title] after "Cannot start:", [detail], [hint] = what a tap on the notice does
     * ("" when a tap can do nothing about it). [onStart]: the Start button does the same (it opens what fixes the
     * problem); otherwise Start only says why.
     */
    private class Blocker(val title: String, val detail: String, val hint: String, val onStart: Boolean = true,
                          val action: () -> Unit)

    private fun requestAllFilesAccess() {
        startActivityForResult(
            Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:$packageName")),
            REQ_MANAGE_STORAGE,
        )
    }

    /** The first reason a normal start cannot work, or null. */
    private fun startBlocker(rootPath: String): Blocker? {
        val root = File(rootPath)
        val exe = gameExe()
        val appName = File(game.appDir).name
        // Up to 0.2.90 every notice sent the player to the System tab, which shows nothing about a missing game.
        val toLibrary = tr("Tap: back to the library", "Нажмите — вернуться в библиотеку", "Натисніть — повернутися до бібліотеки")
        return when {
            game.problem.isNotEmpty() -> Blocker(tr("this game cannot run", "эта игра не запустится", "ця гра не запуститься"),
                game.shownProblem(), "", onStart = false) {}
            !Environment.isExternalStorageManager() -> Blocker(tr("no file access", "нет доступа к файлам", "немає доступу до файлів"),
                tr("All-files access is needed to read the game and write logs.",
                    "Доступ ко всем файлам нужен, чтобы читать игру и писать логи.",
                    "Доступ до всіх файлів потрібен, щоб читати гру й писати логи."),
                tr("Tap: grant access", "Нажмите — выдать доступ", "Натисніть — надати доступ")) { requestAllFilesAccess() }
            // A game on a USB drive or a memory card that is not plugged in: nothing to add again, the drive is to be
            // connected (up to 0.3.49 the notice said the folder did not exist and sent the player to the library).
            !root.isDirectory && !game.isNet && StoragePaths.missingVolume(rootPath) != null ->
                Blocker(tr("the drive is not connected", "накопитель не подключён", "накопичувач не підключено"),
                    tr("The game is on a USB drive or a memory card that is not connected now ($rootPath). Connect it and come back to this screen.",
                        "Игра лежит на USB-накопителе или карте памяти, которые сейчас не подключены ($rootPath). Подключите накопитель и вернитесь на этот экран.",
                        "Гра лежить на USB-накопичувачі або карті пам'яті, які зараз не підключено ($rootPath). Підключіть накопичувач і поверніться на цей екран."),
                    tr("Tap: check again", "Нажмите — проверить снова", "Натисніть — перевірити знову"), onStart = true) { refreshStatus() }
            !root.isDirectory -> Blocker(tr("game folder not found", "папка игры не найдена", "папку гри не знайдено"),
                tr("$rootPath does not exist. If the game was moved, add it again in the library.",
                    "$rootPath не существует. Если игру перенесли, добавьте её заново в библиотеке.",
                    "$rootPath не існує. Якщо гру перенесли, додайте її заново в бібліотеці."),
                toLibrary, onStart = false) { backToLibrary() }
            !exe.isFile -> Blocker(tr("no game in this folder", "в этой папке нет игры", "у цій папці немає гри"),
                tr("${exe.absolutePath} is missing. If $appName was moved, add it again in the library.",
                    "Нет файла ${exe.absolutePath}. Если $appName перенесли, добавьте игру заново в библиотеке.",
                    "Немає файлу ${exe.absolutePath}. Якщо $appName перенесли, додайте гру заново в бібліотеці."),
                toLibrary, onStart = false) { backToLibrary() }
            !exe.canRead() -> Blocker(tr("the game cannot be read", "игру нельзя прочитать", "гру не можна прочитати"),
                tr("No read permission: ${exe.absolutePath}", "Нет прав чтения: ${exe.absolutePath}", "Немає прав читання: ${exe.absolutePath}"),
                "", onStart = false) {}
            else -> null
        }
    }

    // ---------------------------------------------------------------- launch

    private fun targetLabel(t: MacBundles.LaunchTarget): String =
        t.name + (if (t.main) tr(" (main)", " (основной)", " (основний)") else "") + (if (t.helper) tr(" · tool", " · служебный", " · службовий") else "")

    /** What this start opens when the bundle has more than one thing to start; null = the bundle's main executable. */
    private var launchOverride: String? = null

    /** What the bundle has to start, found off the UI thread when the start page was built; null until then. */
    private var launchTargets: List<MacBundles.LaunchTarget>? = null

    /**
     * True when the start may go on. False when the player is being asked what to open: the bundle has several
     * things to start and no choice is kept for it; the start is made again from the answer.
     */
    private fun launchTargetChosen(again: () -> Unit): Boolean {
        if (launchOverride != null) return true
        // What the page found when it opened; a start that comes before that answer (the library's "Play") looks
        // itself, with the executable the library already knows (no second read of the whole bundle).
        val targets = launchTargets ?: runCatching { MacBundles.launchTargets(File(game.appDir), gameExe()) }.getOrDefault(emptyList())
        if (targets.size < 2) return true
        val saved = prefs().getString(KEY_LAUNCH_TARGET, null)
        if (saved != null && targets.any { it.file.absolutePath == saved }) { launchOverride = saved; return true }
        var picked = 0
        val remember = android.widget.CheckBox(this).apply {
            text = tr("Remember the choice (it can be changed on this screen)", "Запомнить выбор (менять — на этом экране)",
                "Запам'ятати вибір (змінювати — на цьому екрані)")
            setTextColor(Ui.MUTED)
        }
        AlertDialog.Builder(this)
            .setTitle(tr("What to open", "Что открыть", "Що відкрити"))
            .setSingleChoiceItems(targets.map { targetLabel(it) }.toTypedArray(), 0) { _, which -> picked = which }
            .setView(LinearLayout(this).apply { setPadding(dp(20), 0, dp(20), 0); addView(remember) })
            .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
            .setPositiveButton(tr("Start", "Запустить", "Запустити")) { _, _ ->
                val path = targets[picked].file.absolutePath
                if (remember.isChecked) prefs().edit().putString(KEY_LAUNCH_TARGET, path).apply()
                launchOverride = path
                again()
            }
            .show()
        return false
    }

    /**
     * A start is on its way to the game screen. Until the player is back on this screen further presses of "Start"
     * do nothing: up to 0.2.92 each press opened a game screen of its own (the page stays under the finger for a
     * moment while the game's process comes up), and the game then started once per press, one after another.
     */
    private var startingGame = false

    private fun launchGame(psoWarmupOnly: Boolean = false) {
        if (startingGame) return
        // One game at a time. A game that is still closing (the player has just quit it) is waited for under a window
        // of its own, and the start then goes on by itself (GameClosing); one that runs gets a word to the player.
        if (GameClosing.holdsUp(this, ui) { if (!isFinishing && !isDestroyed) launchGame(psoWarmupOnly) }) return
        savePrefs()
        // A game from a PC: Wi-Fi and the PC answering first (NetHosts); the game process connects again by itself.
        if (game.isNet && !NetHosts.recentlyReady(game.id)) {
            NetHosts.prepareStart(this, game) {
                NetHosts.markReady(game.id)
                launchGame(psoWarmupOnly)
            }
            return
        }
        if (!launchTargetChosen { launchGame(psoWarmupOnly) }) return
        val gameRoot = gameRootPath()
        val exe = launchOverride?.let { File(it) } ?: gameExe()
        if (!psoWarmupOnly) {
            // What the library found out about the bundle and its folder (no list of game files: every version a store
            // gives is started; user, 2026-12-11).
            val blocker = startBlocker(gameRoot)
            if (blocker != null) {
                Toast.makeText(this, tr("Cannot start: ", "Запуск невозможен: ", "Запуск неможливий: ") + blocker.title, Toast.LENGTH_LONG).show()
                if (blocker.onStart) blocker.action()
                return
            }
        }
        if (!Environment.isExternalStorageManager()) {
            Toast.makeText(this, tr("Grant all-files access first", "Сначала выдайте доступ ко всем файлам", "Спочатку надайте доступ до всіх файлів"), Toast.LENGTH_LONG).show()
            requestAllFilesAccess()
            return
        }
        if (!exe.exists() || !exe.canRead()) {
            Toast.makeText(this, tr("Game file unavailable: ${exe.absolutePath}", "Файл игры недоступен: ${exe.absolutePath}",
                "Файл гри недоступний: ${exe.absolutePath}"), Toast.LENGTH_LONG).show()
            return
        }
        val driver = DriverStore.find(this, driverId)
        val mesa = driver != null && driver.isMesa
        // The debug tab's switch: off = none of its values reach the game.
        val dbg = debugMode

        val dir = (relaunchLogDir?.let { File(it) } ?: logsDir()).apply { mkdirs() }
        val stamp = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(Date())
        val logFile = File(dir, "machlator_${stamp}.log")
        val dataDir = (relaunchDataDir?.let { File(it) } ?: dataDir()).apply { mkdirs() }

        prefs().edit().putString(LogStorage.KEY_LAST_LOG, logFile.absolutePath).apply()
        selectedLogFile = logFile

        // "Steam" mode: the game's own start screen signs the Steam host in first (user, 2026-12-10: there, before the
        // pipelines are compiled, not on this page), then the game starts with Valve's client or, if the player chooses,
        // offline. Only a Steam install shows the switch, so only one starts with Steam (a stored "on" of another game is kept).
        val steamApp = if (steamMode && !psoWarmupOnly && canUseSteamMode()) steamAppId() else 0
        startGameNow(psoWarmupOnly, gameRoot, exe, driver, mesa, dbg, logFile, dataDir, steamApp)
    }

    /** The game came from the Mac App Store (has Contents/_MASReceipt or exited with 173): it checks a receipt at start. */
    private fun isAppStoreGame(): Boolean = ::game.isInitialized && (game.store == "App Store" || appStoreCheck)

    /** Twelve hex digits ("aa:bb:cc:dd:ee:ff", '-' or no separators): what the runtime takes as the Mac's address. */
    private fun isMacAddress(text: String): Boolean {
        val digits = text.filter { it !in ":-. " }
        return digits.length == 12 && digits.all { it.isDigit() || it.lowercaseChar() in 'a'..'f' }
    }

    private fun refreshAppStoreBox() {
        val box = appStoreBox ?: return
        box.removeAllViews()
        if (!isAppStoreGame()) {
            box.visibility = View.GONE
            return
        }
        box.visibility = View.VISIBLE
        box.addView(appStorePanel())
    }

    /**
     * Settings panel of a Mac App Store game: DRM-free — the receipt check (exit 173) is bypassed by the runtime,
     * so neither the receipt file nor the Mac's network address is required.
     */
    private fun appStorePanel(): View {
        val panel = ui.panel(Ui.ACCENT)
        panel.addView(ui.header("", "App Store", "DRM-FREE"))
        panel.addView(ui.body(tr(
            "DRM-free: the Mac App Store receipt check is bypassed. The game starts without a receipt and without the Mac's network address.",
            "DRM-free: проверка чека Mac App Store пропускается. Игра запускается без чека и без сетевого адреса Mac.",
            "DRM-free: перевірка чека Mac App Store пропускається. Гра запускається без чека і без мережевої адреси Mac."),
            Ui.OK, 12f))
        return panel
    }

    /** The game's Steam app id when it came from the Steam store or ships steam_appid.txt; 0 otherwise. */
    private fun steamAppId(): Int {
        if (!::game.isInitialized) return 0
        if (game.installedBy == "steam") game.storeAppId.toIntOrNull()?.let { if (it > 0) return it }
        val app = File(game.appDir)
        val candidates = buildList {
            add(File(app, "Contents/MacOS/steam_appid.txt"))
            add(File(app, "Contents/Game/steam_appid.txt"))
            gameExe().parentFile?.let { add(File(it, "steam_appid.txt")) }
            app.parentFile?.let { add(File(it, "steam_appid.txt")) }
        }
        for (f in candidates) {
            val id = runCatching { if (f.isFile) f.readText().trim().toInt() else 0 }.getOrDefault(0)
            if (id > 0) return id
        }
        return 0
    }

    private fun startGameNow(psoWarmupOnly: Boolean, gameRoot: String, exe: File, driver: DriverStore.Driver?, mesa: Boolean,
                             dbg: Boolean, logFile: File, dataDir: File, steamApp: Int) {
        // EXPERIMENTAL (branch experimental/steam): downloads from the stores make way for the game.
        StoreJob.pauseForGame(this)
        val intent = Intent(this, GameActivity::class.java).apply {
            // > 0: the game screen signs the Steam host in for this app before the runtime starts.
            putExtra(GameActivity.EXTRA_STEAM_APP_ID, steamApp)
            putExtra(GameActivity.EXTRA_GAME_ROOT, gameRoot)
            putExtra(GameActivity.EXTRA_GAME_ID, game.id)
            putExtra(GameActivity.EXTRA_PROFILE_ID, game.profileId)
            putExtra(GameActivity.EXTRA_APP_BUNDLE, game.appDir)
            putExtra(GameActivity.EXTRA_EXE_PATH, exe.absolutePath)
            putExtra(GameActivity.EXTRA_DATA_DIR, dataDir.absolutePath)
            putExtra(GameActivity.EXTRA_LOG_PATH, logFile.absolutePath)
            putExtra(GameActivity.EXTRA_ALARM_SEC, if (dbg) alarmSec else 0)
            putExtra(GameActivity.EXTRA_DEBUG_MODE, dbg)
            putExtra(GameActivity.EXTRA_DEBUG_LOG, dbg && debugLog)
            putExtra(GameActivity.EXTRA_SHADER_DEBUG, dbg && shaderDebug)
            putExtra(GameActivity.EXTRA_PSO_WARMUP_ONLY, psoWarmupOnly)
            val (_, w, h) = GameActivity.resolutionForHeight(renderHeight)
            putExtra(GameActivity.EXTRA_RENDER_WIDTH, w)
            putExtra(GameActivity.EXTRA_RENDER_HEIGHT, h)
            putExtra(GameActivity.EXTRA_VK_DRIVER_DIR, driver?.dir?.absolutePath ?: "")
            putExtra(GameActivity.EXTRA_VK_DRIVER_LIB, driver?.libraryName ?: "")
            putExtra(GameActivity.EXTRA_TU_DEBUG, if (dbg) tuDebugString() else "")
            putExtra(GameActivity.EXTRA_TU_AUTOTUNE, if (dbg && mesa) tuAutotune else "")
            putExtra(GameActivity.EXTRA_IR3_DEBUG, if (dbg && mesa) ir3Debug else "")
            putExtra(GameActivity.EXTRA_GPU_TURBO, live.gpuTurbo)
            putExtra(GameActivity.EXTRA_PERF_DIAG, dbg && perfDiag)
            putExtra(GameActivity.EXTRA_GPU_BREADCRUMBS, dbg && gpuBreadcrumbs)
            putExtra(GameActivity.EXTRA_SPLIT_DRAWS, if (dbg) splitDraws else MachlatorJni.SPLIT_DRAWS_AUTO)
            putExtra(GameActivity.EXTRA_AB_FLAGS, if (dbg) abFlags else 0)
            putExtra(GameActivity.EXTRA_LSFG_DLL, lsfgDll().takeIf { it.exists() }?.absolutePath ?: "")
            putExtra(GameActivity.EXTRA_GAME_RAM_MB, gameRamMb)
            putExtra(GameActivity.EXTRA_DISCORD_STUB, discordStub)
            putExtra(GameActivity.EXTRA_STEAM_DRM_FREE, steamDrmFree && steamApp == 0)
            putExtra(GameActivity.EXTRA_MAC_ADDRESS, if (isAppStoreGame()) macAddress else "")
            if (!psoWarmupOnly) relaunchArgs?.let { putExtra(GameActivity.EXTRA_GAME_ARGS, it) }
        }
        relaunchArgs = null  // the arguments, the shared HOME and the logs folder were for this one start
        relaunchDataDir = null
        relaunchLogDir = null
        launchOverride = null  // the next start asks again unless a choice is kept
        startingGame = true
        launchSplash.visibility = View.VISIBLE
        startActivity(intent)
        // No animation between this screen and the game's: the game screen opens on the same picture this one shows
        // now (its own LoadingView). With the system's animation, which only a start from the library's "Play" switched
        // off, a start from this page showed the loading picture coming up a second time, over itself (user,
        // 2026-12-10).
        @Suppress("DEPRECATION")  // acts on the start just made, on every Android version
        overridePendingTransition(0, 0)
        if (autostart) {
            // Started from the library's "Play": this page was never shown and is not kept behind the game. It goes
            // once the game screen covers it (onStop): until then it is what is on screen, with the start's picture.
            finishWhenCovered = true
        }
    }

    private var finishWhenCovered = false

    override fun onStop() {
        super.onStop()
        if (finishWhenCovered && !isFinishing) finish()
        // The game screen covers this page: the start's picture has done its work. Left on, it would be the first
        // thing seen on the way back from the game, before onResume takes it away.
        else if (startingGame && ::launchSplash.isInitialized) launchSplash.visibility = View.GONE
    }

    /** Opened by the library's "Play" to start the game at once (EXTRA_AUTOSTART). */
    private var autostart = false

    // ---------------------------------------------------------------- shader cache

    /** Runtime shader cache: v<N>/ (SPIR-V + VkPipelineCache), pso_library/, hot_pipelines.txt. */
    private fun shaderCacheDir(): File = File(dataDir(), "shader_cache")

    private fun dirSize(f: File): Long = f.walkTopDown().filter { it.isFile }.sumOf { it.length() }

    private fun clearCacheDialog() {
        val root = shaderCacheDir()
        Thread {
            // Thousands of SPIR-V files: sizes are summed off the UI thread.
            val pso = File(root, "pso_library")
            val total = if (root.exists()) dirSize(root) else 0L
            val psoSize = if (pso.exists()) dirSize(pso) else 0L
            val items = arrayOf(
                tr("Compiled cache (${sizeText(total - psoSize)}): the PSO library stays, the warm-up rebuilds it",
                    "Скомпилированный кэш (${sizeText(total - psoSize)}) — библиотека PSO остаётся, прогрев пересоберёт его",
                    "Скомпільований кеш (${sizeText(total - psoSize)}) — бібліотека PSO залишається, прогрів збере його заново"),
                tr("Everything, including the PSO library (${sizeText(total)}): shaders are recorded again in the game",
                    "Всё, включая библиотеку PSO (${sizeText(total)}) — шейдеры заново записываются в игре",
                    "Усе, разом із бібліотекою PSO (${sizeText(total)}) — шейдери заново записуються в грі"),
            )
            runOnUiThread {
                if (isFinishing) return@runOnUiThread
                AlertDialog.Builder(this)
                    .setTitle(tr("Clear the shader cache? (the game must be closed)", "Очистить кэш шейдеров? (игра должна быть закрыта)",
                        "Очистити кеш шейдерів? (гра має бути закрита)"))
                    .setItems(items) { _, which -> clearShaderCache(keepPsoLibrary = which == 0) }
                    .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
                    .show()
            }
        }.start()
    }

    private fun clearShaderCache(keepPsoLibrary: Boolean) {
        val root = shaderCacheDir()
        Thread {
            // The light option keeps the PSO library (recorded states) and hot_pipelines.txt (the next run's
            // ir3 dump list): both are inputs, not compiled output.
            val ok = if (!root.exists()) true
            else if (keepPsoLibrary) {
                root.listFiles()?.filter { it.name != "pso_library" && it.name != "hot_pipelines.txt" }
                    ?.all { it.deleteRecursively() } ?: true
            } else root.deleteRecursively()
            runOnUiThread {
                Toast.makeText(this, if (ok) tr("Shader cache cleared", "Кэш шейдеров очищен", "Кеш шейдерів очищено") else tr("Some cache files could not be deleted", "Часть файлов кэша не удалось удалить",
                    "Частину файлів кешу не вдалося видалити"),
                    Toast.LENGTH_SHORT).show()
                refreshStatus()
            }
        }.start()
    }

    // ---------------------------------------------------------------- activity results

    /** A control layout on its way to a file the player is picking, and what takes the text of a file they picked. */
    private var layoutExportText: String? = null
    private var onLayoutFile: ((String) -> Unit)? = null

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data
        if (resultCode != RESULT_OK || uri == null) return
        if (::saves.isInitialized && saves.onResult(requestCode, uri)) return
        when (requestCode) {
            REQ_PICK_FSR4 -> Components.installFsr4Package(this, uri) { fsr4PackageChanged() }
            REQ_EXPORT_LAYOUT -> {
                val text = layoutExportText ?: return
                layoutExportText = null
                val ok = runCatching { contentResolver.openOutputStream(uri)?.use { it.write(text.toByteArray()) } != null }.getOrDefault(false)
                Toast.makeText(this, if (ok) tr("Layout saved", "Раскладка сохранена", "Розкладку збережено") else tr("Could not write the file", "Не удалось записать файл",
                    "Не вдалося записати файл"),
                    Toast.LENGTH_SHORT).show()
            }
            REQ_IMPORT_LAYOUT -> {
                // A layout is a few kilobytes; a file far larger than that is not one.
                val text = runCatching {
                    contentResolver.openInputStream(uri)?.use { s ->
                        val out = java.io.ByteArrayOutputStream()
                        val buf = ByteArray(65536)
                        while (out.size() <= (2 shl 20)) {
                            val n = s.read(buf)
                            if (n < 0) break
                            out.write(buf, 0, n)
                        }
                        String(out.toByteArray())
                    }
                }.getOrNull()
                if (text == null) Toast.makeText(this, tr("Could not read the file", "Не удалось прочитать файл", "Не вдалося прочитати файл"), Toast.LENGTH_SHORT).show()
                else onLayoutFile?.invoke(text)
            }
            REQ_EXPORT_LOG -> {
                val src = selectedLogFile
                if (src != null && src.exists()) {
                    // Off the UI thread (a debug log runs to hundreds of megabytes), and a copy that failed says so:
                    // up to 0.2.90 it ran here, an error closed the launcher and a refused file still read "saved".
                    val resolver = applicationContext.contentResolver
                    Thread {
                        val ok = runCatching {
                            resolver.openOutputStream(uri)?.use { out -> src.inputStream().use { it.copyTo(out) } } != null
                        }.getOrDefault(false)
                        runOnUiThread {
                            Toast.makeText(applicationContext, if (ok) tr("Log saved: ${src.name}", "Лог сохранён: ${src.name}",
                                "Лог збережено: ${src.name}")
                                else tr("Could not write the file", "Не удалось записать файл", "Не вдалося записати файл"), Toast.LENGTH_SHORT).show()
                        }
                    }.start()
                }
            }
        }
    }

    // ---------------------------------------------------------------- logs

    private fun logsDir(): File = LogStorage.getLogsDir(this)

    private fun allLogFiles(): List<File> =
        logsDir().listFiles { f -> f.isFile && f.name.endsWith(".log") }?.toList().orEmpty()
            .sortedByDescending { it.lastModified() }

    private fun loadLatestOrSelectedLog(forceLatest: Boolean) {
        if (!::logMetaText.isInitialized) return
        val logs = allLogFiles()
        if (forceLatest || selectedLogFile == null || !selectedLogFile!!.exists()) {
            val saved = prefs().getString(LogStorage.KEY_LAST_LOG, null)?.let { File(it) }?.takeIf { it.exists() }
            selectedLogFile = logs.firstOrNull() ?: saved
        }
        val f = selectedLogFile
        if (f == null || !f.exists()) {
            logMetaText.text = tr("No logs yet\n${logsDir().absolutePath}", "Логов пока нет\n${logsDir().absolutePath}",
                "Логів поки немає\n${logsDir().absolutePath}")
            logPreviewText.text = tr("The tail of the log appears here after the game was started.", "Здесь появится конец лога после запуска игры.",
                "Тут з'явиться кінець лога після запуску гри.")
            return
        }
        // The file is read off the UI thread (a log is megabytes on shared storage: reading it here froze the screen
        // for seconds every time a game's screen opened); only its tail is kept.
        logMetaText.text = "${f.name} · ${sizeText(f.length())}\n${f.parent}"
        val gen = ++logLoadGen
        Thread {
            val tailCount = 150
            val tail = java.util.ArrayDeque<String>()
            var count = 0
            val err = runCatching {
                f.bufferedReader().useLines { seq ->
                    for (line in seq) {
                        count++
                        tail.addLast(line)
                        if (tail.size > tailCount) tail.removeFirst()
                    }
                }
            }.exceptionOrNull()
            runOnUiThread {
                if (gen != logLoadGen || isFinishing || isDestroyed) return@runOnUiThread
                logMetaText.text = "${f.name} · ${sizeText(f.length())} · " +
                    countText(count, "line", "lines", "строка", "строки", "строк", "рядок", "рядки", "рядків") + "\n${f.parent}"
                logPreviewText.text = when {
                    err != null -> tr("Read error: ${err.message}", "Ошибка чтения: ${err.message}", "Помилка читання: ${err.message}")
                    count > tailCount -> tr("… last $tailCount of $count lines …\n\n", "… последние $tailCount из $count строк …\n\n",
                        "… останні $tailCount із $count рядків …\n\n") +
                        tail.joinToString("\n")
                    else -> tail.joinToString("\n")
                }
            }
        }.start()
    }

    private var logLoadGen = 0

    private fun shareCurrentLog() {
        val f = selectedLogFile
        if (f == null || !f.exists()) {
            Toast.makeText(this, tr("No active log", "Нет активного лога", "Немає активного лога"), Toast.LENGTH_SHORT).show()
            return
        }
        val send = Intent(Intent.ACTION_SEND).apply {
            type = "text/plain"
            putExtra(Intent.EXTRA_STREAM, LogFileProvider.uriForLogFile(this@MainActivity, f))
            putExtra(Intent.EXTRA_SUBJECT, "Machlator log ${f.name}")
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        startActivity(Intent.createChooser(send, tr("Send log ${f.name}", "Отправить лог ${f.name}", "Надіслати лог ${f.name}")))
    }

    private fun exportCurrentLog() {
        val f = selectedLogFile
        if (f == null || !f.exists()) {
            Toast.makeText(this, tr("No active log", "Нет активного лога", "Немає активного лога"), Toast.LENGTH_SHORT).show()
            return
        }
        startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "text/plain"
            putExtra(Intent.EXTRA_TITLE, f.name)
        }, REQ_EXPORT_LOG)
    }

    private fun chooseLogDialog() {
        val logs = allLogFiles()
        if (logs.isEmpty()) {
            Toast.makeText(this, tr("No logs", "Логи отсутствуют", "Логів немає"), Toast.LENGTH_SHORT).show()
            return
        }
        AlertDialog.Builder(this)
            .setTitle(tr("Choose a log file", "Выберите лог-файл", "Виберіть лог-файл"))
            .setItems(logs.map { "${it.name} (${sizeText(it.length())})" }.toTypedArray()) { _, which ->
                selectedLogFile = logs[which]
                loadLatestOrSelectedLog(forceLatest = false)
            }
            .show()
    }

    private fun copyTailToClipboard() {
        val cm = getSystemService(CLIPBOARD_SERVICE) as ClipboardManager
        cm.setPrimaryClip(ClipData.newPlainText("Machlator Log", logPreviewText.text))
        Toast.makeText(this, tr("Log tail copied", "Хвост лога скопирован", "Хвіст лога скопійовано"), Toast.LENGTH_SHORT).show()
    }

    private fun appVersion(): String =
        runCatching { packageManager.getPackageInfo(packageName, 0).versionName }.getOrNull() ?: "?"
}

/**
 * A game that quits and starts another app of its own: The Long Dark's Episode 5 build starts its WINTERMUTE build
 * (tld_dlc/wintermute/tld.app) with the chosen episode in its arguments (2026-12-12). The runtime writes the request to
 * <log folder>/[FILE_NAME] (the program's path, then one argument per line; spawn_prepare in game_runner.cpp); as the
 * game process ends, [handOver] gives it to the game page of the launcher's process ([MainActivity]), which waits for
 * that process to be gone and starts the app named, with the same HOME (on a Mac both run as the same user).
 */
object Relaunch {
    const val FILE_NAME = "machlator_relaunch"
    const val EXTRA_EXE = "relaunch_exe"
    const val EXTRA_ARGS = "relaunch_args"
    const val EXTRA_FROM = "relaunch_from"
    const val EXTRA_DATA_DIR = "relaunch_data_dir"
    const val EXTRA_LOG_DIR = "relaunch_log_dir"

    /** The data folder (HOME's parent) of the game running in this process: the app it starts gets the same one. */
    @Volatile var runningDataDir: String = ""

    /** Any thread of the game process. False when there is no request (or it cannot be read). */
    fun handOver(ctx: Context, file: File): Boolean {
        val lines = runCatching { file.readLines() }.getOrNull() ?: return false
        file.delete()
        val exe = lines.firstOrNull()?.takeIf { it.isNotEmpty() } ?: return false
        val intent = Intent(ctx, MainActivity::class.java)
            .putExtra(EXTRA_EXE, exe)
            .putExtra(EXTRA_ARGS, lines.drop(1).toTypedArray())
            .putExtra(EXTRA_FROM, GameLibrary.current?.id ?: "")
            .putExtra(EXTRA_DATA_DIR, runningDataDir)
            .putExtra(EXTRA_LOG_DIR, file.absoluteFile.parent ?: "")  // the request lies in the asking game's logs folder
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        val start = {
            try {
                ctx.startActivity(intent)
                android.util.Log.i("MLR_RUN", "relaunch: the launcher starts $exe (${lines.size - 1} arguments)")
                true
            } catch (e: RuntimeException) {
                android.util.Log.w("MLR_RUN", "relaunch: $exe was not started: $e")
                false
            }
        }
        if (android.os.Looper.myLooper() == android.os.Looper.getMainLooper()) return start()
        // Started from the main thread, and waited for: the process ends right after this returns.
        val ok = java.util.concurrent.atomic.AtomicBoolean(false)
        val done = java.util.concurrent.CountDownLatch(1)
        android.os.Handler(android.os.Looper.getMainLooper()).post {
            try { ok.set(start()) } finally { done.countDown() }
        }
        done.await(3, java.util.concurrent.TimeUnit.SECONDS)
        return ok.get()
    }
}