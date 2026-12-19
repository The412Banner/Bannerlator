package com.winlator.star.macgames

import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.graphics.BitmapFactory
import android.os.Build
import android.util.Log
import com.winlator.star.container.Container
import com.winlator.star.container.ContainerManager
import com.winlator.star.container.Shortcut
import com.winlator.star.container.ShortcutOrder
import com.winlator.star.core.FileUtils
import org.json.JSONObject
import java.io.File

/**
 * Mac games in the Games list ("+" → Mac game): native macOS arm64 games run by Machlator (machlator/, K1rAQu,
 * MIT), straight on the phone, with no Wine and no container.
 *
 * Machlator keeps the games itself (its library, `files/library/games.json`, with each game's settings, saves and
 * shader cache under `files/games/`). Bannerlator lists each of them as a plain `.desktop` entry in its own home,
 * `files/mac-games/` — a [Container] envelope with a reserved id, like the Android games' ([com.winlator.star.androidgames.AndroidGames]),
 * so cards, covers, rename and remove work unchanged. [sync] keeps the entries in step with Machlator's library.
 * Bannerlator's own screens add them ([MacAdd]: a game folder with its .app, or a .dmg to unpack), set them up
 * ([MacSettings]) and start them ([launch]: Machlator's game screen under Bannerlator's launch screen).
 */
object MacGames {
    private const val TAG = "MacGames"

    /** Never a real container's id; the Linux settings are -7, the Android games' home -8. */
    const val CONTAINER_ID = -9
    const val DIR = "mac-games"
    /** What the "Container" sort and the properties sheet call the home. */
    const val NAME = "Mac"
    const val STORE_SOURCE = "mac"
    /** The Machlator library id ([com.K1rAQu.Machlator.GameEntry.id]) an entry stands for. */
    const val EXTRA_GAME_ID = "macGameId"

    /** Exec is never run; it keeps the "wine " prefix every shortcut has (Shortcut cuts its path at it). */
    private const val EXEC_PREFIX = "wine mac:"

    /** Machlator's own floor: Android 12. */
    @JvmStatic
    fun supported(): Boolean = Build.VERSION.SDK_INT >= Build.VERSION_CODES.S

    @JvmStatic
    fun isHome(id: Int): Boolean = id == CONTAINER_ID

    @JvmStatic
    fun isHome(container: Container?): Boolean = container != null && container.id == CONTAINER_ID

    @JvmStatic
    fun gameIdOf(shortcut: Shortcut?): String? {
        if (shortcut == null) return null
        if (shortcut.getExtra("storeSource") != STORE_SOURCE) return null
        return shortcut.getExtra(EXTRA_GAME_ID).takeIf { it.isNotBlank() }
    }

    /** Any Mac card: a game, or one still being installed from a disk image ([installingPath]). */
    @JvmStatic
    fun isMacEntry(shortcut: Shortcut?): Boolean = shortcut != null && shortcut.getExtra("storeSource") == STORE_SOURCE

    /** A card added while its disk image is being installed: the .app folder the install makes. */
    const val EXTRA_INSTALLING = "macInstalling"

    @JvmStatic
    fun installingPath(shortcut: Shortcut?): String? =
        if (isMacEntry(shortcut)) shortcut!!.getExtra(EXTRA_INSTALLING).takeIf { it.isNotBlank() } else null

    /**
     * Where the install into [path] stands, for its card's bar: 0..1 while unpacking, 2..3 while the image is checked,
     * -1 while it starts, -2 paused or stopped (its journal is kept: Play continues it), null when nothing installs there.
     */
    @JvmStatic
    fun installFraction(ctx: Context, path: String): Float? {
        val job = com.K1rAQu.Machlator.DmgInstallJob
        if (job.running && job.dest?.absolutePath == path) {
            if (job.total <= 0) return -1f
            val f = (job.done.toFloat() / job.total).coerceIn(0f, 1f)
            // While the image is checked: 2..3 (the card says "Check"), while it unpacks: 0..1.
            return if (job.phase == com.K1rAQu.Machlator.DmgInstaller.PHASE_VERIFY) 2f + f else f
        }
        val pending = runCatching { job.installer(ctx.applicationContext).pending() }.getOrNull()
        return if (pending?.dest?.absolutePath == path) -2f else null
    }

