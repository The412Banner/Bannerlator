package com.K1rAQu.Machlator

import android.content.Context
import android.os.Environment
import java.io.File

object LogStorage {
    /** The launcher's own preferences (interface language, the game opened last). A game's settings: [gamePrefs]. */
    const val PREFS_NAME = "machlator_prefs"
    const val KEY_GAME_ROOT = "game_root"
    const val KEY_LOG_DIR = "log_dir"                 // until 0.1.252: the log folder setting; removed from prefs on save
    const val KEY_ALARM_SEC = "alarm_sec"
    const val KEY_DEBUG_LOG = "debug_log"
    const val KEY_SHADER_DEBUG = "shader_debug"
    const val KEY_LAST_LOG = "last_log_path"
    const val KEY_RENDER_HEIGHT = "render_height"
    // KEY_GPU_TURBO, KEY_HUD_LOG: read once as the starting values of LiveSettings (0.1.98 moved the
    // values the in-game panel changes into a file of their own); no longer written.
    const val KEY_VK_DRIVER = "vk_driver_id"          // DriverStore id, "" = system driver
    const val KEY_GPU_TURBO = "gpu_turbo"
    const val KEY_PERF_DIAG = "perf_diagnostics"      // GPU profiling / driver stats / ir3 dumps in the log
    const val KEY_GPU_BREADCRUMBS = "gpu_breadcrumbs" // forensic GPU breadcrumbs every run (DEVICE_LOST hunting)
    const val KEY_SPLIT_DRAWS = "split_indexed_draws" // MachlatorJni.SPLIT_DRAWS_*: split large indexed draws (Debug)
    const val KEY_AB_FLAGS = "ab_flags"               // MachlatorJni.AB_* bits: old code paths of the runtime audit (A/B)
    const val KEY_HUD_LOG = "hud_log_rows"            // last log lines in the in-game HUD
    const val KEY_DEBUG_MODE = "debug_mode"           // the debug tab's switch: off = none of its values is applied
    const val KEY_WIDESCREEN = "widescreen"           // 0.1.102-0.1.103 only; now in LiveSettings (read once from here)
    const val KEY_GAME_RAM_MB = "game_ram_mb"         // memory the game is told the machine has, MiB; 0 = real
    const val KEY_DISCORD_STUB = "discord_stub"       // a bundled Discord SDK replaced by the runtime's stub (default on)
    const val KEY_STEAM_DRM_FREE = "steam_drm_free"   // offline Steam API pretends init succeeded (default off)
    const val KEY_MAC_ADDRESS = "mac_address"         // Mac App Store game: en0 address of the Mac it came from ("" = none)
    const val KEY_LAST_MAC_ADDRESS = "last_mac_address" // global prefs: last valid Mac en0 address entered, reused for new games
    const val KEY_APP_STORE_CHECK = "app_store_check" // true if Mac App Store receipt check (exit 173) was observed
    const val KEY_PSO_WARMUP = "pso_warmup"           // up to 0.3.86, now LiveSettings.startupBuild
    const val KEY_TU_DEBUG = "tu_debug_flags"         // checked TU_DEBUG flags, comma separated
    const val KEY_TU_DEBUG_EXTRA = "tu_debug_extra"   // free-form extra TU_DEBUG flags
    const val KEY_TU_AUTOTUNE = "tu_autotune_algo"    // TU_AUTOTUNE_ALGO value, "" = driver default
    const val KEY_IR3_DEBUG = "ir3_shader_debug"      // IR3_SHADER_DEBUG value, "" = unset

    const val DEFAULT_GAME_ROOT = "/sdcard/cyport-android/game"

    /** Logs live in the game folder's "logs" subfolder (0.1.253): one path to choose on the SYSTEM tab. */
    const val LOG_SUBDIR = "logs"

    /** Settings of the game the screen works on ([GameLibrary.current]); the launcher's own when there is none. */
    fun gamePrefs(ctx: Context): android.content.SharedPreferences =
        ctx.getSharedPreferences(GameLibrary.current?.let { GameLibrary.prefsName(it.id) } ?: PREFS_NAME, Context.MODE_PRIVATE)

    /** The folder that holds the current game's .app; [DEFAULT_GAME_ROOT] when no game is selected. */
    fun gameRoot(ctx: Context): String = GameLibrary.current?.dataRoot?.takeIf { it.isNotEmpty() } ?: DEFAULT_GAME_ROOT

    /**
     * <game folder>/logs, the game folder being the one that holds the current game's .app. Without all-files access,
     * or while the .app is not there (a missing folder must not get a logs folder), logs go to the app's own folder.
     */
    fun getLogsDir(ctx: Context): File {
        val game = GameLibrary.current
        if (game != null && game.isNet) return netLogsDir(ctx, game).apply { mkdirs() }
        val root = File(gameRoot(ctx))
        if (game != null && Environment.isExternalStorageManager() && File(game.appDir).isDirectory) {
            val chosen = File(root, LOG_SUBDIR)
            chosen.mkdirs()
            if (chosen.isDirectory) return chosen
        }
        return File(ctx.getExternalFilesDir(null) ?: ctx.filesDir, "logs").apply { mkdirs() }
    }

    /**
     * Logs of a game run from a PC: its folder is the PC's and stays untouched, so they go to the app's own log folder,
     * Android/data/<package>/files/logs/net_<id>/ (a file manager and the launcher's log buttons reach it).
     */
    fun netLogsDir(ctx: Context, game: GameEntry): File =
        File(File(ctx.getExternalFilesDir(null) ?: ctx.filesDir, LOG_SUBDIR), "net_" + GameLibrary.safeId(game.id))
}
