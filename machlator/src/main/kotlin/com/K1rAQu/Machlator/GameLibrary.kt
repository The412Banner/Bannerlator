package com.K1rAQu.Machlator

import android.content.Context
import android.os.Environment
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

/**
 * One game of the library: what [MacBundles.inspect] read from its .app when it was added or last changed. The key
 * ([id]) is the bundle id (CFBundleIdentifier), with a tag for a further bundle of the same id ([LibraryIds]); the
 * game's settings and caches in the app's own storage are filed under it.
 */
class GameEntry(
    /** The library's key of the game. Not always the bundle's identifier: that is [bundleId]. */
    val id: String,
    val name: String,
    val version: String,
    val appDir: String,
    val exePath: String,
    /** The folder that holds the .app: the game's working directory, and where its logs folder goes. */
    val dataRoot: String,
    val engine: String,
    val store: String,
    val arch: String,
    /** Why the bundle cannot be started (no executable, x86_64 only ...), in English; "" when nothing is wrong. */
    val problem: String,
    /** The runtime's game profile for this bundle id (runtime/game/game_profile.hpp), "" when there is none. */
    val profileId: String,
    val exeSize: Long,
    val exeMtime: Long,
    val plistMtime: Long,
    /** The game changed on disk (another version or executable) since the player last opened it. */
    val updated: Boolean = false,
    /** The wrapper the bundle's files show ("eON", "Cider", "Wine"; [WrapperCheck]), "" for none. */
    val wrapper: String = "",
    /** Which checks the entry was read with ([GameLibrary.CHECKS]); an entry of older checks is read again. */
    val checks: Int = 0,
    /** Who put the game's files on the phone: "steam" / "gog" (the Store tab), "dmg" (a disk image); "" = the player. */
    val installedBy: String = "",
    /** The folder that installation made for this game (all of it is the game's); "" when the player added the game. */
    val installDir: String = "",
    /**
     * A game run from a PC over the local network (NetHosts.kt, runtime/vfs): the paired PC's id, its shared folder
     * and the game folder (the one holding the .app) inside it. "" for a game on the phone. [appDir], [exePath] and
     * [dataRoot] of such a game point into its local mirror, files/games/<id>/netcache/tree.
     */
    val netHost: String = "",
    val netRoot: String = "",
    val netBase: String = "",
    /**
     * The game's name in the store it was installed from (Steam, GOG, Epic), "" for none. When set, it is [name]: the
     * bundle's own names are often short or a build target ("DDLC", "fm", "DeadIsland2"); the store's is the title.
     */
    val storeTitle: String = "",
    /**
     * The store's own id of the game it installed (Steam app id, GOG product id, Epic app name), "" for none. With
     * [installedBy] and [installDir] it says which store tab shows the game as installed (0.2.17: the tabs matched by
     * folder name only, so a game installed from one store showed as installed in every store that lists it).
     */
    val storeAppId: String = "",
    /** The bundle's launch script as [LaunchScript] read it: arguments, "KEY=VALUE" variables, working folder. */
    val launchArgs: List<String> = emptyList(),
    val launchEnv: List<String> = emptyList(),
    val launchCwd: String = "",
    /** [problem] in Russian ("" when there is none, or for an entry read before 0.2.91: English then shows). */
    val problemRu: String = "",
    /** [problem] in Ukrainian, the same way. */
    val problemUk: String = "",
) {
    val isNet: Boolean get() = netHost.isNotEmpty()

    /** The bundle's CFBundleIdentifier: what the game itself, its profile and its save archives go by. */
    val bundleId: String get() = LibraryIds.bundleIdOf(id)

    /** [problem] for the player, in the interface language. */
    fun shownProblem(): String = when {
        wrapper.isNotEmpty() -> tr("A Windows game in a $wrapper wrapper (eON, Cider or Wine): Machlator will not run it.",
            "Windows-игра в обёртке $wrapper (eON, Cider или Wine): Machlator её не запустит.",
            "Windows-гра в обгортці $wrapper (eON, Cider або Wine): Machlator її не запустить.")
        L10n.russian && problemRu.isNotEmpty() -> problemRu
        L10n.ukrainian && problemUk.isNotEmpty() -> problemUk
        else -> problem
    }

    enum class Verdict { SUPPORTED, TRY, BROKEN, MISSING }

    /**
     * SUPPORTED only for a game the player confirmed playable ([GameLibrary.CONFIRMED]). A profile alone does not make a
     * game supported: Palworld's (2026-12-07) holds only diagnostics, and the game is not playable yet.
     */
    fun verdict(): Verdict = when {
        !File(appDir).isDirectory -> Verdict.MISSING
        problem.isNotEmpty() -> Verdict.BROKEN
        GameLibrary.isConfirmed(this) -> Verdict.SUPPORTED
        else -> Verdict.TRY
    }

    fun toJson(): JSONObject = JSONObject()
        .put("id", id).put("name", name).put("version", version).put("appDir", appDir).put("exePath", exePath)
        .put("dataRoot", dataRoot).put("engine", engine).put("store", store).put("arch", arch).put("problem", problem)
        .put("profileId", profileId).put("exeSize", exeSize).put("exeMtime", exeMtime).put("plistMtime", plistMtime)
        .put("updated", updated).put("wrapper", wrapper).put("checks", checks)
        .put("installedBy", installedBy).put("installDir", installDir)
        .put("netHost", netHost).put("netRoot", netRoot).put("netBase", netBase).put("storeTitle", storeTitle)
        .put("storeAppId", storeAppId).put("launchArgs", JSONArray(launchArgs)).put("launchEnv", JSONArray(launchEnv))
        .put("launchCwd", launchCwd).put("problemRu", problemRu).put("problemUk", problemUk)

    fun copy(updated: Boolean): GameEntry = GameEntry(id, name, version, appDir, exePath, dataRoot, engine, store, arch,
        problem, profileId, exeSize, exeMtime, plistMtime, updated, wrapper, checks, installedBy, installDir,
        netHost, netRoot, netBase, storeTitle, storeAppId, launchArgs, launchEnv, launchCwd, problemRu, problemUk)

    /** The entry with the store's id of the game ([storeAppId]). */
    fun withStoreAppId(appId: String): GameEntry = GameEntry(id, name, version, appDir, exePath, dataRoot, engine, store,
        arch, problem, profileId, exeSize, exeMtime, plistMtime, updated, wrapper, checks, installedBy, installDir,
        netHost, netRoot, netBase, storeTitle, appId, launchArgs, launchEnv, launchCwd, problemRu, problemUk)

    /** The entry named as the store names the game ([storeTitle]). */
    fun withStoreTitle(title: String): GameEntry = GameEntry(id, title, version, appDir, exePath, dataRoot, engine, store,
        arch, problem, profileId, exeSize, exeMtime, plistMtime, updated, wrapper, checks, installedBy, installDir,
        netHost, netRoot, netBase, title, storeAppId, launchArgs, launchEnv, launchCwd, problemRu, problemUk)

    companion object {
        fun fromJson(o: JSONObject): GameEntry = GameEntry(
            o.getString("id"), o.optString("name"), o.optString("version"), o.getString("appDir"), o.optString("exePath"),
            o.optString("dataRoot"), o.optString("engine"), o.optString("store"), o.optString("arch"), o.optString("problem"),
            o.optString("profileId"), o.optLong("exeSize"), o.optLong("exeMtime"), o.optLong("plistMtime"),
            o.optBoolean("updated"), o.optString("wrapper"), o.optInt("checks"),
            o.optString("installedBy"), o.optString("installDir"),
            o.optString("netHost"), o.optString("netRoot"), o.optString("netBase"),
            o.optString("storeTitle"),
            o.optString("storeAppId"),
            strings(o.optJSONArray("launchArgs")), strings(o.optJSONArray("launchEnv")), o.optString("launchCwd"),
            o.optString("problemRu"), o.optString("problemUk"),
        )

        private fun strings(a: JSONArray?): List<String> = if (a == null) emptyList() else (0 until a.length()).map { a.optString(it) }

        /** [id]: the library's key of the entry ([LibraryIds.keyFor]); the bundle's identifier when none is given. */
        fun fromBundle(b: MacBundle, updated: Boolean = false, installedBy: String = "", installDir: String = "",
                       netHost: String = "", netRoot: String = "", netBase: String = "", storeTitle: String = "",
                       storeAppId: String = "", id: String = b.bundleId): GameEntry {
            val plist = MacBundles.child(MacBundles.child(b.appDir, "Contents"), "Info.plist")
            return GameEntry(
                id = id, name = storeTitle.ifEmpty { b.name }, version = b.version, appDir = b.appDir.absolutePath,
                exePath = b.executable?.absolutePath ?: "", dataRoot = b.dataRoot.absolutePath, engine = b.engine,
                store = b.store, arch = b.arch.describe(), problem = b.problem ?: "",
                profileId = GameLibrary.profileFor(b.bundleId),
                exeSize = b.executable?.length() ?: 0L, exeMtime = b.executable?.lastModified() ?: 0L,
                plistMtime = plist?.lastModified() ?: 0L, updated = updated,
                wrapper = b.wrapper?.kind ?: "", checks = GameLibrary.CHECKS,
                installedBy = installedBy, installDir = installDir,
                netHost = netHost, netRoot = netRoot, netBase = netBase, storeTitle = storeTitle,
                storeAppId = storeAppId,
                launchArgs = b.launch?.args ?: emptyList(),
                launchEnv = b.launch?.env?.map { (k, v) -> "$k=$v" } ?: emptyList(),
                launchCwd = b.launch?.workDir ?: "",
                problemRu = b.problemRu ?: "",
                problemUk = b.problemUk ?: "",
            )
        }
    }
}