    /**
     * A game's title from its disk image's file name, as images are usually named: "The.Long.Dark.v2.54.Incl.DLC.MacOS-U2B"
     * becomes "The Long Dark" (words up to the first version, edition or platform word). Null when nothing is left.
     */
    @JvmStatic
    fun titleFromImage(file: File): String? {
        val base = file.name.substringBeforeLast('.')
        val cut = Regex("""(?i)([ ._\-]v\d|[ ._\-]\d+\.\d+|[ ._\-](incl|including|dlc|macos|osx|mac|gog|steam|setup|build|repack|multi\d*|x64|arm64|universal|update)(?=[ ._\-]|$)|-[A-Za-z0-9]+$)""")
            .find(base)?.range?.first ?: base.length
        return base.substring(0, cut).replace(Regex("[._]+"), " ").trim().takeIf { it.length >= 2 }
    }

    /** A portrait cover (600x900) from SteamGridDB for [name], the same source as Bannerlator's "Cover art". Blocking. */
    @JvmStatic
    fun fetchCover(name: String): android.graphics.Bitmap? = runCatching {
        val arr = org.json.JSONArray(com.winlator.star.store.StarLaunchBridge.sgdbFetchGridsJson(name))
        for (i in 0 until minOf(arr.length(), 3)) {
            val url = arr.getJSONObject(i).optString("url").takeIf { it.isNotEmpty() } ?: continue
            val c = java.net.URL(url).openConnection() as java.net.HttpURLConnection
            c.connectTimeout = 15000; c.readTimeout = 20000
            val bmp = try { BitmapFactory.decodeStream(c.inputStream) } finally { c.disconnect() }
            if (bmp != null) return@runCatching bmp
        }
        null
    }.getOrNull()

    /** Gives the card in [file] a cover from SteamGridDB when it has none, off the caller's thread; then [done]. */
    @JvmStatic
    fun coverLater(home: Container, file: File, name: String, done: (() -> Unit)? = null) {
        Thread({
            try {
                val sc = Shortcut(home, file)
                if (sc.customCoverArtPath?.let { File(it).isFile } != true) {
                    fetchCover(name)?.let { sc.saveCustomCoverArt(it); Log.i(TAG, "cover for $name") }
                }
            } catch (e: Exception) {
                Log.w(TAG, "cover for $name", e)
            }
            done?.invoke()
        }, "mac-cover").start()
    }

    /** The card of a game being installed into [dest] (…/Name.app), shown with a bar until [sync] makes it the game's. */
    @JvmStatic
    fun addInstalling(ctx: Context, manager: ContainerManager, name: String, dest: File, iconPng: ByteArray? = null) {
        val home = manager.getMacGamesContainer()
        val desktopDir = home.desktopDir
        if (!desktopDir.isDirectory && !desktopDir.mkdirs()) return
        var base = safeName(name, name)
        var n = 2
        while (File(desktopDir, "$base.desktop").exists()) base = "${safeName(name, name)} (Mac $n)".also { n++ }
        val bitmap = iconPng?.let { BitmapFactory.decodeByteArray(it, 0, it.size) }
        var iconName: String? = null
        if (bitmap != null) {
            val iconsDir = home.getIconsDir(64)
            if (iconsDir != null && (iconsDir.isDirectory || iconsDir.mkdirs()) && FileUtils.saveBitmapToFile(bitmap, File(iconsDir, "$base.png"))) iconName = base
        }
        val text = buildString {
            append("[Desktop Entry]\nName=").append(name).append('\n')
            if (iconName != null) append("Icon=").append(iconName).append('\n')
            append("Exec=").append(EXEC_PREFIX).append("installing\n")
            append("Type=Application\nStartupWMClass=mac\n\n[Extra Data]\n")
            append("storeSource=").append(STORE_SOURCE).append('\n')
            append(EXTRA_INSTALLING).append('=').append(dest.absolutePath).append('\n')
            append("eos=0\n")
            append(ShortcutOrder.addedAtLine(System.currentTimeMillis()))
        }
        val file = File(desktopDir, "$base.desktop")
        if (!FileUtils.writeString(file, text)) {
            Log.w(TAG, "could not write the installing card of $name")
            return
        }
        // Cover: SteamGridDB's for the name, else the game's own icon.
        coverLater(home, file, name) {
            if (bitmap != null) runCatching {
                val sc = Shortcut(home, file)
                if (sc.customCoverArtPath?.let { File(it).isFile } != true) sc.saveCustomCoverArt(bitmap)
            }
        }
    }

