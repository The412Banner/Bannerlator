package com.winlator.star.steamclient

import android.content.Context
import android.util.Log
import com.winlator.star.container.ContainerManager
import com.winlator.star.container.Shortcut
import com.winlator.star.linux.LinuxSteamLibrary
import com.winlator.star.store.BNode
import com.winlator.star.store.BinaryVdf
import com.winlator.star.store.SteamPrefs
import java.io.File
import java.util.zip.CRC32

/**
 * Puts the app's games into the Steam client's library before the client starts.
 *
 *  - Games the Steam store installed are presented as installed Steam games: the app's game folders
 *    become the client's library folders ([LinuxSteamLibrary]), nothing is copied.
 *  - Every other game shortcut (own games, other stores) is listed as a non-Steam game, with its cover.
 *
 * The client never starts any of them itself: [games] maps the id the client names when Play is
 * pressed to the app's shortcut, and the Steam screen starts that shortcut the normal way.
 */
object SteamLibrarySync {
    private const val TAG = "SteamLibrarySync"
    private const val TAG_NAME = "Bannerlator"
    private const val EXE = "\"/usr/local/bin/bannerlator-game\""
    private const val TOOL = "bannerlator"
    private const val STEAM = "root/.local/share/Steam"

    class Result(
        /** proot binds (host:guest) that put the game folders in place. */
        val binds: List<String>,
        /** The client's game id -> the shortcut file to start. */
        val games: Map<String, String>,
        /** Installed Steam games that have no shortcut in the app yet. */
        val noShortcut: Set<String>,
    )

    fun sync(ctx: Context, root: File, log: (String) -> Unit): Result {
        val steam = File(root, STEAM)
        val manager = ContainerManager(ctx)
        var binds: List<String> = emptyList()
        try {
            binds = LinuxSteamLibrary.prepare(ctx, manager.containers, root)
            LinuxSteamLibrary.adoptClientInstalls(ctx, root)
            registerCardLibrary(steam, binds)
        } catch (t: Throwable) {
            Log.w(TAG, "steam library", t); log("library: Steam games not presented (${t.message})")
        }
        try { writeTool(steam) } catch (t: Throwable) { Log.w(TAG, "tool", t); log("library: tool entry not written (${t.message})") }

        val installed = installedAppIds(root)
        val games = HashMap<String, String>()
        val nonSteam = ArrayList<Pair<Int, Shortcut>>()
        try {
            for (s in manager.loadShortcuts()) {
                if (!listable(s)) continue
                val steamId = if (s.getExtra("storeSource") == "steam") s.getExtra("steamAppId").toIntOrNull() else null
                if (steamId != null && steamId in installed) { games.putIfAbsent(steamId.toString(), s.file.path); continue }
                val appId = appIdOf(s)
                games[gameIdOf(appId)] = s.file.path
                nonSteam.add(appId to s)
            }
            var accounts = accountDirs(steam)
            if (accounts.isEmpty()) {
                // First start: the client has not made the account's folder yet, but the store's account is known.
                val id = try { SteamPrefs.init(ctx.applicationContext); SteamPrefs.accountId.toLong() and 0xffffffffL } catch (t: Throwable) { 0L }
                if (id != 0L) accounts = listOf(File(steam, "userdata/$id").apply { mkdirs() })
            }
            for (a in accounts) writeShortcuts(a, nonSteam)
            log("library: ${installed.size} Steam game(s) installed, ${nonSteam.size} other game(s) listed")
        } catch (t: Throwable) {
            Log.w(TAG, "shortcuts", t); log("library: games not listed (${t.message})")
        }
        return Result(binds, games, installed.map { it.toString() }.filter { it !in games }.toSet())
    }

    /** Run when the Steam screen closes: games the client installed become the app's, uninstalled ones are released. */
    fun afterSession(ctx: Context, root: File) {
        try { LinuxSteamLibrary.adoptClientInstalls(ctx, root) } catch (t: Throwable) { Log.w(TAG, "adopt", t) }
    }

    private fun listable(s: Shortcut): Boolean {
        val source = s.getExtra("storeSource")
        if (source == "android" || source == com.winlator.star.store.WindowsSteamClient.STORE_SOURCE) return false
        if (s.getExtra("launchMode") == "Stream") return false
        if (s.getExtra(com.winlator.star.container.Container.EXTRA_RUNTIME) == com.winlator.star.container.Container.RUNTIME_GAMESCOPE) return false
        if (com.winlator.star.store.WindowsSteamClient.isSteamExe(s.path)) return false
        return s.file.name.endsWith(".desktop") && s.path.isNotBlank()
    }