/**
 * The games the player added, and where each game's own data lives in the app's storage:
 *
 *   files/library/games.json            the list
 *   files/library/icons/<id>.png        the icon taken from the bundle's .icns (the player's own file, never shipped)
 *   files/games/<id>/                   settings of this game (preferences "game_<id>", live settings, control layout)
 *   files/games/<id>/data/              the runtime's folder for it: HOME, shader and pipeline caches, served configs
 *
 * Both processes (launcher and ":game") read it; only the launcher writes it. The game a screen works on is
 * [current]: MainActivity and GameActivity set it from their intent before anything reads a setting.
 */
object GameLibrary {
    /** Bundle id of Cyberpunk 2077 (GOG): the game the single-game builds up to 0.1.1 were for (see [migrateLegacy]). */
    const val CP2077_ID = "com.cdprojektred.cyberpunk.gog"
    private const val KEY_LAST_GAME = "last_game_id"
    /**
     * 1: the wrapper check (eON, Cider, Wine) was added to the reading of a bundle. 2: launch scripts (0.2.17).
     * 3: Aspyr Game Guide launchers: the executable is the one GameGuide names (Civilization VI, 2026-12-10).
     * 4: the reason a bundle cannot run is also kept in Russian (0.2.91). 5: and in Ukrainian (0.2.95).
     * 6: a small launcher that starts a program of a nested bundle: that program is the executable (Valheim, 2026-12-10).
     */
    const val CHECKS = 6