    /** Play on a card still installing: says how far it is, or continues a paused install. Null = nothing to say. */
    @JvmStatic
    fun installingMessage(ctx: Context, shortcut: Shortcut): String? {
        val path = installingPath(shortcut) ?: return null
        val job = com.K1rAQu.Machlator.DmgInstallJob
        val f = installFraction(ctx, path)
        return when {
            f == null -> "The install of ${shortcut.name} did not finish. Remove the card and add the game again."
            f == -2f -> {
                val plan = runCatching { job.installer(ctx.applicationContext).pending() }.getOrNull()
                if (plan != null && !job.running) {
                    job.start(ctx.applicationContext, plan)
                    MacInstallService.start(ctx.applicationContext, shortcut.name)
                    "Installing ${shortcut.name} again from where it stopped"
                } else "${shortcut.name} is waiting to install"
            }
            f < 0f -> "${shortcut.name} is getting ready to install"
            f >= 2f -> "${shortcut.name}: checking the disk image, ${((f - 2f) * 100).toInt()} %"
            else -> "${shortcut.name} is installing: ${(f * 100).toInt()} %"
        }
    }

    /** The home envelope, built from the app's defaults (nothing to configure); [ContainerManager] keeps one. */
    @JvmStatic
    fun homeContainer(context: Context, manager: ContainerManager): Container {
        val root = File(context.filesDir, DIR)
        root.mkdirs()
        val container = Container(CONTAINER_ID, manager)
        container.rootDir = root
        try {
            val data = JSONObject()
            Container.checkObsoleteOrMissingProperties(data)
            data.put("name", NAME)
            container.loadData(data)
        } catch (e: Exception) {
            Log.w(TAG, "could not load defaults into the Mac games home", e)
        }
        container.name = NAME
        return container
    }

    /** Machlator's own library screen (games, drivers, settings): kept for the Mac engine's extras, not used by cards. */
    @JvmStatic
    fun openLibrary(context: Context): Boolean = start(context,
        Intent(context, com.K1rAQu.Machlator.LibraryActivity::class.java))

    private fun start(context: Context, intent: Intent): Boolean {
        if (!supported()) return false
        if (context !is android.app.Activity) intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        return try {
            context.startActivity(intent)
            true
        } catch (e: ActivityNotFoundException) {
            Log.w(TAG, "Machlator screen missing", e)
            false
        } catch (e: RuntimeException) {
            Log.w(TAG, "could not open Machlator", e)
            false
        }
    }