    private fun appIdOf(s: Shortcut): Int {
        val crc = CRC32()
        crc.update((EXE + s.container.id + "/" + s.file.nameWithoutExtension).toByteArray(Charsets.UTF_8))
        return (crc.value or 0x80000000L).toInt()
    }

    /** The 64-bit id the client uses for a non-Steam game when it is started. */
    private fun gameIdOf(appId: Int): String =
        java.lang.Long.toUnsignedString(((appId.toLong() and 0xffffffffL) shl 32) or 0x02000000L)

    private fun accountDirs(steam: File): List<File> =
        File(steam, "userdata").listFiles { f -> f.isDirectory && f.name.all { it.isDigit() } && f.name != "0" }.orEmpty().toList()

    private fun installedAppIds(root: File): Set<Int> {
        val ids = HashSet<Int>()
        for (lib in listOf(File(root, "$STEAM/steamapps"), File(root, LinuxSteamLibrary.GUEST_ROOT_SD.trimStart('/') + "/steamapps"))) {
            for (acf in lib.listFiles { f -> f.isFile && f.name.startsWith("appmanifest_") && f.name.endsWith(".acf") }.orEmpty()) {
                val info = com.winlator.star.store.SteamAppManifest.readInfo(acf) ?: continue
                if (info.isInstalled) ids.add(info.appId)
            }
        }
        return ids
    }

    private fun writeShortcuts(account: File, games: List<Pair<Int, Shortcut>>) {
        val config = File(account, "config")
        if (!config.isDirectory && !config.mkdirs()) return
        val vdf = File(config, "shortcuts.vdf")
        val root = (if (vdf.isFile) BinaryVdf.parse(vdf.readBytes()) else BNode()) ?: return
        val list = root.node("shortcuts") ?: BNode().also { root.set("shortcuts", it) }
        val kept = ArrayList<BNode>()
        val ours = HashMap<Int, BNode>()
        for ((_, value) in list.entries) {
            val node = value as? BNode ?: continue
            val mine = (node.node("tags")?.entries ?: emptyList()).any { it.second == TAG_NAME }
            if (mine) (node.get("appid") as? Int)?.let { ours[it] = node } else kept.add(node)
        }
        val written = ArrayList<BNode>()
        val grid = File(config, "grid")
        for ((appId, s) in games) {
            val node = ours[appId] ?: newEntry()
            node.set("appid", appId)
            node.set("AppName", s.name.ifBlank { s.file.nameWithoutExtension })
            node.set("Exe", EXE)
            node.set("StartDir", "\"/root/\"")
            node.set("LaunchOptions", "")
            written.add(node)
            copyCover(s, grid, appId)
        }
        list.entries.clear()
        (kept + written).forEachIndexed { i, node -> list.entries.add(i.toString() to node) }
        val tmp = File(config, "shortcuts.vdf.bl-tmp")
        tmp.writeBytes(BinaryVdf.toBytes(root))
        if (!tmp.renameTo(vdf)) tmp.delete()
    }

    private fun newEntry(): BNode = BNode().apply {
        set("appid", 0); set("AppName", ""); set("Exe", ""); set("StartDir", ""); set("icon", ""); set("ShortcutPath", "")
        set("LaunchOptions", ""); set("IsHidden", 0); set("AllowDesktopConfig", 1); set("AllowOverlay", 1); set("OpenVR", 0)
        set("Devkit", 0); set("DevkitGameID", ""); set("DevkitOverrideAppID", 0); set("LastPlayTime", 0); set("FlatpakAppID", "")
        set("tags", BNode().apply { set("0", TAG_NAME) })
    }

    private fun copyCover(s: Shortcut, grid: File, appId: Int) {
        try {
            val custom = s.getExtra("customCoverArtPath").takeIf { it.isNotBlank() }?.let { File(it) }
            val source = custom?.takeIf { it.isFile }
                ?: File(s.container.rootDir, "app_data/cover_arts/${s.file.nameWithoutExtension}.png").takeIf { it.isFile }
                ?: return
            val target = File(grid, "${appId.toLong() and 0xffffffffL}p.png")
            if (target.isFile && target.length() == source.length() && target.lastModified() >= source.lastModified()) return
            if (!grid.isDirectory && !grid.mkdirs()) return
            source.copyTo(target, overwrite = true)
        } catch (t: Throwable) {
            Log.w(TAG, "cover for ${s.name}", t)
        }
    }