    @Volatile
    var current: GameEntry? = null
        private set

    private fun libraryDir(ctx: Context): File = File(ctx.filesDir, "library").apply { mkdirs() }
    private fun listFile(ctx: Context): File = File(libraryDir(ctx), "games.json")

    /** A bundle id as a file name: letters, digits, '.', '-' and '_' stay, anything else becomes '_'. */
    fun safeId(id: String): String = id.map { if (it.isLetterOrDigit() || it == '.' || it == '-' || it == '_') it else '_' }
        .joinToString("").ifEmpty { "_" }

    fun iconFile(ctx: Context, id: String): File = File(File(libraryDir(ctx), "icons").apply { mkdirs() }, safeId(id) + ".png")
    fun gameDir(ctx: Context, id: String): File = File(File(ctx.filesDir, "games"), safeId(id)).apply { mkdirs() }
    fun dataDir(ctx: Context, id: String): File = File(gameDir(ctx, id), "data")
    fun prefsName(id: String): String = "game_" + safeId(id)

    /** Folder of the current game's settings files; the app's files folder when no game is selected (never in use). */
    fun currentDir(ctx: Context): File = current?.let { gameDir(ctx, it.id) } ?: ctx.filesDir

    /** The list before the last change; read when games.json is damaged. */
    private fun backupFile(ctx: Context): File = File(libraryDir(ctx), "games.json.bak")

    /** The entries of a list file; null when it is not a list at all. One entry that cannot be read costs only itself. */
    private fun parse(f: File): List<GameEntry>? {
        val arr = try { JSONArray(f.readText()) } catch (_: Exception) { return null }
        return (0 until arr.length()).mapNotNull { i ->
            runCatching { GameEntry.fromJson(arr.getJSONObject(i)) }
                .onFailure { StoreLog.i("MLR_STORE", "library: entry $i of ${f.name} cannot be read: $it") }.getOrNull()
        }
    }

    /**
     * The games of the library. A damaged list is not an empty one: the list before the last change is used instead,
     * and the damaged file is kept beside it (games.json.damaged) before anything writes over it.
     */
    fun load(ctx: Context): List<GameEntry> {
        val f = listFile(ctx)
        val bak = backupFile(ctx)
        if (!f.isFile) return emptyList()
        parse(f)?.let { return it }
        val kept = File(libraryDir(ctx), "games.json.damaged")
        if (!kept.exists() || kept.lastModified() < f.lastModified()) runCatching { f.copyTo(kept, overwrite = true) }
        val old = if (bak.isFile) parse(bak) else null
        StoreLog.i("MLR_STORE", "library: games.json (${f.length()} bytes) is damaged; " +
            if (old != null) "the list before the last change is used: ${old.size} games" else "there is no earlier list")
        return old ?: emptyList()
    }

    /** Writes the list. Only from inside [edit]: two changes at once would lose one of them. */
    private fun save(ctx: Context, games: List<GameEntry>) {
        val f = listFile(ctx)
        // The backup is made of a list that can be read, never of a damaged one.
        if (f.isFile && parse(f) != null) {
            val b = File(libraryDir(ctx), "games.json.bak.tmp")
            runCatching { f.copyTo(b, overwrite = true); b.renameTo(backupFile(ctx)) }
        }
        val tmp = File(libraryDir(ctx), "games.json.tmp")
        java.io.FileOutputStream(tmp).use { it.write(JSONArray(games.map { e -> e.toJson() }).toString(1).toByteArray()); it.fd.sync() }
        if (!tmp.renameTo(f)) throw java.io.IOException("games.json could not be replaced")
    }

    /** One change of the list at a time: read, change, written. [change] is quick (it also runs on the UI thread). */
    private fun edit(ctx: Context, change: (List<GameEntry>) -> List<GameEntry>): List<GameEntry> = synchronized(this) {
        val games = load(ctx)
        val out = change(games)
        if (out !== games) save(ctx, out)
        out
    }

    fun find(ctx: Context, id: String?): GameEntry? = if (id.isNullOrEmpty()) null else load(ctx).firstOrNull { it.id == id }