    /** Machlator's own process names (its game screen ":game", its Steam host ":steam"). */
    @JvmStatic
    fun isMachlatorProcess(): Boolean {
        val name = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) android.app.Application.getProcessName() else return false
        return name.endsWith(":game") || name.endsWith(":steam")
    }

    // ---------------------------------------------------------------- playing

    /** Bannerlator's driver choice for a Mac game, in the game's Machlator settings: a driver id, [SYSTEM_DRIVER] or unset. */
    const val KEY_BL_DRIVER = "bl_vk_driver"
    /** Set once Bannerlator has put a game on its Direct controller (so a later change on the settings page stays). */
    const val KEY_BL_DIRECT_SET = "bl_direct_controller_set"
    const val SYSTEM_DRIVER = "system"

    /** The cover Bannerlator shows for a card (launch and exit screens), or "". */
    private fun coverPath(shortcut: Shortcut): String =
        shortcut.customCoverArtPath?.takeIf { File(it).isFile }
            ?: shortcut.iconFile?.takeIf { it.isFile }?.path ?: ""

    /**
     * Play: the Mac engine's game screen, started straight from Bannerlator with the game's settings (Bannerlator's
     * Mac settings page writes them), under Bannerlator's launch screen ([MacGameScreen]). Null when it started, else
     * what to tell the player.
     */
    @JvmStatic
    fun launch(context: Context, shortcut: Shortcut): String? {
        installingMessage(context, shortcut)?.let { return it }
        val id = gameIdOf(shortcut) ?: return "Not a Mac game"
        if (!supported()) return "Mac games need Android 12 or newer"
        val app = context.applicationContext
        val game = com.K1rAQu.Machlator.GameLibrary.select(app, id) ?: return "${shortcut.name} is not in the Mac library any more"
        when (game.verdict()) {
            com.K1rAQu.Machlator.GameEntry.Verdict.MISSING -> return "The game's files are not there: ${game.appDir}"
            com.K1rAQu.Machlator.GameEntry.Verdict.BROKEN -> return game.shownProblem()
            else -> {}
        }
        if (!android.os.Environment.isExternalStorageManager()) return "Allow all-files access for Bannerlator first"
        val exe = File(game.exePath)
        if (!exe.isFile || !exe.canRead()) return "The game's program is not readable: ${exe.path}"
        val p = com.K1rAQu.Machlator.LogStorage.gamePrefs(app)
        // Bannerlator's Direct controller for Mac games: the pad goes straight to the game's controller (never into
        // the Mac engine's mouse-and-keys mode) and gyro aiming is off, set once per game; the Mac settings page's
        // Controller row changes it.
        if (!p.getBoolean(KEY_BL_DIRECT_SET, false)) {
            runCatching {
                val l = com.K1rAQu.Machlator.LiveSettings.load(app)
                l.padMode = com.K1rAQu.Machlator.PadMode.GAMEPAD
                l.gyroMode = 0
                l.save(app)
            }.onFailure { Log.w(TAG, "could not set the Direct controller", it) }
            p.edit().putBoolean(KEY_BL_DIRECT_SET, true).apply()
        }
        val live = com.K1rAQu.Machlator.LiveSettings.load(app)
        val (driverDir, driverLib) = driverFor(app, p)
        val logs = com.K1rAQu.Machlator.LogStorage.getLogsDir(app).apply { mkdirs() }
        val stamp = java.text.SimpleDateFormat("yyyyMMdd_HHmmss", java.util.Locale.US).format(java.util.Date())
        val logFile = File(logs, "machlator_$stamp.log")
        p.edit().putString(com.K1rAQu.Machlator.LogStorage.KEY_LAST_LOG, logFile.absolutePath).apply()
        val dataDir = com.K1rAQu.Machlator.GameLibrary.dataDir(app, id).apply { mkdirs() }
        val height = p.getInt(com.K1rAQu.Machlator.LogStorage.KEY_RENDER_HEIGHT, com.K1rAQu.Machlator.GameActivity.DEFAULT_RENDER_HEIGHT)
        val (_, w, h) = com.K1rAQu.Machlator.GameActivity.resolutionForHeight(height)
        val lsfg = listOf(com.winlator.star.core.LsfgNative.losslessDll(app), com.K1rAQu.Machlator.Components.lsfgDll(app))
            .firstOrNull { it.isFile }?.absolutePath ?: ""
        val G = com.K1rAQu.Machlator.GameActivity
        val intent = Intent(context, com.K1rAQu.Machlator.GameActivity::class.java).apply {
            putExtra(G.EXTRA_STEAM_APP_ID, 0)
            putExtra(G.EXTRA_GAME_ROOT, game.dataRoot.trim())
            putExtra(G.EXTRA_GAME_ID, game.id)
            putExtra(G.EXTRA_PROFILE_ID, game.profileId)
            putExtra(G.EXTRA_APP_BUNDLE, game.appDir)
            putExtra(G.EXTRA_EXE_PATH, exe.absolutePath)
            putExtra(G.EXTRA_DATA_DIR, dataDir.absolutePath)
            putExtra(G.EXTRA_LOG_PATH, logFile.absolutePath)
            putExtra(G.EXTRA_ALARM_SEC, 0)
            putExtra(G.EXTRA_DEBUG_MODE, false)
            putExtra(G.EXTRA_DEBUG_LOG, false)
            putExtra(G.EXTRA_SHADER_DEBUG, false)
            putExtra(G.EXTRA_PSO_WARMUP_ONLY, false)
            putExtra(G.EXTRA_RENDER_WIDTH, w)
            putExtra(G.EXTRA_RENDER_HEIGHT, h)
            putExtra(G.EXTRA_VK_DRIVER_DIR, driverDir)
            putExtra(G.EXTRA_VK_DRIVER_LIB, driverLib)
            putExtra(G.EXTRA_TU_DEBUG, "")
            putExtra(G.EXTRA_TU_AUTOTUNE, "")
            putExtra(G.EXTRA_IR3_DEBUG, "")
            putExtra(G.EXTRA_GPU_TURBO, live.gpuTurbo)
            putExtra(G.EXTRA_PERF_DIAG, false)
            putExtra(G.EXTRA_GPU_BREADCRUMBS, false)
            putExtra(G.EXTRA_SPLIT_DRAWS, com.K1rAQu.Machlator.MachlatorJni.SPLIT_DRAWS_AUTO)
            putExtra(G.EXTRA_AB_FLAGS, 0)
            putExtra(G.EXTRA_LSFG_DLL, lsfg)
            putExtra(G.EXTRA_GAME_RAM_MB, p.getInt(com.K1rAQu.Machlator.LogStorage.KEY_GAME_RAM_MB, 0))
            putExtra(G.EXTRA_DISCORD_STUB, p.getBoolean(com.K1rAQu.Machlator.LogStorage.KEY_DISCORD_STUB, true))
            // Steam games start without the Steam client: the Mac engine's offline Steam API (Bannerlator's Goldberg
            // for Mac games). On unless the game's Steam setting says Off.
            putExtra(G.EXTRA_STEAM_DRM_FREE, steamOffline(p))
            val appStore = game.store == "App Store" || p.getBoolean(com.K1rAQu.Machlator.LogStorage.KEY_APP_STORE_CHECK, false)
            putExtra(G.EXTRA_MAC_ADDRESS, if (appStore) p.getString(com.K1rAQu.Machlator.LogStorage.KEY_MAC_ADDRESS, "") ?: "" else "")
            putExtra(com.K1rAQu.Machlator.BannerlatorHost.EXTRA_BL_LAUNCH, true)
            putExtra(com.K1rAQu.Machlator.BannerlatorHost.EXTRA_BL_TITLE, shortcut.name)
            putExtra(com.K1rAQu.Machlator.BannerlatorHost.EXTRA_BL_COVER, coverPath(shortcut))
        }
        try {
            com.K1rAQu.Machlator.StoreJob.pauseForGame(app)
        } catch (e: Throwable) {
            Log.w(TAG, "could not pause the Mac store downloads", e)
        }
        Log.i(TAG, "starting ${game.id} (${exe.path}) at ${w}x$h, driver ${driverLib.ifEmpty { "system" }}")
        return if (start(context, intent)) null else "Couldn't open ${shortcut.name}"
    }

    /** Steam games run offline (no Steam client) unless the game's Steam setting is Off. */
    @JvmStatic
    fun steamOffline(p: android.content.SharedPreferences): Boolean =
        p.getBoolean(com.K1rAQu.Machlator.LogStorage.KEY_STEAM_DRM_FREE, true)

    /**
     * The graphics driver for a start: Bannerlator's pick (one of its installed or bundled drivers, or the phone's own),
     * else the Mac engine's own choice. ("", "") = the phone's driver.
     */
    private fun driverFor(ctx: Context, p: android.content.SharedPreferences): Pair<String, String> {
        val pick = p.getString(KEY_BL_DRIVER, "") ?: ""
        if (pick == SYSTEM_DRIVER) return "" to ""
        if (pick.isNotEmpty()) {
            val manager = com.winlator.star.contents.AdrenotoolsManager(ctx)
            if (manager.isFromResources(pick)) manager.extractDriverFromResources(pick)
            val lib = manager.getLibraryName(pick)
            val dir = File(manager.getDriverPath(pick))
            if (lib.isNotEmpty() && File(dir, lib).isFile) return dir.absolutePath to lib
            Log.w(TAG, "driver $pick is not installed (any more); the Mac engine's choice is used")
        }
        val own = com.K1rAQu.Machlator.DriverStore.find(ctx, p.getString(com.K1rAQu.Machlator.LogStorage.KEY_VK_DRIVER, "") ?: "")
        return (own?.dir?.absolutePath ?: "") to (own?.libraryName ?: "")
    }

    /**
     * Takes a removed card's game out of Machlator's library too (its files, saves and settings stay), so the next
     * [sync] does not bring the card back.
     */
    @JvmStatic
    fun forget(context: Context, shortcut: Shortcut) {
        val id = gameIdOf(shortcut) ?: return
        if (!supported()) return
        try {
            com.K1rAQu.Machlator.GameLibrary.remove(context.applicationContext, id, deleteData = false)
        } catch (e: Throwable) {
            Log.w(TAG, "could not take $id out of the Mac library", e)
        }
        deleteArt(shortcut)
    }

    /** Drops an entry's tile and cover from the home (only files inside it). */
    @JvmStatic
    fun deleteArt(shortcut: Shortcut) {
        val home = shortcut.container ?: return
        if (!isHome(home)) return
        val root = home.rootDir?.path ?: return
        shortcut.iconFile?.takeIf { it.isFile && it.path.startsWith(root) }?.let {
            it.delete()
            Shortcut.originalOf(it).delete()
        }
        shortcut.customCoverArtPath?.takeIf { it.startsWith(root) }?.let {
            File(it).delete()
            Shortcut.originalOf(File(it)).delete()
        }
    }

    /** A file name the desktop dir accepts, from the game's name. */
    private fun safeName(name: String, id: String): String =
        name.replace(Regex("""[\\/:*?"<>|\r\n]"""), "_").trim().ifEmpty { id.replace(Regex("""[^A-Za-z0-9._-]"""), "_") }

    private fun extraOf(text: String, key: String): String? {
        var section = ""
        for (raw in text.lineSequence()) {
            val line = raw.trim()
            if (line.startsWith("[")) { section = line.substringAfter('[').substringBefore(']'); continue }
            if (section != "Extra Data") continue
            val eq = line.indexOf('=')
            if (eq > 0 && line.substring(0, eq) == key) return line.substring(eq + 1).takeIf { it.isNotEmpty() }
        }
        return null
    }

    private fun desktopEntry(name: String, id: String, iconName: String?, addedAt: Long): String = buildString {
        append("[Desktop Entry]\n")
        append("Name=").append(name).append('\n')
        if (!iconName.isNullOrEmpty()) append("Icon=").append(iconName).append('\n')
        append("Exec=").append(EXEC_PREFIX).append(id).append('\n')
        append("Type=Application\n")
        append("StartupWMClass=mac\n")
        append('\n')
        append("[Extra Data]\n")
        append("storeSource=").append(STORE_SOURCE).append('\n')
        append(EXTRA_GAME_ID).append('=').append(id).append('\n')
        append("eos=0\n")
        if (addedAt > 0L) append(ShortcutOrder.addedAtLine(addedAt))
    }

    /**
     * Brings the home's entries in step with Machlator's library: a card for every game in it, none for a game no
     * longer there. Cheap when nothing changed (one small JSON file and a directory listing). Blocking.
     */
    @JvmStatic
    fun sync(context: Context, home: Container) {
        if (!supported()) return
        val games = try {
            com.K1rAQu.Machlator.GameLibrary.load(context.applicationContext)
        } catch (e: Throwable) {
            Log.w(TAG, "could not read the Mac library", e)
            return
        }
        val desktopDir = home.desktopDir
        if (!desktopDir.isDirectory && !desktopDir.mkdirs()) return
        val byId = HashMap<String, File>()
        desktopDir.listFiles { f -> f.name.endsWith(".desktop") }?.forEach { f ->
            val text = try { f.readText() } catch (_: Exception) { return@forEach }
            if (extraOf(text, "storeSource") != STORE_SOURCE) return@forEach
            // An installing card whose game is in the library now: the game's own card (made below) takes over.
            val installing = extraOf(text, EXTRA_INSTALLING)
            if (installing != null) {
                // Installed: the card becomes the game's, keeping its name, icon and cover.
                val game = games.firstOrNull { it.appDir == installing }
                if (game != null) {
                    val now = text.lineSequence().filter { !it.startsWith("$EXTRA_INSTALLING=") }
                        .map { if (it.startsWith("Exec=")) "Exec=$EXEC_PREFIX${game.id}" else it }.toMutableList()
                    val at = now.indexOfFirst { it.trim() == "[Extra Data]" }
                    if (at >= 0) now.add(at + 1, "$EXTRA_GAME_ID=${game.id}")
                    if (FileUtils.writeString(f, now.joinToString("\n").trimEnd() + "\n")) {
                        byId[game.id] = f
                        Log.i(TAG, "installed: $installing as ${game.id}")
                    }
                }
                return@forEach
            }
            extraOf(text, EXTRA_GAME_ID)?.let { byId[it] = f }
        }
        val wanted = games.map { it.id }.toHashSet()
        for ((id, f) in byId) {
            if (id in wanted) continue
            try { deleteArt(Shortcut(home, f)) } catch (_: Exception) {}
            f.delete()
            Log.i(TAG, "dropped the card of $id (no longer in the Mac library)")
        }
        for (g in games) {
            if (g.id in byId) continue
            val wantedName = safeName(g.name, g.id)
            var base = wantedName
            if (File(desktopDir, "$base.desktop").exists()) base = "$wantedName (Mac)"
            var n = 2
            while (File(desktopDir, "$base.desktop").exists()) base = "$wantedName (Mac $n)".also { n++ }
            val icon = com.K1rAQu.Machlator.GameLibrary.iconFile(context.applicationContext, g.id)
            val bitmap = if (icon.isFile) BitmapFactory.decodeFile(icon.path) else null
            var iconName: String? = null
            if (bitmap != null) {
                val iconsDir = home.getIconsDir(64)
                if (iconsDir != null && (iconsDir.isDirectory || iconsDir.mkdirs()) &&
                    FileUtils.saveBitmapToFile(bitmap, File(iconsDir, "$base.png"))
                ) iconName = base
            }
            val file = File(desktopDir, "$base.desktop")
            if (!FileUtils.writeString(file, desktopEntry(g.name, g.id, iconName, System.currentTimeMillis()))) {
                Log.w(TAG, "could not write $file")
                continue
            }
            coverLater(home, file, g.name) {
                if (bitmap != null) runCatching {
                    val sc = Shortcut(home, file)
                    if (sc.customCoverArtPath?.let { File(it).isFile } != true) sc.saveCustomCoverArt(bitmap)
                }
            }
            Log.i(TAG, "added a card for ${g.id} as '$base'")
        }
    }
}