    /**
     * Windows games need a named tool before the client will install or list them as playable on
     * Linux. This one only carries the name: Play is handed to the app before the client would use it.
     */
    private fun writeTool(steam: File) {
        val dir = File(steam, "compatibilitytools.d/Bannerlator")
        if (!dir.isDirectory && !dir.mkdirs()) return
        File(dir, "compatibilitytool.vdf").writeText(
            "\"compatibilitytools\"\n{\n\t\"compat_tools\"\n\t{\n\t\t\"$TOOL\"\n\t\t{\n\t\t\t\"install_path\" \".\"\n" +
                "\t\t\t\"display_name\" \"Bannerlator\"\n\t\t\t\"from_oslist\" \"windows\"\n\t\t\t\"to_oslist\" \"linux\"\n\t\t}\n\t}\n}\n")
        File(dir, "toolmanifest.vdf").writeText("\"manifest\"\n{\n\t\"version\" \"2\"\n\t\"commandline\" \"/run %verb%\"\n}\n")
        File(dir, "run").apply { writeText("#!/bin/sh\nexit 0\n"); setExecutable(true, false) }

        val entry = "\"0\"\n{\n\"name\"\t\t\"$TOOL\"\n\"config\"\t\t\"\"\n\"priority\"\t\t\"75\"\n}\n"
        val cfg = File(steam, "config/config.vdf")
        if (!cfg.isFile) {
            cfg.parentFile?.mkdirs()
            cfg.writeText("\"InstallConfigStore\"\n{\n\"Software\"\n{\n\"Valve\"\n{\n\"Steam\"\n{\n\"CompatToolMapping\"\n{\n$entry}\n}\n}\n}\n}\n")
            return
        }
        val text = cfg.readText()
        val map = Regex("\"CompatToolMapping\"\\s*\\{").find(text)
        val out = if (map == null) {
            val at = Regex("\"Valve\"\\s*\\{\\s*\"Steam\"\\s*\\{", RegexOption.IGNORE_CASE).find(text) ?: return
            text.substring(0, at.range.last + 1) + "\n\"CompatToolMapping\"\n{\n$entry}\n" + text.substring(at.range.last + 1)
        } else {
            // Leave a default the user (or an earlier start) already set.
            var depth = 1; var i = map.range.last + 1
            while (i < text.length && depth > 0) { when (text[i]) { '{' -> depth++; '}' -> depth-- }; i++ }
            val body = text.substring(map.range.last + 1, i)
            if (Regex("^\\s*\"0\"\\s*\\{").containsMatchIn(body)) return
            text.substring(0, map.range.last + 1) + "\n$entry" + text.substring(map.range.last + 1)
        }
        val tmp = File(cfg.path + ".bl-tmp")
        tmp.writeText(out)
        if (!tmp.renameTo(cfg)) tmp.delete()
    }

    /** The card library is a second library folder; the client only reads the ones its list names. */
    private fun registerCardLibrary(steam: File, binds: List<String>) {
        val guest = LinuxSteamLibrary.GUEST_ROOT_SD
        if (binds.none { it.contains(":$guest/") }) return
        for (f in listOf(File(steam, "steamapps/libraryfolders.vdf"), File(steam, "config/libraryfolders.vdf"))) {
            val text = if (f.isFile) f.readText() else
                "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"${LinuxSteamLibrary.GUEST_STEAM_ROOT}\"\n\t\t\"label\"\t\t\"\"\n\t}\n}\n"
            if (text.contains("\"$guest\"")) continue
            val end = text.lastIndexOf('}')
            if (end < 0) continue
            var n = 1
            while (text.contains("\n\t\"$n\"")) n++
            f.parentFile?.mkdirs()
            f.writeText(text.substring(0, end) + "\t\"$n\"\n\t{\n\t\t\"path\"\t\t\"$guest\"\n\t\t\"label\"\t\t\"\"\n\t}\n" + text.substring(end))
        }
    }
}