    /** Makes [id] the game this process works on (and the one the launcher reopens). Null when it is not in the library. */
    fun select(ctx: Context, id: String?): GameEntry? {
        val e = find(ctx, id)
        current = e
        if (e != null) {
            ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).edit().putString(KEY_LAST_GAME, e.id).apply()
        }
        return e
    }

    fun lastGameId(ctx: Context): String? =
        ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).getString(KEY_LAST_GAME, null)

    /**
     * Games the player confirmed playable on the phone (2026-12-07: Cyberpunk 2077, Lies of P, Control; 2026-12-10:
     * Civilization VI; 2026-12-14: the others; 2026-12-15: Path of Exile), by bundle id; Cyberpunk 2077 in its GOG copy.
     * The README's table names the same games. Others are shown as experimental.
     */
    val CONFIRMED: Set<String> = setOf(
        "com.cdprojektred.Cyberpunk2077",
        CP2077_ID,
        "com.neowiz.game.lop",          // Lies of P
        "com.remedygames.control-ue",   // Control Ultimate Edition
        "com.aspyr.civ6.steam",         // Sid Meier's Civilization VI
        "com.cornfox.oceanhorn3",       // Oceanhorn 3
        "unity.Team-Cherry.Silksong",   // Hollow Knight: Silksong
        "com.Hinterland.The-Long-Dark", // The Long Dark
        "com.Hinterland.TheLongDark",   // its WINTERMUTE episodes 1-4
        "com.zaumstudio.discoelysium",  // Disco Elysium
        "com.Realm-Archive.Death-Must-Die",
        "com.GGG.PathOfExile",
    )

    fun isConfirmed(e: GameEntry): Boolean = e.bundleId in CONFIRMED

    /**
     * Confirmed games that draw with Vulkan themselves: their calls and shaders go to the phone's own driver with no Metal
     * in between (runtime/graphics/mvk). The README's table says the same of them.
     */
    private val NATIVE_GPU: Set<String> = setOf("com.GGG.PathOfExile")

    fun isNativeGpu(e: GameEntry): Boolean = e.bundleId in NATIVE_GPU

    /** What a game's line in the library says of it: version, engine, "CPU + GPU native" and, where asked for, the store. */
    fun about(e: GameEntry, store: Boolean = true): String = listOf(e.version, e.engine,
        if (isNativeGpu(e)) tr("CPU + GPU native", "CPU + GPU нативно", "CPU + GPU нативно") else "",
        if (store) e.store else "").filter { it.isNotEmpty() }.joinToString(" · ")

    /** The runtime's profile id for a bundle id, "" for none (also when the native library cannot be loaded here). */
    fun profileFor(bundleId: String): String = try {
        MachlatorJni.nativeProfileForBundle(bundleId)
    } catch (_: Throwable) {
        ""
    }

    /**
     * Adds a game or replaces its entry; its icon is copied out of the bundle's .icns. The entry replaced is the one of
     * the same .app, or - as before 0.3.59 - the one with the same bundle id somewhere else (the game moved, or a second
     * copy of it): the new entry takes its key, and with it its settings and saves. [beside]: the .app folders that
     * belong with this one (the bundles of one installation); an entry with the same bundle id at one of them stays,
     * and this bundle gets a key of its own ([LibraryIds]).
     * [installedBy] / [installDir]: set when Machlator itself installed the game (Store tab, disk image) into a folder of
     * its own; when not given, what the entry of the same .app said is kept.
     */
    fun add(ctx: Context, bundle: MacBundle, installedBy: String = "", installDir: String = "", storeTitle: String = "",
            storeAppId: String = "", beside: Collection<File> = emptyList()): GameEntry {
        val path = bundle.appDir.absolutePath
        // The key is chosen and the list changed under one lock: two bundles added at once must not get the same key.
        val entry = synchronized(this) {
            val games = load(ctx)
            val id = LibraryIds.keyFor(games.map { LibraryIds.Rec(it.id, it.appDir) }, bundle.bundleId, path, beside.map { it.absolutePath })
            val old = games.firstOrNull { it.id == id && it.appDir == path }
            val e = if (installedBy.isNotEmpty()) GameEntry.fromBundle(bundle, installedBy = installedBy, installDir = installDir,
                            storeTitle = storeTitle.trim(), storeAppId = storeAppId, id = id)
                        else GameEntry.fromBundle(bundle, installedBy = old?.installedBy ?: "", installDir = old?.installDir ?: "",
                            storeTitle = old?.storeTitle ?: "", storeAppId = old?.storeAppId ?: "", id = id)
            if (id != bundle.bundleId && games.none { it.id == id }) {
                StoreLog.i("MLR_STORE", "library: $path has the bundle id of " +
                    games.filter { it.bundleId == bundle.bundleId }.joinToString { it.appDir } + ": both stay, this one as $id")
            }
            edit(ctx) { now -> now.filter { it.id != e.id } + e }
            e
        }
        bundle.wrapper?.let { StoreLog.i("MLR_STORE", "library: ${bundle.name} is a Windows game in a wrapper: ${it.describe()}") }
        extractIcon(ctx, bundle, entry.id)
        return entry
    }

    /**
     * The library's game whose program is [exe] (".../X.app/Contents/MacOS/x"), added when it is not there yet: another
     * app of the game asked for it as it quit ([Relaunch]). A bundle added so takes the installation of the game that
     * asked ([fromId]), and no entry's place: the game that asked may have the same bundle id (The Long Dark and its
     * Episode 5 build), and up to 0.3.58 it lost its tile to the app it started. Null when [exe] is not the program of
     * a readable .app bundle.
     */
    fun forProgram(ctx: Context, exe: String, fromId: String?): GameEntry? {
        val at = exe.lastIndexOf("/Contents/MacOS/")
        if (at <= 0) return null
        val app = File(exe.substring(0, at))
        val games = load(ctx)
        games.firstOrNull { File(it.appDir).absolutePath == app.absolutePath }?.let { return it }
        val b = MacBundles.inspect(app) ?: return null
        val from = find(ctx, fromId)
        StoreLog.i("MLR_STORE", "library: ${app.absolutePath} added: ${from?.name ?: "a game"} starts it")
        return add(ctx, b, from?.installedBy ?: "", from?.installDir ?: "", "", from?.storeAppId ?: "", beside = games.map { File(it.appDir) })
    }

    /**
     * The games of [games] that are further programs of another game of the list ([LibraryIds.partsOf]), each with
     * that game's key. The library shows no tile for them unless the player asked to see them ([showsParts]).
     */
    fun partsOf(games: List<GameEntry>): Map<String, String> =
        LibraryIds.partsOf(games.map { LibraryIds.Tile(it.id, it.appDir, it.installDir) })

    private fun partsKey(gameId: String) = "library_parts_shown_" + gameId

    /** Whether the further programs of the game [gameId] have tiles of their own (the player's choice; off at first). */
    fun showsParts(ctx: Context, gameId: String): Boolean =
        ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).getBoolean(partsKey(gameId), false)

    fun setShowsParts(ctx: Context, gameId: String, shown: Boolean) {
        ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(partsKey(gameId), shown).apply()
    }

    /** The keys of the games that have no tile: parts of a game whose player did not ask to see them. */
    fun hiddenParts(ctx: Context, games: List<GameEntry>): Set<String> =
        partsOf(games).filter { (_, game) -> !showsParts(ctx, game) }.keys

    /**
     * What tells apart bundles of one installation (one store download, several .app): the folder that holds the bundle,
     * as words ("tld_dlc/episode5/tld.app" -> "Episode 5", "tld_dlc/wintermute/tld.app" -> "Wintermute"); "" for a
     * bundle at the top of [installDir].
     */
    fun bundleLabel(appDir: String, installDir: String): String {
        val rel = File(appDir).absolutePath.removePrefix(File(installDir).absolutePath).trim('/')
        val folder = rel.split('/').dropLast(1).lastOrNull().orEmpty()
        if (folder.isEmpty()) return ""
        val words = StringBuilder()
        for ((i, c) in folder.withIndex()) {
            val prev = if (i > 0) folder[i - 1] else ' '
            when {
                c == '_' || c == '-' || c == ' ' -> if (words.isNotEmpty() && words.last() != ' ') words.append(' ')
                i > 0 && c.isDigit() != prev.isDigit() && prev.isLetterOrDigit() -> words.append(' ').append(c)
                else -> words.append(c)
            }
        }
        val s = words.toString().trim()
        return s.replaceFirstChar { it.uppercaseChar() }
    }

    /**
     * Adds a game that stays on a PC ([NetAddUi]): [bundle] is read from its mirror (files/games/<id>/netcache/tree),
     * which holds the bundle's Info.plist, executables and icons by then.
     */
    fun addNet(ctx: Context, bundle: MacBundle, hostId: String, root: String, base: String): GameEntry {
        val entry = GameEntry.fromBundle(bundle, netHost = hostId, netRoot = root, netBase = base)
        edit(ctx) { games -> games.filter { it.id != entry.id } + entry }
        extractIcon(ctx, bundle, entry.id)
        return entry
    }

    /** files/games/<id>/netcache: the mirror of a game run from a PC and its block cache. */
    fun netCacheDir(ctx: Context, id: String): File = File(gameDir(ctx, id), "netcache")
    fun netTreeDir(ctx: Context, id: String): File = File(netCacheDir(ctx, id), "tree")
    /** files/games/<id>/overlay: every file such a game writes into its own folder (the PC's copy is never changed). */
    fun overlayDir(ctx: Context, id: String): File = File(gameDir(ctx, id), "overlay")

    private fun extractIcon(ctx: Context, bundle: MacBundle, id: String) {
        val out = iconFile(ctx, id)
        val icns = bundle.iconFile
        // .icns files run to a few MiB (Lies of P: 2.8); anything far larger is not an icon.
        val pic = if (icns != null && icns.length() in 1..(32L shl 20)) {
            runCatching { Icns.bestPng(icns.readBytes(), 512) }.getOrNull()
        } else {
            null
        }
        if (pic != null) out.writeBytes(pic.png) else out.delete()
    }

    /** The game's saves: the runtime's HOME for it (macOS ~/Library/Application Support and the like live there). */
    fun savesDir(ctx: Context, id: String): File = File(dataDir(ctx, id), "home")

    /**
     * Takes a game out of the library; with [deleteData] also its settings and caches, and with [deleteSaves] as well
     * its saves ([savesDir]; kept otherwise). The game's own files are not touched here ([GameRemoval] deletes those).
     */
    fun remove(ctx: Context, id: String, deleteData: Boolean, deleteSaves: Boolean = false) {
        val wasNet = load(ctx).any { it.id == id && it.isNet }
        edit(ctx) { games -> games.filter { it.id != id } }
        iconFile(ctx, id).delete()
        // A game from a PC: its mirror, block cache and overlay go with the entry (the PC's files are never touched).
        // Off the calling (UI) thread: the mirror holds every file name of the game.
        if (wasNet) {
            val cache = File(File(File(ctx.filesDir, "games"), safeId(id)), "netcache")
            val overlay = File(File(File(ctx.filesDir, "games"), safeId(id)), "overlay")
            Thread({
                GameRemoval.deleteTree(cache)
                GameRemoval.deleteTree(overlay)
            }, "mlr-net-remove").start()
        }
        if (deleteData) deleteOwnData(ctx, id, deleteSaves)
        if (current?.id == id) current = null
    }

    /** Machlator's settings and caches of a game; its saves only with [deleteSaves]. */
    fun deleteOwnData(ctx: Context, id: String, deleteSaves: Boolean) {
        val dir = File(File(ctx.filesDir, "games"), safeId(id))  // not gameDir(): that would make it
        if (deleteSaves) {
            GameRemoval.deleteTree(dir)
        } else {
            val data = File(dir, "data")
            val saves = File(data, "home")
            dir.listFiles()?.forEach { if (it.name != data.name) GameRemoval.deleteTree(it) }
            // The automatic backups taken before a save import (SavesUi.backupDir) are saves too.
            data.listFiles()?.forEach { if (it.name != saves.name && it.name != "save_backups") GameRemoval.deleteTree(it) }
            // An empty saves folder is no saves at all: nothing is left behind then.
            if (saves.list().isNullOrEmpty()) GameRemoval.deleteTree(dir)
        }
        ctx.deleteSharedPreferences(prefsName(id))
        SavesDocumentsProvider.notifyRoots(ctx)  // the Files app: free space, and the game's folder is gone
    }

    fun clearUpdated(ctx: Context, id: String) {
        edit(ctx) { games ->
            if (games.none { it.id == id && it.updated }) games
            else games.map { if (it.id == id) it.copy(updated = false) else it }
        }
    }

    /**
     * Looks at every game's folder again (off the UI thread): a bundle whose Info.plist or executable changed is read
     * again and marked as updated when its version or executable differs. A missing folder is left in the list (the
     * tile says so): the storage may only be unmounted. Returns the list as it is now.
     */
    fun refresh(ctx: Context): List<GameEntry> {
        if (Environment.isExternalStorageManager()) runCatching { addHiddenSiblings(ctx) }
            .onFailure { StoreLog.i("MLR_STORE", "library: the look for bundles left out of the list stopped: $it") }
        applyStoreTitles(ctx)
        val games = load(ctx)
        if (!Environment.isExternalStorageManager()) return games
        // The bundles are read without the lock (seconds); what was found goes into the list as it is by then, so a
        // game added, removed or opened meanwhile is not undone.
        class Read(val of: GameEntry, val bundle: MacBundle, val differs: Boolean)
        val read = games.mapNotNull { e ->
            // A game from a PC: its mirror is brought up to date when it starts (runtime/vfs), not here — an
            // executable that changed on the PC is an empty sparse file in the mirror until then.
            if (e.isNet) return@mapNotNull null
            val app = File(e.appDir)
            if (!app.isDirectory) return@mapNotNull null
            val plist = MacBundles.child(MacBundles.child(app, "Contents"), "Info.plist")
            val exe = File(e.exePath)
            val same = plist != null && plist.lastModified() == e.plistMtime &&
                (e.exePath.isEmpty() || (exe.length() == e.exeSize && exe.lastModified() == e.exeMtime)) &&
                e.profileId == profileFor(e.bundleId) && e.checks == CHECKS
            if (same) return@mapNotNull null
            val b = MacBundles.inspect(app) ?: return@mapNotNull null
            b.wrapper?.let { StoreLog.i("MLR_STORE", "library: ${b.name} is a Windows game in a wrapper: ${it.describe()}") }
            // An entry read with older checks may now name another executable (CHECKS 3): not an update of the game.
            val differs = b.version != e.version || (e.checks == CHECKS && (b.executable?.length() ?: 0L) != e.exeSize)
            if (differs) extractIcon(ctx, b, e.id)
            Read(e, b, differs)
        }
        if (read.isEmpty()) return load(ctx)
        return edit(ctx) { now ->
            now.map { e ->
                val r = read.firstOrNull { it.of.id == e.id && it.of.appDir == e.appDir && it.of.exeMtime == e.exeMtime &&
                    it.of.plistMtime == e.plistMtime && it.of.checks == e.checks } ?: return@map e
                // The entry keeps its key; a bundle whose identifier changed on the disk is filed under the new one, as before.
                GameEntry.fromBundle(r.bundle, updated = e.updated || r.differs, installedBy = e.installedBy, installDir = e.installDir,
                    storeTitle = e.storeTitle, storeAppId = e.storeAppId, id = if (e.bundleId == r.bundle.bundleId) e.id else r.bundle.bundleId)
            }
        }
    }

    private const val KEY_SIBLINGS_LOOKED = "library_siblings_looked"

    /**
     * Once for every folder a store installed into: the bundles the key rule of up to 0.3.58 kept out of the list
     * ([LibraryIds]) - a .app in that folder with the bundle id of a listed one, which took its place (The Long Dark's
     * survival game beside its Episode 5 build). No such bundle can have been taken out of the list by the player:
     * the list could not hold both. A folder that cannot be read now (a drive not connected) is looked at next time.
     * Off the UI thread; reads the bundles' Info.plist and executables, changes nothing but the list.
     */
    private fun addHiddenSiblings(ctx: Context) {
        val prefs = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)
        val looked = prefs.getStringSet(KEY_SIBLINGS_LOOKED, emptySet()).orEmpty()
        val games = load(ctx)
        val dirs = games.filter { it.installedBy in TITLED_STORES && it.installDir.isNotEmpty() && !it.isNet }.map { it.installDir }.distinct()
            .filter { it !in looked }
        if (dirs.isEmpty()) return
        val done = HashSet(looked)
        for (d in dirs) {
            val dir = File(d)
            if (!dir.isDirectory) continue
            val found = MacBundles.scan(dir)
            // Nothing found where the list has a game: the folder was not read (the storage went away meanwhile).
            if (found.isEmpty()) continue
            val of = games.filter { it.installDir == d }
            val listed = of.map { File(it.appDir).absolutePath }.toSet()
            for (b in found) {
                if (b.appDir.absolutePath in listed || of.none { it.bundleId == b.bundleId }) continue
                val from = of.first()
                val e = add(ctx, b, from.installedBy, d, "", from.storeAppId, beside = found.map { it.appDir })
                StoreLog.i("MLR_STORE", "library: ${b.appDir.absolutePath} was left out of the list by an earlier version: added as ${e.id}")
            }
            done += d
        }
        if (done.size != looked.size) prefs.edit().putStringSet(KEY_SIBLINGS_LOOKED, done).apply()
    }

    fun storeRecs(games: List<GameEntry>): List<StoreInstalls.Rec> =
        games.map { StoreInstalls.Rec(it.installedBy, it.storeAppId, it.installDir, it.appDir) }

    /**
     * 0.2.17 migration: entries [store] installed before store ids were kept get the id of the game whose folder they
     * are ([StoreInstalls.migrate]; [candidates] = the store's games: id and folder). Only the list is written; no
     * game file is touched. Returns the list as it is now.
     */
    @Synchronized
    fun migrateStoreAppIds(ctx: Context, store: String, candidates: List<Pair<String, String>>): List<GameEntry> {
        val games = load(ctx)
        val ids = StoreInstalls.migrate(storeRecs(games), store, candidates)
        if (ids.isEmpty()) return games
        val out = games.mapIndexed { i, e -> ids[i]?.let { e.withStoreAppId(it) } ?: e }
        runCatching { save(ctx, out) }.onFailure { StoreLog.i("MLR_STORE", "library: store ids not saved: $it"); return games }
        StoreLog.i("MLR_STORE", "library: $store ids of earlier installations: " +
            ids.entries.joinToString("; ") { (i, id) -> "${games[i].name} -> $id" })
        return out
    }

    /** The stores whose installations carry the store's title ([GameEntry.storeTitle]). */
    private val TITLED_STORES = setOf("steam", "gog", "epic")

    /**
     * Names the games installed from a store as that store names them now (its cached list; a store whose list is
     * not loaded in this process changes nothing). Only an installation that holds one game of the library: a folder
     * the store filled with several .app bundles keeps the bundles' own names. Returns whether anything changed.
     * Called after a store's list was read and whenever the library is looked at again.
     */
    @Synchronized
    fun applyStoreTitles(ctx: Context): Boolean {
        val games = load(ctx)
        val perDir = games.filter { it.installDir.isNotEmpty() }.groupingBy { it.installDir }.eachCount()
        val renamed = ArrayList<String>()
        val out = games.map { e ->
            // Several bundles of one installation (The Long Dark: WINTERMUTE from Steam, its Episode 5 build and its
            // older one, 2026-12-12: two tiles with one name): the store's title, then the bundle's folder; its version
            // where the folder is already in the title.
            if (e.installedBy in TITLED_STORES && e.installDir.isNotEmpty() && (perDir[e.installDir] ?: 0) > 1) {
                val label = bundleLabel(e.appDir, e.installDir)
                // The one bundle at the top of the installation is the game the store names (The Long Dark's tld.app,
                // shown as "tld" up to 0.3.60); several bundles there keep their own names, which tell them apart.
                val atTop = games.count { it.installDir == e.installDir && bundleLabel(it.appDir, it.installDir).isEmpty() }
                if (label.isEmpty() && e.name.isNotEmpty() && atTop > 1) return@map e
                val base = runCatching { storeTitleOf(ctx, e) }.getOrNull()?.trim().orEmpty().ifEmpty { e.storeTitle.substringBefore(" (").ifEmpty { e.name } }
                val tag = if (label.isEmpty()) "" else if (base.contains(label, ignoreCase = true)) e.version else label
                val title = if (tag.isEmpty()) base else "$base ($tag)"
                if (title.isEmpty() || title == e.name) return@map e
                renamed += "${e.name} -> $title"
                return@map e.withStoreTitle(title)
            }
            if (e.installedBy !in TITLED_STORES || e.installDir.isEmpty() || perDir[e.installDir] != 1) return@map e
            val title = runCatching { storeTitleOf(ctx, e) }.getOrNull()?.trim().orEmpty()
            if (title.isEmpty() || (title == e.storeTitle && title == e.name)) return@map e
            renamed += "${e.name} -> $title"
            e.withStoreTitle(title)
        }
        if (renamed.isEmpty()) return false
        runCatching { save(ctx, out) }.onFailure { StoreLog.i("MLR_STORE", "library: store titles not saved: $it"); return false }
        StoreLog.i("MLR_STORE", "library: named as the store names them: ${renamed.joinToString("; ")}")
        return true
    }

    /** The store's title of a game it installed, from the store's cached list; null when the list does not name it. */
    private fun storeTitleOf(ctx: Context, e: GameEntry): String? {
        val dir = File(e.installDir).absolutePath
        val parent = File(e.installDir).parentFile ?: return null
        fun at(title: String, fallback: String) = StoreJob.folderFor(parent, title, fallback).absolutePath == dir
        return when (e.installedBy) {
            "epic" -> {
                // The store kept which app it installed into which folder.
                val app = EpicStore.installedFor(ctx, e.appDir)?.appName
                val g = EpicStore.games.firstOrNull { it.appName == app } ?: EpicStore.games.firstOrNull { at(it.title, "Epic ${it.appName}") }
                // A title that is only the app's code name (the catalog did not answer) is no better than the bundle's.
                g?.title?.takeIf { it != g.appName }
            }
            "steam" -> SteamStore.games.firstOrNull { at(it.name, "Steam ${it.appId}") }?.name
            "gog" -> GogStore.games.firstOrNull { at(it.title, "GOG ${it.id}") }?.title
            else -> null
        }
    }

    /**
     * One-time move of a single-game installation (Machlator 0.1.0 / 0.1.1) into the library: Cyberpunk 2077 from the
     * folder that build was pointed at becomes the first game, and its settings, control layout and caches
     * (files/cp2077_data: ~850 MiB of translated shaders) are moved under its bundle id instead of being rebuilt.
     * Does nothing once the library file exists or while the game folder cannot be read.
     */
    fun migrateLegacy(ctx: Context) {
        if (listFile(ctx).isFile || !Environment.isExternalStorageManager()) return
        val old = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)
        val legacyData = File(ctx.filesDir, "cp2077_data")
        val root = File(old.getString(LogStorage.KEY_GAME_ROOT, null)?.trim()?.takeIf { it.isNotEmpty() }
            ?: LogStorage.DEFAULT_GAME_ROOT)
        val app = MacBundles.child(root, "Cyberpunk2077.app")
        val bundle = app?.takeIf { MacBundles.isAppDir(it) }?.let { MacBundles.inspect(it) }
        if (bundle == null) {
            // Nothing to carry over on a fresh installation; the empty list marks the migration as done.
            if (!legacyData.exists() && old.all.isEmpty()) save(ctx, emptyList())
            return
        }
        val entry = add(ctx, bundle)
        val dir = gameDir(ctx, entry.id)
        // Lossless.dll is the player's file for every game: out of the game's data folder first.
        val lsfg = File(legacyData, "lsfg")
        if (lsfg.isDirectory && !sharedLsfgDir(ctx).exists()) lsfg.renameTo(sharedLsfgDir(ctx))
        if (legacyData.isDirectory && !dataDir(ctx, entry.id).exists()) legacyData.renameTo(dataDir(ctx, entry.id))
        for (name in listOf("live_settings.properties", "controls_layout.properties")) {
            val f = File(ctx.filesDir, name)
            if (f.isFile && !File(dir, name).exists()) f.renameTo(File(dir, name))
        }
        val game = ctx.getSharedPreferences(prefsName(entry.id), Context.MODE_PRIVATE)
        if (game.all.isEmpty()) {
            val ed = game.edit()
            for ((k, v) in old.all) {
                when (v) {
                    is String -> ed.putString(k, v)
                    is Int -> ed.putInt(k, v)
                    is Boolean -> ed.putBoolean(k, v)
                    is Long -> ed.putLong(k, v)
                    is Float -> ed.putFloat(k, v)
                }
            }
            ed.apply()
        }
    }

    /** The player's Lossless.dll (LSFG frame generation), one copy for all games. */
    fun sharedLsfgDir(ctx: Context): File = File(ctx.filesDir, "lsfg")
}
