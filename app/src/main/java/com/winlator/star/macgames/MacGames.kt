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
 * Adding a game opens Machlator's own add flow (a game folder with its .app, or a .dmg to unpack); a card opens the
 * game's Machlator page and starts it.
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

    @JvmStatic
    fun isMacEntry(shortcut: Shortcut?): Boolean = gameIdOf(shortcut) != null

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

    /** "+" → Mac game: Machlator's add flow (game folder or .dmg), on its library screen. */
    @JvmStatic
    fun openAdd(context: Context): Boolean = start(context,
        Intent(context, com.K1rAQu.Machlator.LibraryActivity::class.java)
            .putExtra(com.K1rAQu.Machlator.LibraryActivity.EXTRA_ADD_GAME, true))

    /** Machlator's own library screen (games, drivers, settings). */
    @JvmStatic
    fun openLibrary(context: Context): Boolean = start(context,
        Intent(context, com.K1rAQu.Machlator.LibraryActivity::class.java))

    /** The game's Machlator page (start, graphics, system, logs) without starting it: the card's Settings. */
    @JvmStatic
    fun openPage(context: Context, shortcut: Shortcut): Boolean {
        val id = gameIdOf(shortcut) ?: return false
        return start(context, Intent(context, com.K1rAQu.Machlator.MainActivity::class.java)
            .putExtra(com.K1rAQu.Machlator.MainActivity.EXTRA_GAME_ID, id))
    }

    /** Play: the game's page starts it at once, as Machlator's own Play button does. */
    @JvmStatic
    fun launch(context: Context, shortcut: Shortcut): Boolean {
        val id = gameIdOf(shortcut) ?: return false
        return start(context, Intent(context, com.K1rAQu.Machlator.MainActivity::class.java)
            .putExtra(com.K1rAQu.Machlator.MainActivity.EXTRA_GAME_ID, id)
            .putExtra(com.K1rAQu.Machlator.MainActivity.EXTRA_AUTOSTART, true))
    }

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
            if (bitmap != null) {
                try { Shortcut(home, file).saveCustomCoverArt(bitmap) } catch (e: Exception) { Log.w(TAG, "cover for $base", e) }
            }
            Log.i(TAG, "added a card for ${g.id} as '$base'")
        }
    }
}
